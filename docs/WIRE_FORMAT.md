# Wire Format

Authoritative reference for the TCP protocol spoken between `editor`/`agent`
(`net::Client`, `net/client.{h,cpp}`) and the relay server (`net::RelayServer`,
`net/relay_server.{h,cpp}`). Parsing/encoding lives in `net/protocol.{h,cpp}`,
`net/awareness.{h,cpp}`, and `net/suggestion.{h,cpp}` (all pure, no I/O —
directly fuzzable, see "Fuzzing" below); the coroutine socket plumbing on
top of them lives in `net/framing.{h,cpp}`.

This document describes the **implementation as it actually exists**, not
the plan's original sketch. Several points below diverge from
`plans/phase-3-network.md`/`plans/phase-4-presence-persistence.md`/
`plans/phase-5-ai-agent.md`/`plans/OVERVIEW.md`'s wire-protocol contract;
each is called out explicitly where it occurs, with the reason. Everything
else (frame shape, varint convention, `Sync`/`Awareness`/`Suggestion`
sub-type numbering) matches the plans as written.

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
`crdt/encode.{h,cpp}` by `net/protocol.cpp` and `net/awareness.cpp`:

| Type | Layout |
|---|---|
| length-prefixed bytes/string (`putBytes`/`getBytes`) | `varint(byteLen)` then `byteLen` raw bytes (UTF-8 text and opaque blobs both use this — there is no separate string type) |
| `Id` (`putId`/`getId`) | `varint(agent)` then `varint(seq)` — `crdt::Id{AgentId agent, uint64_t seq}` |
| `optional<Id>` (`putOptionalId`/`getOptionalId`) | one tag byte, `0x00` = `nullopt` (no further bytes) or `0x01` = present (followed by an `Id`); any other tag byte is `InvalidTag` |

A claimed length/count that exceeds the number of bytes actually remaining
in the input is rejected as `UnexpectedEof` rather than looping or
allocating an unbounded amount — this rule applies uniformly to
`getBytes`, op-list counts, state-vector entry counts, and awareness
entry-list counts.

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
- **`Awareness` (1)** — presence (Phase 4): remote cursors/selections and a
  colored name per client. See §6. Implemented as of Phase 4; the frame
  body is a real `net::AwarenessMessage` (`net/awareness.{h,cpp}`), not
  `RawReserved`.
- **`Control` (2)** — see §7. Implemented.
- **`Suggestion` (3)** — AI-participant tracked-edit proposals (Phase 5):
  `Propose`/`Withdraw`/`Resolved` messages from an agent peer, reviewed and
  accepted or rejected by a human. See §8. Implemented as of Phase 5; the
  frame body is a real `net::SuggestionMessage` (`net/suggestion.{h,cpp}`),
  not `RawReserved`. `Awareness` got this same "reserved and inert until
  its phase implements it" treatment before Phase 4 implemented it, and
  Sync/Control were always real from Phase 3 onward.
- With every `TopType` value (0–3) now decoding to a real message shape,
  `net::RawReserved` has been **removed** from `net/protocol.h` entirely —
  it has no remaining use (there is no other reserved-but-unimplemented
  `topType` left to hold a place for). `FrameBody` is now
  `std::variant<SyncMessage, ControlMessage, AwarenessMessage, SuggestionMessage>`.
- Any other `topType` byte value (4–255) is `ProtocolError::InvalidTag`.

`net::decodeFrameContents` (`net/protocol.cpp`) is the single dispatch point
for all of the above, and the exact function `net/fuzz_frame.cpp` fuzzes
(§15) — it is also what `net/framing.cpp`'s `readFrame` calls once it has a
complete length-delimited frame off the socket, so the fuzzer and the real
socket path share one code path for body parsing. Dispatch for `Awareness`
calls `net::decodeAwareness` (`net/awareness.cpp`) and wraps its
`crdt::DecodeError` into `ProtocolError` via `fromDecodeError` — the same
mapping every other decoder in this file goes through; `net/awareness.h`
deliberately does not depend on `net/protocol.h` (it would be circular,
since `protocol.h` includes `awareness.h` for the `FrameBody` variant), so
its own codecs return `crdt::DecodeError` directly, matching
`crdt/encode.h`'s own decoders.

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

Per connection, after the `Control` handshake (§7) completes:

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

## 6. `Awareness` sub-messages (`topType = Awareness`) — Phase 4

Ephemeral presence (remote cursors/selections + a name + a color per
client) — **deliberately not a CRDT**: a per-client last-write-wins
register with a monotonic per-client clock and a wall-clock idle timeout.
There is no delta sync (an entry is a handful of bytes; the whole entry is
always sent) and no history — an accepted update simply REPLACES whatever
was there for that `clientId`, it does not merge with it. This is the
frozen schema from `plans/OVERVIEW.md`'s "Awareness state schema" section,
implemented as specified; see `net/awareness.h`'s file-level comment for
why an LWW register (not a CRDT) is the right tool here.

An `Awareness` body is a flat list of entries, no sub-type byte (unlike
`Sync`/`Control` — there's only one message shape):

```
varint(entryCount)
repeated entryCount times:
    varint(clientId)          // == crdt::AgentId; same identity space as Hello/Welcome's agentId.
    varint(clock)              // monotonic per clientId, bumped on every send by that client.
    tag: u8                     // 0x00 = offline (state below is absent), 0x01 = state follows.
    [ if tag == 0x01:
        name: bytes (§2)
        colorIndex: u8
        cursor:
            anchor: Id? (§2)   // nullopt = END (see below).
            head: Id? (§2)     // nullopt = END.
    ]
```

- **`clientId`** is the same 64-bit id as `Hello.agentId`/`Welcome.agentId`
  (§9) — awareness and the CRDT/handshake share one identity space, not a
  separate one.
- **`clock`** is a per-`clientId` monotonic counter (starts at 1 on a
  client's first send this connection, incremented on every send after
  that, including heartbeats — see below). It exists purely to resolve
  "which of this client's own updates is newest" when frames can arrive
  out of order relative to each other across relay hops; it is NOT a
  causality mechanism the way `crdt::StateVector` is, and different
  clients' clocks are never compared against each other.
- **`tag = 0x00` ("offline")** is a distinct wire value from simply not
  appearing in a message at all — it means "this client just went
  offline," and a receiver that accepts it (i.e. its `clock` is newer than
  whatever it already has for that `clientId`) removes the entry entirely
  rather than storing a null state.
- **`anchor`/`head`** are each either a `crdt::Id` (the id of the character
  immediately to the RIGHT of that cursor endpoint, in document order) or
  `nullopt`, which means **END** — the very end of the document (no
  character to the right). `anchor == head` is a plain caret; `anchor !=
  head` is a selection range. Cursors are anchored to CRDT char ids, not
  byte offsets, because offsets shift under concurrent remote edits;
  `crdt::resolveAnchorToVisibleIndex`/`visibleIndexToAnchor`
  (`crdt/anchor.{h,cpp}`) convert between an id and a visible byte offset.
  If the anchor character has been tombstoned (deleted) by the time a peer
  resolves it, `resolveAnchorToVisibleIndex` falls forward to the nearest
  still-live character (or END, if nothing live follows) — see that
  function's own doc comment for the exact rule, and its unit tests for
  the tombstoned-anchor case specifically.

### LWW merge, timeout, and rate limiting

Implemented by `net::AwarenessTable` (`net/awareness.h`), a pure (no I/O,
no timers) presence table used by both `editor/network_bridge.cpp` and
tests:

- **Keep iff newer**: an incoming entry for `clientId` replaces whatever's
  stored iff its `clock` is *strictly* greater than the stored one's (an
  equal or older clock is dropped — a stale/replayed/duplicated frame).
  The very first entry ever seen for a `clientId` is always accepted
  regardless of its clock value.
- **Timeout**: an entry not refreshed (received, whether or not its VALUE
  changed) for `kAwarenessTimeout` = **30 s** is swept
  (`AwarenessTable::sweepExpired`) — the y-protocols convention
  `plans/OVERVIEW.md`'s schema section specifies.
- **Heartbeat**: `net::Client` re-broadcasts its own last-known local state
  every `kAwarenessHeartbeatInterval` = **15 s**, bumping the clock each
  time, purely so a peer's 30 s timeout never fires just because the local
  user is idle (not typing/moving the cursor), not disconnected. This
  interval is a **provider default, not part of the frozen schema** —
  `plans/OVERVIEW.md` doesn't pin a number, `plans/phase-4-presence-persistence.md`
  suggests "~15 s" explicitly as "a provider default, not spec."
- **Rate limiting**: local cursor/selection changes are coalesced to at
  most one send per `kAwarenessMinSendInterval` = **50 ms** (≤ 20 msg/s).
  `net::Client::sendAwareness` implements this as debouncing, not
  queueing: a burst of calls within one interval only ever results in ONE
  eventual send, carrying whatever the LATEST call's state was — earlier
  calls in the burst are superseded, never buffered and sent later. This
  is the "coalesce, don't queue" requirement `plans/phase-4-presence-persistence.md`'s
  pitfalls list calls out (a fast typist must not flood the room).

### Server relay and disconnect-null — **our extension beyond the plan**

The relay server relays `Awareness` frames between room members exactly
like it relays `Sync` `Update` frames (same bounded-outbound-queue
backpressure policy, §11) via `RelayServer::broadcastAwarenessOnStrand`,
but **never touches the room's `crdt::Document`/`OpBuffer`** doing so — see
`net/relay_server.h`'s file-level comment and
`plans/phase-4-presence-persistence.md`'s "awareness never touches
Document state" acceptance criterion, which this structural separation
(not just convention) satisfies.

`plans/OVERVIEW.md`'s schema section only specifies the 30 s timeout for
removing a stale entry. **This implementation additionally injects a
synthesized `state = null` (tag `0x00`) entry for a session's `clientId`
the moment that session's socket closes** (`RelayServer::leaveRoomOnStrand`),
using `lastAwarenessClock + 1` (tracked per `Session`, the newest clock
that client has ever sent) as the entry's clock — guaranteed strictly
newer than anything that client sent, so peers' LWW merge always accepts
it. This is **our own extension**, not in the plan's spec: it makes a
departed peer's cursor disappear immediately instead of waiting out the
full 30 s timeout, and is exactly what the acceptance criterion "closing
one removes its cursor promptly (null on disconnect)" describes. A session
that never broadcast any awareness state (`lastAwarenessClock == 0`) gets
no synthesized message — nothing to null out.

## 7. `Control` sub-messages (`topType = Control`)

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
│ protocolVersion: varint  │              │ agentId: varint (§9)      │
│ docName: bytes (§2)       │              │ roomInfo: bytes (§2)       │
│ clientName: bytes (§2)     │              │  (free-form, e.g.           │
│ agentId: varint (§9)       │              │   "2 member(s)")             │
└────────────────────────┘              │ colorIndex: u8 (Phase 4)      │
                                        └────────────────────────┘

Reject (server → client):
┌────────────────────────┐
│ tag = 0x02               │
│ reason: bytes (§2)         │
└────────────────────────┘
```

`Welcome.colorIndex` (**Phase 4 addition** to the `Welcome` shape — the
struct itself is `net/`'s own implementation detail, not part of the
`Id`/`Item`/`Document` Shared Contract, so extending it is not a contract
change) is the presence color (`AwarenessState::colorIndex`, §6) this
client should use for its own cursor — assigned server-side, round-robin
over an 8-color palette (`net::kAwarenessPaletteSize`) by the client's
position in `RelayServer::Room::members` at join time
(`RelayServer::joinRoomOnStrand`), reused as members leave/rejoin. The
actual 8 color VALUES are a rendering concern owned by `editor/palette.h`
(kept out of `net/`, which only needs the palette's size to assign
indices).

The server closes the connection immediately after sending `Reject`
(`session->outbox.close()` then the socket is closed once `runSession`
unwinds). Reject is sent for:

- `protocolVersion != kProtocolVersion` ("unsupported protocol version")
- `docName` empty ("docName must not be empty")
- `agentId == 0` ("agent id 0 is reserved") — see §9
- `agentId` already active in the target room ("agent id already active in
  this room ... reconnect will pick a new one") — see §9

There is no re-Hello / renegotiation on an already-established connection:
`Control` frames received after the handshake (other than the initial
`Hello`) are silently ignored by the server's message pump, again for
forward compatibility rather than being treated as a protocol violation.

## 8. `Suggestion` sub-messages (`topType = Suggestion`) — Phase 5

```cpp
enum class SuggestionType : uint8_t { Propose = 0, Withdraw = 1, Resolved = 2 };
```

AI-participant tracked-edit proposals: an agent peer (`agent/`, its own CRDT
replica exactly like any editor client — see `plans/phase-5-ai-agent.md`)
proposes a minimal edit; a human reviews it in the editor and accepts or
rejects it. **Deliberately not a CRDT and not persisted** — the same
ephemeral, single-current-lifecycle treatment `Awareness` gets (§6), for the
same reason: a suggestion has no history to merge, only a current lifecycle
state (proposed → withdrawn-or-resolved), not an append-only log of edits
every replica must converge on. `net/suggestion.h`'s own file comment states
this explicitly, matching `net/awareness.h`'s.

Unlike `Awareness`, a `Suggestion` body is `[subType: u8][fields...]` — one
message KIND per frame, the same convention `Sync`/`Control` use (§5/§7),
not a batched entry list: `Propose`/`Withdraw`/`Resolved` are singular
events, not "current full state" the way an awareness entry is.

```
Propose:
┌────────────────────────────┐
│ subType = 0x00               │
│ suggestionId: varint          │
│ agentClientId: varint          │
│ anchorStart: Id? (§2)            │
│ anchorEnd: Id? (§2)                │
│ originalText: bytes (§2)             │
│ replacement: bytes (§2)                 │
│ rationale: bytes (§2)                     │
└────────────────────────────┘

Withdraw:                              Resolved:
┌────────────────────────────┐        ┌────────────────────────────┐
│ subType = 0x01               │        │ subType = 0x02               │
│ suggestionId: varint          │        │ suggestionId: varint          │
│ agentClientId: varint          │        │ outcome: u8 (0 = accepted,      │
└────────────────────────────┘        │             1 = rejected)          │
                                      └────────────────────────────┘
```

- **`suggestionId`** is a random 64-bit value minted by the PROPOSING AGENT
  (see `agent::AgentRunner::generateSuggestionId`, `agent/runner.cpp`) —
  same collision-probabilistic reasoning as `AgentId` itself (§9): a 64-bit
  random space makes an accidental collision between two suggestions
  astronomically unlikely, and this project has no auth to prevent a
  malicious one anyway (§16). It is a bare identifier, not derived from
  `agentClientId` or any `crdt::Id` in any way.
- **`agentClientId`** is the proposing agent's own `clientId` — the SAME
  64-bit identity space `Hello`/`Welcome`/`Awareness` entries share (§9),
  not a separate one. Carried on `Withdraw` too (for observability/logging)
  but not enforced: any session can withdraw any `suggestionId` it knows
  about, matching this project's blanket "no auth" stance (§16).
- **`anchorStart`/`anchorEnd`** are each either a `crdt::Id` (the id of the
  character immediately to the RIGHT of that endpoint, in document order)
  or `nullopt`/END — the exact same convention `AwarenessState::cursor`
  uses (§6), resolved via the same `crdt::resolveAnchorToVisibleIndex`/
  `visibleIndexToAnchor` (`crdt/anchor.h`). `anchorStart == anchorEnd` (both
  resolving to the same visible index) is a pure insertion — nothing is
  removed, only `replacement` is inserted at that position (e.g.
  `FakeBrain`'s "flag a TODO line" and "complete Lorem ipsum" rules,
  `agent/fake_brain.cpp`, never delete anything).
- **`originalText`** is the live text spanning `[anchorStart, anchorEnd)` AS
  OBSERVED BY THE PROPOSER at the moment it built the message — **an
  additive field beyond `plans/phase-5-ai-agent.md`'s literal message
  sketch**, flagged here per that file's own "document OURS as
  authoritative in docs/WIRE_FORMAT.md" instruction (the same instruction
  §9's agent-id divergence note already cites), the same way Phase 4
  additively extended `Welcome` with `colorIndex`. It exists specifically to
  make the accept-time race check below well-defined and reproducible:
  without a captured "what it looked like when proposed" baseline, an
  accepting client would have nothing to compare the CURRENT live text
  against to decide whether the range "changed meaningfully" since the
  proposal — exactly the behavior `plans/phase-5-ai-agent.md` 5.2 requires
  ("resolve anchors at accept time; if the range changed meaningfully since
  the proposal... reject-with-stale instead of applying blindly").
- **`replacement`**/**`rationale`** are the proposed replacement text and a
  short human-readable explanation, both opaque UTF-8 bytes (§2), rendered
  by the editor's suggestion panel (`editor/editor_component.cpp`).
- **`outcome`** (`Resolved` only) is `0x00 = accepted` or `0x01 = rejected`
  — any other byte value is `InvalidTag`. There is **no third wire value
  for "stale"**: a suggestion whose range drifted since it was proposed and
  is therefore rejected at accept time (see below) is resolved as an
  ordinary `Resolved{outcome=rejected}`, identical on the wire to a human
  explicitly pressing reject — "reject-with-stale" is a LOCAL decision the
  accepting client makes about WHY it's rejecting, not something other
  peers need to distinguish from an ordinary rejection.

### Accept-time staleness (the required race check)

Accepting a suggestion NEVER happens on the proposing agent's own process —
`plans/phase-5-ai-agent.md`'s #1 pitfall. The accepting HUMAN's client
(`editor::NetworkBridge::accept_suggestion`, `editor/network_bridge.cpp`)
resolves `anchorStart`/`anchorEnd` against **its own CURRENT** `Document`
(`net::checkSuggestionStale`, `net/suggestion.{h,cpp}`) — not the state at
proposal time — and materializes the live text currently spanning the
resolved range. If that text no longer equals `originalText`, the
suggestion is treated as stale: nothing is applied, and
`Resolved{rejected}` is broadcast instead of a blind apply into text that
has moved out from under it. This single text-equality check subsumes an
explicitly-dead anchor too (a fully-deleted or never-seen anchor id
resolves to a degenerate/empty range, which fails the equality check the
same way a partially-edited range does) — see `net/suggestion.cpp`'s
`checkSuggestionStale` for the exact algorithm and `net/suggestion_test.cpp`
/ `agent/runner_loopback_test.cpp` for the concurrent-edit race this is
built to catch, asserted end-to-end over real sockets.

If the check passes, the accepting client applies
`crdtText.erase(range) + crdtText.insert(range, replacement)` on **its own**
`Document` — which broadcasts as a completely ordinary `Sync` `Update`
(§5), not a `Suggestion` message — and only THEN broadcasts
`Resolved{accepted}`. This is how CRDT convergence guarantees apply "for
free" to the agent: the agent never needs to be online, or even exist
anymore, for the edit to reach every other replica.

### Server relay

The relay server relays `Suggestion` frames between room members exactly
like it relays `Awareness` frames (§6) — same bounded-outbound-queue
backpressure policy (§11) — via `RelayServer::broadcastSuggestionOnStrand`,
and, like `broadcastAwarenessOnStrand`, **never touches the room's
`crdt::Document`/`OpBuffer`** doing so. Unlike `Awareness`'s disconnect-null
synthesis (§6), there is no server-side action on a proposing agent's
disconnect — a departed agent's still-active suggestions simply remain in
every peer's `net::SuggestionTable` until a human explicitly resolves them,
or forever otherwise (see the known limitation below).

The relay excludes the sending session from its own broadcast (same policy
as every other message type this server relays) — a client resolving its
OWN suggestion (accept/reject) never receives its own `Resolved`/`Withdraw`
echoed back, and so must apply that message to its own
`net::SuggestionTable` directly rather than waiting on the wire round trip
(`net::test::TestPeer::resolveSuggestionLocally`, mirrored by
`NetworkBridge::accept_suggestion`/`reject_suggestion`).

### Known limitations (documented, not silently swept under the rug)

- **No catch-up for late joiners.** Unlike `Sync` (whose `SyncStep1`/
  `SyncStep2` handshake, §5, guarantees a late joiner learns the full
  document state) and even `Awareness` (whose 15s heartbeat means a late
  joiner sees current presence within one heartbeat interval, §6),
  `Suggestion` messages have **no heartbeat and no handshake-time replay at
  all**. A client that joins after a suggestion was proposed will never see
  it unless the proposing agent re-proposes it — and `agent::AgentRunner`'s
  reconcile loop only does that in response to a document CHANGE, not on a
  timer (see `agent/runner.cpp`'s `reconcileProposals`). This is a real,
  accepted limitation of the ephemeral design, not an oversight.
- **No expiry.** Unlike `Awareness`'s 30s idle timeout (§6), a
  `net::SuggestionTable` entry lives until an explicit `Withdraw`/
  `Resolved` — there is no TTL. A suggestion nobody ever acts on (and whose
  proposing agent never withdraws it, e.g. because it disconnected) lingers
  in every connected peer's table indefinitely.

## 9. Agent-id assignment — **diverges from the plan**

`plans/phase-3-network.md` §3.1 specifies: *"Agent-id assignment: server
assigns unique agent ids on join (monotonic per room, persisted with the
room) — removes collision risk entirely."* **The implementation does not do
this.** Instead:

- The **client** generates a random 64-bit `agentId` (`std::random_device`
  seeding `std::mt19937_64`, see `editor::generate_random_agent_id()` in
  `editor/network_bridge.cpp`) **before any network I/O happens** and sends
  it in `Hello.agentId`. This happens exactly once per PROCESS launch
  (`editor/main.cpp` calls it once in `run_collab`) — restarting the
  editor process always picks a fresh id, even if `crdt::storage::load()`
  (§13) restores a document previously authored under a different id (see
  §13's own note on why the loader never resurrects an old id).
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
- Ids are **not persisted** across server restarts and are **not
  monotonic** — they are independent random 64-bit values, not a per-room
  counter. (Phase 4 does now persist ROOM CONTENT across server restarts,
  §13 — but not agent-id bookkeeping, which is per-connection/session
  state, not document state.)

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

## 10. Protocol version

`kProtocolVersion = 1` (`net/protocol.h`). There is **no separate
fixed-position "version byte"** anywhere in the frame — version negotiation
happens exactly once per connection, as the `protocolVersion` varint field
inside `Hello` (§7). The server compares it against its own
`kProtocolVersion` and sends `Reject` on any mismatch (no partial
compatibility / version ranges — exact match only). There is currently
only ever one version in existence, so this path is untested against a
genuinely different version in practice, only against the "wrong value"
case. Phase 4's `Awareness` implementation and `Welcome.colorIndex`
addition did NOT bump this version — both are additive (a pre-Phase-4 peer
simply never sends/expects them, per §4's forward-compatibility framing).

## 11. Backpressure

Both peers use a bounded, per-connection outbound queue
(`asio::experimental::concurrent_channel<void(std::error_code,
std::vector<std::byte>)>`) feeding a dedicated writer coroutine — this
applies uniformly to `Sync` `Update` frames AND `Awareness` frames (both go
through the same per-session/per-connection outbox and the same
`RelayServer::broadcastFrameOnStrand` helper server-side):

- **Server → client**, per session: capacity 256 frames
  (`net::kOutboxCapacity`, `net/relay_server.cpp`). When a broadcast (an
  `Update` via `applyAndBroadcastOnStrand`, or an `Awareness` frame via
  `broadcastAwarenessOnStrand`/the disconnect-null send in
  `leaveRoomOnStrand`) tries to reach a room member whose queue is already
  full (`try_send` fails), that member's **socket is force-closed** rather
  than blocking the broadcast for every other member — a slow reader is
  dropped, not allowed to stall the room. This is logged to stderr
  (`[relay] dropping agent <id>: outbound queue overflow (backpressure)`).
- **Client → server**: capacity 1024 frames (`net::kClientOutboxCapacity`,
  `net/client.cpp`). `Client::sendOp`/`sendAwareness`/`enqueueFrame` are
  best-effort: `try_send` failing (queue full, or not currently connected
  at all) is silently dropped, never blocks the caller. This is safe for
  `Sync` because the outbound queue is **not** the delivery guarantee —
  the local `crdt::Document` already has the op applied before `sendOp` is
  ever called, and `diffSince()`-based catch-up sync on the next
  (re)connect is what actually guarantees eventual delivery. For
  `Awareness` there is no equivalent catch-up mechanism (no delta sync,
  §6) — a dropped awareness frame is simply gone, which is acceptable
  because presence is inherently ephemeral and self-correcting: the next
  local cursor move or the next 15 s heartbeat re-sends current state
  regardless.

Neither direction retries a dropped/queue-full send — dropping (the
connection, or just the one frame, respectively) is the chosen policy in
both cases, matching the plan's explicit "document the choice" instruction
for the server side; the client side extends the same reasoning downward
(with a bigger buffer, since diffSince() there is a bigger fallback and
disconnection is already a normal offline state, not an error).

## 12. Reconnect

`net::Client` (`net/client.cpp`, `connectionLoop`) retries indefinitely
while `started_` is true: exponential backoff starting at 0.5 s, doubling
on each failed/dropped attempt, capped at 30 s, with up to 25% jitter added
on top of the current backoff value. A successful connection (reaching
`runOneConnection`, even if it later drops) resets backoff back to 0.5 s
for the next failure, so one brief blip doesn't compound into a long wait.
Every (re)connection re-runs the **entire** `Hello`/`Welcome` handshake
(§7) and the **entire** sync handshake (§5) from scratch — there is no
"resume" concept; `diffSince()` against whatever state vector each side
currently has is what makes this correct and complete regardless of how
long the disconnection lasted. The awareness heartbeat (`net::Client`'s
`armAwarenessHeartbeat`, §6) keeps running across reconnects/backoff waits
unconditionally — `enqueueFrame`'s "not connected right now" no-op makes
sending while offline harmless, the same policy `sendOp` already had.

## 13. Local-first persistence (Phase 4) — file format, not wire format

Not a wire protocol at all — `crdt::Snapshot`/`crdt::storage` have no frame
representation and nothing in `net/` sends or expects one (see §16). Two
plain files, sharing one base path, implemented in `crdt/storage.{h,cpp}`
(the one place in `crdt/` allowed to touch the filesystem — `crdt/`'s core
stays pure) and used identically by both the editor client
(`editor/main.cpp`'s `run_collab`, base path = the document/room name, NOT
the display filename — see that function's own doc comment) and the relay
server (`net/relay_server.cpp`, base path = `--data-dir`/`docName`, one
pair of files per room):

```
<basePath>.snapshot  -- one crdt::encodeSnapshot(Snapshot) blob, the WHOLE
                         file: agent id + item list (incl. tombstones) +
                         state vector.
<basePath>.oplog      -- append-only:
                         repeated [varint(byteLen)][byteLen bytes of
                         crdt::encodeOp(op)] -- every op applied (local or
                         remote) since the last time .snapshot was written.
```

`crdt::Snapshot` (`crdt/encode.h`) gained a `stateVector` field in Phase 4
— it did not exist before and is **not derivable from `items` alone**: a
`DeleteOp` consumes a seq from the *deleting* replica's own clock
(`DeleteOp::opId`) without creating any new `Item` bearing that id, so
recomputing a state vector purely from the max seq seen per agent across
`items`' own ids would silently under-report exactly the agents who have
ever deleted someone else's (or their own already-superseded) characters.
This is additive to `Snapshot`'s shape, not a change to the frozen
`Id`/`Item`/`Document`/`StateVector` Shared Contract in `plans/OVERVIEW.md`.

- **Load** (`crdt::storage::load`): reads `.snapshot` (if present, else
  starts from an empty document) then replays `.oplog` on top via
  `Document::applyRemote`. A corrupt/undecodable snapshot is treated as
  absent (best-effort: start empty, replay the whole oplog). A
  truncated/corrupt TAIL of the oplog (e.g. a torn write from a crash
  mid-append) stops replay at the first byte offset that doesn't parse,
  keeping everything successfully parsed before it — "keep what parses,
  warn, continue," never "refuse to open." **The caller's `agent`
  parameter always wins** for the loaded Document's future-edit identity —
  `Snapshot::agent` (whichever replica originally wrote the file) is
  deliberately never used to override it. This matters concretely: since
  agent ids are freshly randomized every process launch (§9), two
  independent processes loading the SAME on-disk snapshot (e.g. two
  `editor --offline` instances on the same doc, no server in the loop to
  detect a collision) must never resume as the same agent id, or they'd
  mint colliding `(agent, seq)` pairs the moment either one edits. Every
  character already recorded in the snapshot keeps its own original
  authorship via each `Item`'s own `id.agent` regardless of this choice.
- **Write** (`crdt::storage::Writer`): buffered — `append()` only touches
  memory; `flush()` is what actually writes the buffered ops to
  `.oplog` (append mode). **Not called per keystroke** (the stated
  durability trade-off: a bounded window of unwritten edits between
  flushes is the accepted cost of not fsyncing constantly) — callers flush
  on save (Ctrl-S), on quit, and on a periodic timer (editor: 5 s
  background thread hopping onto the UI thread via `screen.Post`, same
  mechanism `net::Client` uses for its own UI-thread callbacks; server:
  one steady_timer per room, `kRoomFlushInterval` = 5 s,
  `RelayServer::roomFlushLoop`, spawned onto the room's own strand).
- **Compaction**: once `.oplog`'s size exceeds `kCompactionRatio` (4×)
  `.snapshot`'s size, `flush()` calls `compact()`: writes a FRESH snapshot
  from the Document's current live state, atomically (temp file + rename —
  POSIX rename is atomic on the same filesystem, so a reader/crash never
  observes a half-written snapshot), THEN empties `.oplog`. Writing the new
  snapshot before truncating the oplog means a crash between the two steps
  leaves a valid (if not-yet-minimal) on-disk state: replaying the
  still-present old oplog tail on top of the new snapshot is a safe no-op
  for every entry (`Document::applyRemote` is idempotent — an
  already-covered op returns `Applied{}` without re-touching state or
  re-appending to `opLog_`).
- **Known limitation** (documented, not silently swept under the rug):
  after `load()`, a restored `Document`'s in-memory `opLog_` only contains
  ops replayed from `.oplog` — `Document::fromSnapshot` deliberately starts
  it EMPTY (a snapshot's item order is already the fully-resolved document
  order; replaying it through `integrate()` would be both redundant and
  wrong). Consequently `diffSince()` against a peer's state vector can only
  answer for history back to the LAST on-disk snapshot; a brand-new peer
  with an empty state vector meeting this replica for the FIRST TIME right
  after it has already compacted cannot receive the pre-snapshot history
  through this mechanism alone. This does not affect the supported
  "offline edit → close → reopen → reconnect to a peer this replica has
  already synced with" flow (that peer already has the pre-snapshot
  history from the earlier sync) — `net/persistence_integration_test.cpp`
  exercises exactly that flow end-to-end, and its own commit history notes
  that using `compact()` instead of a plain `flush()` before the simulated
  restart hits this exact limitation, confirming it's real and not merely
  theoretical.

## 14. Errors

```cpp
enum class ProtocolError : uint8_t {
    UnexpectedEof, InvalidTag, VarintOverflow, TrailingBytes,
    FrameTooLarge, FrameEmpty,
};
```

The first four mirror `crdt::DecodeError` one-to-one (`net::fromDecodeError`
is a pure mapping function) with two `net`-specific additions
(`FrameTooLarge`, `FrameEmpty`) for the framing layer itself. Every decoder
in `net/protocol.cpp`/`net/awareness.cpp` requires the input span to be
**exactly** consumed — any leftover bytes after a complete, validly-tagged
message is `TrailingBytes`, not silently ignored. Both peers respond to any
`ProtocolError` the same way: log it and drop the connection (except
`FrameTooLarge`/malformed-`Hello`, which get an explicit `Reject` frame
first where the connection is still in a state where writing one is
possible — see §7).

## 15. Fuzzing

`net/fuzz_frame.cpp` is a standalone libFuzzer target (not part of the
default `ctest` run — libFuzzer binaries are run manually, same pattern as
Phase 2's `tests/fuzz_decode.cpp`) exercising
`net::decodeFrameContents`/`decodeSync`/`decodeControl`/`decodeAwareness`/
`decodeSuggestion` directly on arbitrary bytes, standing in for "everything
after the 4-byte length prefix." This is possible without any networking
stack because `net/protocol.h`/`net/awareness.h`/`net/suggestion.h` have
zero `asio` dependency by design — parsing is pure. Build and run:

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
`net/awareness_test.cpp` and `net/suggestion_test.cpp` additionally each
have a deterministic (non-libFuzzer) truncation sweep over a valid
`AwarenessMessage`/`SuggestionMessage` encoding respectively, so decoder
robustness has cheap coverage under plain `ctest` too, no clang/sanitizer
build required to exercise it.

## 16. What is intentionally not on the wire yet

- **`crdt::Snapshot`/persistence** (§13) has no FRAME representation at
  all — it is a from-scratch file load/save format, not a substitute for
  `diffSince()`-based delta sync, and nothing in `net/` sends or expects
  one over the wire.
- **Authentication**: none. Any client that can open a TCP connection to
  the relay server can join any room by name and claim any unclaimed
  64-bit agent id. Explicitly out of scope per the phase plan ("No auth —
  note it").
- **Awareness entry authentication/validation**: the relay server does not
  verify that an `Awareness` frame's entries actually belong to the
  sending session's own `agentId` before relaying them (a session COULD
  claim to speak for a different `clientId`) — no different in spirit from
  the pre-existing "no auth" stance on `Sync`/`Control`, called out here
  specifically because Phase 4 is what actually introduces
  client-originated presence data into the relay path.
