# Phase 4 — Presence, Persistence & Polish (1–2 weeks)

**Goal:** the collaboration *feels* real: remote colored cursors/selections via an ephemeral awareness protocol (deliberately NOT the CRDT), local-first persistence (snapshot + op log) on client and server, and UX polish.
**Depends on:** Phase 3.
**Modules:** `net/` (awareness messages), `editor/` (rendering, persistence), server persistence.
**Read first:** `plans/OVERVIEW.md` — awareness schema contract.

## Design (settled)
- **Presence is a per-client LWW register, not a CRDT** — a monotonic clock + schemaless state blob, full-entry broadcast, no delta sync (entries are tiny). This "know when NOT to use your fancy data structure" point is a deliberate interview asset; describe it precisely (not as "a CRDT" — Yjs docs are sloppy here).
- **Cursors anchor to CRDT char Ids, not indexes** (contract in OVERVIEW). Id → visible index resolved at render; tombstoned anchor falls back to nearest live successor (END if none).
- Timeout semantics per y-protocols: entry not refreshed for **30 s** → mark offline and drop; `state = null` = explicit leave; ~15 s re-broadcast heartbeat (a provider default, not spec — say so in docs).

## Tasks

### 4.1 Awareness protocol (`net/awareness.{h,cpp}`)
- Message (topType 1): list of entries `{clientId, clock, stateBlob}`; blob encodes `{name, colorIndex, cursor{anchor, head}}` in our binary format (no JSON dependency; it's 4 fields).
- Client: local state changes (cursor move, selection) bump clock + broadcast, **rate-limited** (e.g. coalesce to ≤ 20 msg/s — cursor moves are chatty); heartbeat timer re-broadcasts every 15 s; on receive, keep entry iff `clock` newer; sweep entries older than 30 s.
- Server: relays awareness frames to room members; also injects `state=null` for a session on disconnect (fast cursor removal, nicer than waiting out the timeout — note as our extension in WIRE_FORMAT.md).
- Tests: LWW ordering (stale clock ignored), timeout sweep, null = removal, fuzz the decoder.

### 4.2 Cursor rendering (`editor/`)
- Render each remote cursor as an inverted/colored cell (block cursor) + name tag in the status bar (or above the cursor if cheap); selections as background-colored ranges. Palette: 8 distinguishable colors, assigned by server (colorIndex in Welcome), reused round-robin.
- Local cursor → awareness update on every move (rate-limited); remote entries → resolve anchors → draw. Anchor resolution helper lives in `crdt/` (pure function: Id → visible index) with unit tests incl. tombstoned-anchor fallback.

### 4.3 Persistence (local-first) (`crdt/storage.{h,cpp}` for formats; `editor/` + server for wiring)
- Format (documented in WIRE_FORMAT.md): `<doc>.snapshot` = encoded full document (blocks incl. tombstones + state vector, Phase 2 snapshot encoder) and `<doc>.oplog` = append-only encoded ops since snapshot.
- Client: on open, load snapshot + replay oplog; each local/remote op appended (buffered writes, flush on save/quit and periodically); **compaction**: when oplog > ~4× snapshot size, write new snapshot atomically (temp + rename), truncate log. Corrupt/truncated tail: keep what parses, warn, continue (never refuse to open).
- Server: same mechanism per room (it's the same code — storage takes a Document&, no I/O in crdt core... put file I/O in a thin `storage` layer that *uses* crdt encoders, keeping `crdt/` pure — enforce this boundary).
- The flow "edit offline → close → reopen → reconnect → converge" now works end-to-end; add an automated test for it (persist, restart client object, resync).

### 4.4 Polish
- Status bar: connection state, peer list with colors, doc name, dirty/synced indicator.
- Join UX: `editor <file> --collab host:port/room --name Alice`; sensible defaults; `--offline` flag.
- Error surfaces: server unreachable → status message, keep editing locally (no modal, no crash).

## Acceptance criteria (Definition of Done)
- [ ] Two clients see each other's named, colored cursors move in real time; closing one removes its cursor promptly (null on disconnect) and the timeout path is test-covered.
- [ ] Awareness never touches Document state (code-review the boundary; it's the whole point).
- [ ] Kill a client mid-edit → reopen → doc restored from snapshot+oplog → reconnect → converges. Automated test green.
- [ ] Compaction works; corrupt-tail recovery test green; all under ASan/UBSan, awareness paths under TSan.
- [ ] 10-minute two-user dogfood session: no glitches, cursor positions always sane around concurrent edits at the same spot.
- [ ] STATUS.md Phase 4 boxes checked.

## Pitfalls
- Cursor jitter: resolving remote anchors against a document that just changed under you — resolve at render time from current state, never cache indexes.
- Rate-limit awareness or a fast typist floods the room; coalesce, don't queue.
- fsync policy: don't fsync per keystroke (kills latency); flush on interval + save + clean exit; state the durability trade-off in docs.
- Clock must be per-client monotonic across reconnects (persist it or derive as max(seen)+1) or LWW breaks after restart.

**Resume unlock:** "Added an ephemeral presence layer (LWW + heartbeat) decoupled from document state, plus local-first snapshot+oplog persistence with offline convergence."
