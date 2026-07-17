# Phase 3 — Networking & Delta Sync (2–3 weeks)

**Goal:** multi-machine live collaboration: Asio C++20-coroutine TCP transport, a relay server hosting a headless replica per document, state-vector delta sync (SyncStep1/2/Update), reconnect with offline convergence — and the editor switched from gap buffer to CRDT as its document source.
**Depends on:** Phase 2 (uses Document/OpBuffer/encode); integrates Phase 1's editor.
**Modules:** `net/`, `editor/` (integration), `docs/WIRE_FORMAT.md`.
**Read first:** `plans/OVERVIEW.md` — wire protocol contract; verify message-type numbering against current y-protocols PROTOCOL.md/source before finalizing, then document OURS as authoritative in `docs/WIRE_FORMAT.md`.

## Design (settled)
- **Star topology relay; server is a peer.** The server holds a headless `Document` (+ OpBuffer) per room. Late joiners sync against the server replica. Client initiates sync; the server never initiates (reactive server, y-protocols model).
- **TCP + hand-rolled framing.** `[u32 LE length][u8 topType][body]`; topType `0=Sync, 1=Awareness(Phase 4), 2=Control, 3=Suggestion(Phase 5)`. Sync sub-type byte: `0=SyncStep1(state vector), 1=SyncStep2(ops), 2=Update(single/batched live ops)`.
- **Concurrency model:** one `io_context`; every per-connection coroutine chain runs on a strand; the document itself is touched only from a single logical strand per room (server) / the UI thread hand-off queue (client). No locks around CRDT state — serialize by strand. TSan is the referee.

## Tasks

### 3.1 Framing + protocol lib (`net/protocol.{h,cpp}`)
- Frame reader/writer coroutines over `asio::ip::tcp::socket`: read exact 4-byte length → read payload → dispatch by type byte. Max-frame-size guard (protect against garbage length), clean error on malformed input (`std::expected`), connection dropped on protocol violation.
- Control messages: `Hello{protocolVersion, docName, clientName}` → `Welcome{yourAgentId?, roomInfo}`. **Agent-id assignment:** server assigns unique agent ids on join (monotonic per room, persisted with the room) — removes collision risk entirely; client uses it for its Document. Document the decision in WIRE_FORMAT.md.
- Reuse Phase 2 encoders for ops/state vectors. Extend the Phase 2 fuzzer to whole frames.

### 3.2 Relay server (`net/relay_server.cpp`)
- Accept loop → per-connection session coroutine: handshake (Hello/Welcome), then message pump.
- Rooms: map docName → {headless Document + OpBuffer, member sessions, next agent id}. Created on first join.
- Sync handshake per y-protocols shape: client sends SyncStep1(clientSV); server replies SyncStep2(diffSince(clientSV)) **and its own SyncStep1**; client replies SyncStep2 with what the server is missing (this is how offline edits flow up). Then live: any Update received → apply to room doc (through OpBuffer) → broadcast to all other members.
- Server logs (stderr, simple): joins/leaves, ops relayed, room sizes. No auth (out of scope — note it).

### 3.3 Client transport (`net/client.{h,cpp}`)
- API for the editor: `connect(host, port, docName, clientName)`, callback/queue delivering remote ops + connection-state changes onto the UI thread; `send(Op)`, `sendAwareness(...)` (Phase 4 slot).
- Runs the io_context on a background thread; **hand-off queue** into FTXUI's main loop (use FTXUI's screen post/custom-event mechanism) — never touch the Document from the network thread.
- **Reconnect:** exponential backoff (e.g. 0.5 s → 30 s cap, jitter). On reconnect: full re-handshake + sync handshake — offline local edits flow via the client's SyncStep2, missed remote ops via the server's. Connection state shown in the editor status bar (`online/offline/syncing`).
- Out-of-order/causal buffering is already OpBuffer's job (Phase 2); the transport just feeds it.

### 3.4 Editor integration (`editor/`)
- `CrdtText` implements the Phase 1 `TextBuffer` interface over `Document`: local edits → `localInsert/localDelete` → `send(op)`; remote ops → applied → re-render.
- **Cursor stability under remote edits:** when remote ops apply, adjust the local cursor index (op position before cursor → shift by inserted/deleted length). Keep the adjustment in one function with unit tests — this is a classic off-by-one nest.
- Offline mode = editing continues against the local Document while disconnected (this is the local-first behavior — it should require no extra code beyond not crashing when send is unavailable; queue outgoing ops or rely on sync-on-reconnect via diffSince — **rely on diffSince**, simpler and already tested).

### 3.5 Tests
- **Loopback integration test:** in-process server + 2–3 clients over localhost, scripted concurrent edits, assert all Documents converge (reuses property-test assertions over the real transport).
- **Partition test:** disconnect a client (close socket), both sides keep editing, reconnect, assert convergence. Automate it — this is the flagship demo and it must be a regression test, not a manual ritual.
- Frame fuzzer extended; malformed-frame and truncated-stream tests.
- **TSan job now runs these integration tests** — green is mandatory.

## Acceptance criteria (Definition of Done)
- [ ] `docs/WIRE_FORMAT.md` complete: framing, varints, every message layout, version byte, agent-id assignment.
- [ ] Two terminals on two real machines (or two hosts/containers) editing one doc live, keystroke-latency imperceptible on LAN.
- [ ] Automated partition test: offline edits on both sides converge on reconnect — green in CI.
- [ ] Loopback multi-client convergence test green under ASan/UBSan **and TSan**.
- [ ] Editor runs standalone (no server reachable) and behaves as a normal offline editor.
- [ ] STATUS.md Phase 3 boxes checked.

## Pitfalls
- Never `co_await` while holding a reference into Document state that another coroutine can mutate — strand discipline, and let TSan prove it.
- Partial reads: TCP gives you a byte stream, not messages — the frame reader must loop on `async_read` exact counts, never assume one read = one frame.
- Don't forget the server's own SyncStep1 in the handshake — without it, offline client edits never reach the server (one-directional sync is the classic bug here).
- Backpressure: a slow client must not stall the room — per-session bounded outbound queue; drop the connection if it overflows (document the choice).
- Keep Phase 4's awareness type byte reserved but unimplemented — don't smuggle presence in early.

**Resume unlock:** "Designed a state-vector delta-sync protocol with offline reconnection and causal out-of-order buffering over standalone Asio C++20 coroutines, enabling conflict-free multi-machine editing across network partitions."
