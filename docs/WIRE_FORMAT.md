# Wire Format

Authoritative reference for the TCP protocol spoken between `editor`
(`net::Client`, `net/client.{h,cpp}`) and the relay server (`net::RelayServer`,
`net/relay_server.{h,cpp}`). Parsing/encoding lives in `net/protocol.{h,cpp}`
(pure, no I/O — directly fuzzable, see "Fuzzing" below); the coroutine socket
plumbing on top of it lives in `net/framing.{h,cpp}`.

This document describes the **implementation as it actually exists**, not
the plan's original sketch. Two points below diverge from
`plans/phase-3-network.md` §3.1/§OVERVIEW.md's wire-protocol contract; each
is called out explicitly where it occurs, with the reason. Everything else
(frame shape, varint convention, `Sync` sub-type numbering) matches the plan
as written.

## 1. Transport & framing

One TCP connection per client, star topology: every client connects
directly to the relay server; the server never connects out. All multi-byte
integers other than the frame length prefix are unsigned LEB128 varints (§2).

Every message on the wire is one **frame**:

```
┌─────────────────────────┬──────────────┬───────────────────────────┐
│  length (u32, LE)        │  topType (u8) │  body (length-1 bytes)    │
└─────────────────────────┴──────────────┴───────────────────────────┘
  4 bytes, fixed-width         1 byte         `length - 1` bytes
```

- `length` is a **fixed 4-byte little-endian** integer — the one integer on
  the wire that is *not* a varint. It counts everything after itself:
  `topType` (1 byte) plus `body`. A frame's total on-wire size is therefore
  `4 + length` bytes.
- `length == 0` is invalid (a frame must contain at least the `topType`
  byte) and is rejected as `ProtocolError::FrameEmpty`.
- `length > kMaxFrameSize` (64 MiB, `net/protocol.h`) is rejected as
  `ProtocolError::FrameTooLarge` **without reading the claimed body off the
  socket** — the guard exists specifically so a hostile/garbage length
  prefix can't be used to make a peer buffer an attacker-chosen amount of
  memory. Because the body is never read in this case, the byte stream is
  left desynchronized; `net/framing.cpp`'s `readFrame` documents that the
  caller **must close the connection**, not attempt to read another frame.
- `topType` selects how `body` is interpreted (§4).

TCP is a byte stream, not a message stream: `net::readFrame` (`net/framing.cpp`)
loops via `asio::async_read` for the exact byte counts required (4 bytes,
then `length` bytes) rather than assuming one socket read yields one frame.
`net/framing_test.cpp` has a dedicated test delivering a single frame one
byte at a time across dozens of partial reads/writes to prove this.

`readFrame` throws `std::system_error` (via `asio::use_awaitable`'s
exception convention) on a socket-level failure (EOF, reset, etc.) — callers
wrap the read loop in try/catch and treat any exception as "connection
closed." It returns `std::expected<FrameBody, ProtocolError>` when the bytes
arrived fine but were malformed (bad tag, truncated body, trailing garbage,
oversized length) — a protocol violation distinct from a socket error, but
handled the same way by both peers: log and drop the connection.

## 2. Varints and primitive encodings

All integers inside a frame body (everything except the 4-byte length
prefix) are **unsigned LEB128 varints** (`crdt::putVarint`/`getVarint`,
`crdt/encode.cpp`, reused as-is by `net/`):

- 7 payload bits per byte, low-order group first; the high bit of each byte
  is a continuation flag (1 = more bytes follow, 0 = last byte).
- A 64-bit value needs at most 10 bytes; the decoder rejects a would-be 11th
  byte or a 10th byte whose payload uses more than its single valid low bit
  as `DecodeError::VarintOverflow` / `ProtocolError::VarintOverflow`.
- Decoding never reads out of bounds: running out of input mid-varint is
  `UnexpectedEof`, not UB.

Other primitives built on varints, all reused verbatim from
`crdt/encode.{h,cpp}` by `net/protocol.cpp`:

| Type | Layout |
|---|---|
| length-prefixed bytes/string (`putBytes`/`getBytes`) | `varint(byteLen)` then `byteLen` raw bytes (UTF-8 text and opaque blobs both use this — there is no separate string type) |
| `Id` (`putId`/`getId`) | `varint(agent)` then `varint(seq)` — `crdt::Id{AgentId agent, uint64_t seq}` |
| `optional<Id>` (`putOptionalId`/`getOptionalId`) | one tag byte, `0x00` = `nullopt` (no further bytes) or `0x01` = present (followed by an `Id`); any other tag byte is `InvalidTag` |

A claimed length/count that exceeds the number of bytes actually remaining
in the input is rejected as `UnexpectedEof` rather than looping or
allocating an unbounded amount — this rule applies uniformly to
`getBytes`, op-list counts, and state-vector entry counts.

## 3. `Op` encoding

`net::` never invents its own operation encoding — `SyncStep2`/`Update`
bodies embed `crdt::Op` exactly as `crdt::encodeOp`/`decodeOp`
(`crdt/encode.cpp`) produce/consume it. `crdt::Op` is
`std::variant<InsertOp, DeleteOp>`:

```
InsertOp:                              DeleteOp:
┌──────────────────┐                   ┌──────────────────┐
│ tag = 0x00        │  (1 byte)         │ tag = 0x01        │  (1 byte)
│ id: Id            │  (§2)             │ targetStart: Id   │  (§2)
│ originLeft: Id?   │  (§2)             │ len: varint       │
│ originRight: Id?  │  (§2)             │ opId: Id          │  (§2)
│ content: bytes    │  (§2, varint-len) │                   │
└──────────────────┘                   └──────────────────┘
```

`InsertOp.content` is a run of 1+ characters starting at `id` (block
compression in `crdt/`'s `BlockDocument` widens this beyond 1 char; the
naive `Document` used by `net/`'s current integration always encodes
single-character runs, but the wire format itself places no such
restriction — a decoder must accept any length). `DeleteOp` addresses
`len` characters starting at `targetStart` (`targetStart.agent` need not be
the deleting replica) and carries its own fresh `opId`, consumed from the
*deleting* replica's clock, so deletes advance that replica's state-vector
entry too.

An **op list** (used inside `SyncStep2`/`Update`, `net/protocol.cpp`'s
`putOpList`/`getOpList`) is:

```
varint(opCount)
repeated opCount times:
    varint(encodedOpByteLen)   // length-prefixes each op so a run of them
    <encodedOpByteLen bytes>   // can be told apart; encodeOp's own
                               // TrailingBytes check requires decoding
                               // against an exact-length slice.
```

A claimed `opCount` larger than the remaining input size is rejected
up front (`UnexpectedEof`) rather than looping over a hostile huge value.

## 4. `topType` values and frame bodies

```cpp
enum class TopType : uint8_t { Sync = 0, Awareness = 1, Control = 2, Suggestion = 3 };
```

This numbering matches `plans/OVERVIEW.md`'s wire-protocol sketch exactly.

- **`Sync` (0)** — see §5. Implemented.
- **`Control` (2)** — see §6. Implemented.
- **`Awareness` (1)** — reserved for Phase 4 presence, **not implemented**.
  A frame with this `topType` is accepted and parsed as `RawReserved{type,
  body}` (the body is captured as opaque bytes but never interpreted) and
  then silently ignored by both the client and server message pumps. This
  is deliberate forward-compatibility: a future peer that starts sending
  `Awareness` frames does not get disconnected by an older build of either
  side.
- **`Suggestion` (3)** — reserved for Phase 5's AI-participant edit
  proposals, **not implemented**. Same `RawReserved`/silently-ignored
  treatment as `Awareness`.
- Any other `topType` byte value (4–255) is `ProtocolError::InvalidTag`.

`net::decodeFrameContents` (`net/protocol.cpp`) is the single dispatch point
for all of the above, and the exact function `net/fuzz_frame.cpp` fuzzes
(§9) — it is also what `net/framing.cpp`'s `readFrame` calls once it has a
complete length-delimited frame off the socket, so the fuzzer and the real
socket path share one code path for body parsing.

## 5. `Sync` sub-messages (`topType = Sync`)

```cpp
enum class SyncType : uint8_t { SyncStep1 = 0, SyncStep2 = 1, Update = 2 };
```

Matches `plans/OVERVIEW.md`'s y-protocols-derived numbering exactly. Each
`Sync` body is `[subType: u8][fields...]`:

```
SyncStep1:                     SyncStep2:                Update:
┌───────────────────┐          ┌───────────────────┐     ┌───────────────────┐
│ subType = 0x00      │          │ subType = 0x01      │     │ subType = 0x02      │
│ stateVector          │          │ ops: OpList (§3)     │     │ ops: OpList (§3)     │
│   (varint count,      │          └───────────────────┘     └───────────────────┘
│    then count ×        │
│    [varint agent,       │
│     varint seq])         │
└───────────────────┘
```

`StateVector` is `crdt::encodeStateVector`/`decodeStateVector`
(`crdt/encode.cpp`): `varint(entryCount)` then `entryCount ×
(varint(agent), varint(highestContiguousSeqSeen))`. An agent with no entry
is implicitly "nothing seen yet" (equivalent to next-expected-seq 0).

`Update.ops` is "usually one" element but the wire form supports batching —
a single `Update` frame can carry multiple ops (used when several local
ops accumulate between flushes, e.g. `localDelete` spanning multiple
origin-agent runs).

### Sync handshake sequence

Per connection, after the `Control` handshake (§6) completes:

```
client                                  server
  │  SyncStep1{clientSV}                   │
  ├────────────────────────────────────────►
  │                                         │  diff = doc.diffSince(clientSV)
  │  SyncStep2{diff}      (what client      │
  │◄────────────────────────────────────────┤  is missing)
  │  SyncStep1{serverSV}  (server's own,     │
  │◄────────────────────────────────────────┤  sent right after SyncStep2)
  │  SyncStep2{diff2}     (what server       │
  ├────────────────────────────────────────►│  is missing, computed by the
  │                                         │  client against serverSV)
  │  ── now "live": Update frames flow both ways as local edits happen ──
```

The client always initiates (`net::Client::runOneConnection` sends
`SyncStep1` right after receiving `Welcome`); the server only ever replies —
this is the reactive/y-protocols model the plan specifies. The server's own
`SyncStep1` reply (sent immediately after its `SyncStep2`, same connection,
no round trip in between) is what lets **offline client edits flow back
up**: without it the client would never learn what the server is missing
and would never send its own follow-up `SyncStep2`. (`net/relay_server.cpp`
has a comment on this exact point at the `SyncStep1` handling site, since
the plan's pitfalls list flags omitting it as "the classic bug here.")

`net::Client` reports `ConnState::Online` as soon as it has *received* the
server's `SyncStep1` and queued the UI-thread hop that will compute and
send its own `SyncStep2` reply (`net/client.cpp`'s `runOneConnection`
message pump: `setState(ConnState::Online, ...)` runs immediately after
`postToUi_(...)`, which only enqueues the closure — it does not wait for
that closure to run on the UI thread or for the resulting `SyncStep2` to
actually be written to the socket). So `Online` means "handshake sequence
seen through," not "our reply has been sent," let alone "acknowledged."

Live `Update` frames after the handshake are applied on receipt
(`onRemoteOps`/`applyAndBroadcastOnStrand`) with no further acknowledgment.

## 6. `Control` sub-messages (`topType = Control`)

```cpp
enum class ControlType : uint8_t { Hello = 0, Welcome = 1, Reject = 2 };
```

`Hello` is always the first frame sent by a client on every (re)connection;
the server's `runSession` requires it and rejects anything else received
first.

```
Hello (client → server):                Welcome (server → client):
┌────────────────────────┐              ┌────────────────────────┐
│ tag = 0x00               │              │ tag = 0x01               │
│ protocolVersion: varint  │              │ agentId: varint (§7)      │
│ docName: bytes (§2)       │              │ roomInfo: bytes (§2)       │
│ clientName: bytes (§2)     │              │  (free-form, e.g.           │
│ agentId: varint (§7)       │              │   "2 member(s)")             │
└────────────────────────┘              └────────────────────────┘

Reject (server → client):
┌────────────────────────┐
│ tag = 0x02               │
│ reason: bytes (§2)         │
└────────────────────────┘
```

The server closes the connection immediately after sending `Reject`
(`session->outbox.close()` then the socket is closed once `runSession`
unwinds). Reject is sent for:

- `protocolVersion != kProtocolVersion` ("unsupported protocol version")
- `docName` empty ("docName must not be empty")
- `agentId == 0` ("agent id 0 is reserved") — see §7
- `agentId` already active in the target room ("agent id already active in
  this room ... reconnect will pick a new one") — see §7

There is no re-Hello / renegotiation on an already-established connection:
`Control` frames received after the handshake (other than the initial
`Hello`) are silently ignored by the server's message pump, again for
forward compatibility rather than being treated as a protocol violation.

## 7. Agent-id assignment — **diverges from the plan**

`plans/phase-3-network.md` §3.1 specifies: *"Agent-id assignment: server
assigns unique agent ids on join (monotonic per room, persisted with the
room) — removes collision risk entirely."* **The implementation does not do
this.** Instead:

- The **client** generates a random 64-bit `agentId` (`std::random_device`
  seeding `std::mt19937_64`, see `editor::generate_random_agent_id()` in
  `editor/network_bridge.cpp`) **before any network I/O happens** and sends
  it in `Hello.agentId`.
- The **server does not assign or renumber it.** `Welcome.agentId` simply
  echoes back `Hello.agentId` unchanged.
- The server's role is **collision detection**, not assignment: each room
  tracks the set of currently-active agent ids
  (`RelayServer::Room::activeAgentIds`); a `Hello` whose `agentId` is
  already active in that room is rejected (`Reject`, "reconnect will pick a
  new one" — the client's reconnect path calls
  `generate_random_agent_id()` fresh each time it needs a new `Client`
  instance, though in the current editor integration one `Client` keeps
  one fixed `agentId` for its whole process lifetime and simply retries the
  *same* id on reconnect, which is safe because a clean disconnect frees
  the id from `activeAgentIds` on the server side first).
- `crdt::AgentId` value `0` is reserved
  (`net::kServerAgentId`, `net/relay_server.h`) for the **server's own
  headless per-room replica** — no client may claim it; `Hello{agentId=0}`
  is rejected outright.
- Ids are **not persisted** across server restarts (no room persistence
  exists yet at all — that is explicitly Phase 4 scope) and are **not
  monotonic** — they are independent random 64-bit values, not a per-room
  counter.

**Why this diverges:** `crdt::Document`'s agent id is fixed at construction
and is required before `Document::localInsert`/`localDelete` can be called.
The editor's local-first requirement — "runs standalone with no server
reachable, behaves as a normal offline editor" (Definition of Done) — means
a `Document` (and therefore an agent id) must exist and be usable *before*
any handshake could possibly occur, since the user may never connect to a
server at all in a given session. A literal server-assigned id is
incompatible with that ordering: there is no id to assign until a
connection exists, but there is no document to edit until an id exists.
Client-chosen id + server-side collision detection preserves the "no
collision risk" property probabilistically (a 64-bit random space makes an
accidental collision between two concurrently-active clients in one room
astronomically unlikely — the same justification the code comments at
`net/protocol.h`'s `Hello` doc comment and `net/relay_server.cpp`'s
`joinRoomOnStrand` use) while making offline-first startup possible. See
commit `e0e0fc8` ("net: add relay server...") for the original design note.

This is **not** a change to the `Id`/`Item`/`Document` Shared Contract in
`plans/OVERVIEW.md` (that contract says nothing about *how* an `AgentId` is
chosen, only its type) — it is a divergence from phase-3-network.md's task
description only, flagged here per that file's own instruction to
"document OURS as authoritative in docs/WIRE_FORMAT.md" when the real
implementation and the plan's sketch disagree.

## 8. Protocol version

`kProtocolVersion = 1` (`net/protocol.h`). There is **no separate
fixed-position "version byte"** anywhere in the frame — version negotiation
happens exactly once per connection, as the `protocolVersion` varint field
inside `Hello` (§6). The server compares it against its own
`kProtocolVersion` and sends `Reject` on any mismatch (no partial
compatibility / version ranges — exact match only). There is currently
only ever one version in existence, so this path is untested against a
genuinely different version in practice, only against the "wrong value"
case.

## 9. Backpressure

Both peers use a bounded, per-connection outbound queue
(`asio::experimental::concurrent_channel<void(std::error_code,
std::vector<std::byte>)>`) feeding a dedicated writer coroutine:

- **Server → client**, per session: capacity 256 frames
  (`net::kOutboxCapacity`, `net/relay_server.cpp`). When
  `applyAndBroadcastOnStrand` tries to broadcast an `Update` to a room
  member whose queue is already full (`try_send` fails), that member's
  **socket is force-closed** rather than blocking the broadcast for every
  other member — a slow reader is dropped, not allowed to stall the room.
  This is logged to stderr (`[relay] dropping agent <id>: outbound queue
  overflow (backpressure)`).
- **Client → server**: capacity 1024 frames (`net::kClientOutboxCapacity`,
  `net/client.cpp`). `Client::sendOp`/`enqueueFrame` are best-effort:
  `try_send` failing (queue full, or not currently connected at all) is
  silently dropped, never blocks the caller. This is safe because the
  outbound queue is **not** the delivery guarantee — the local
  `crdt::Document` already has the op applied before `sendOp` is ever
  called, and `diffSince()`-based catch-up sync on the next (re)connect is
  what actually guarantees eventual delivery, independent of whether any
  particular live `Update` frame made it out.

Neither direction retries a dropped/queue-full send — dropping (the
connection, or just the one frame, respectively) is the chosen policy in
both cases, matching the plan's explicit "document the choice" instruction
for the server side; the client side extends the same reasoning downward
(with a bigger buffer, since diffSince() there is a bigger fallback and
disconnection is already a normal offline state, not an error).

## 10. Reconnect

`net::Client` (`net/client.cpp`, `connectionLoop`) retries indefinitely
while `started_` is true: exponential backoff starting at 0.5 s, doubling
on each failed/dropped attempt, capped at 30 s, with up to 25% jitter added
on top of the current backoff value. A successful connection (reaching
`runOneConnection`, even if it later drops) resets backoff back to 0.5 s
for the next failure, so one brief blip doesn't compound into a long wait.
Every (re)connection re-runs the **entire** `Hello`/`Welcome` handshake
(§6) and the **entire** sync handshake (§5) from scratch — there is no
"resume" concept; `diffSince()` against whatever state vector each side
currently has is what makes this correct and complete regardless of how
long the disconnection lasted.

## 11. Errors

```cpp
enum class ProtocolError : uint8_t {
    UnexpectedEof, InvalidTag, VarintOverflow, TrailingBytes,
    FrameTooLarge, FrameEmpty,
};
```

The first four mirror `crdt::DecodeError` one-to-one (`net::fromDecodeError`
is a pure mapping function) with two `net`-specific additions
(`FrameTooLarge`, `FrameEmpty`) for the framing layer itself. Every decoder
in `net/protocol.cpp` requires the input span to be **exactly** consumed —
any leftover bytes after a complete, validly-tagged message is
`TrailingBytes`, not silently ignored. Both peers respond to any
`ProtocolError` the same way: log it and drop the connection (except
`FrameTooLarge`/malformed-`Hello`, which get an explicit `Reject` frame
first where the connection is still in a state where writing one is
possible — see §6).

## 12. Fuzzing

`net/fuzz_frame.cpp` is a standalone libFuzzer target (not part of the
default `ctest` run — libFuzzer binaries are run manually, same pattern as
Phase 2's `tests/fuzz_decode.cpp`) exercising
`net::decodeFrameContents`/`decodeSync`/`decodeControl` directly on
arbitrary bytes, standing in for "everything after the 4-byte length
prefix." This is possible without any networking stack because
`net/protocol.h` has zero `asio` dependency by design — parsing is pure.
Build and run:

```sh
cmake --preset debug -DCRDT_BUILD_FUZZERS=ON
cmake --build --preset debug --target fuzz_frame
mkdir -p corpus && ./build/debug/net/fuzz_frame -max_total_time=60 corpus/
```

The real-socket framing layer (`net/framing.cpp`, i.e. the length-prefix
read loop against a live TCP stream) is **not** fuzzable in the libFuzzer
sense — it needs a live socket — and is instead covered by
`net/framing_test.cpp`'s real-socket tests (byte-at-a-time partial
delivery, a hostile length prefix, a truncated stream).

## 13. What is intentionally not on the wire yet

- **Awareness / presence** (cursors, colors, online-user list): `topType =
  Awareness` is reserved and inert (§4) — Phase 4 scope.
- **Suggestions** (AI-participant tracked edits): `topType = Suggestion` is
  reserved and inert (§4) — Phase 5 scope.
- **`crdt::Snapshot`** (`crdt/encode.h`'s whole-document encode/decode,
  agent id + full item list) has no frame representation at all — it is a
  from-scratch load/save format intended for Phase 4 persistence
  (client/server snapshot + op log), not a substitute for `diffSince()`-based
  delta sync, and nothing in `net/` currently sends or expects one.
- **Authentication**: none. Any client that can open a TCP connection to
  the relay server can join any room by name and claim any unclaimed
  64-bit agent id. Explicitly out of scope per the phase plan ("No auth —
  note it").
