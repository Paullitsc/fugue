# Master Plan — CRDT-Powered Collaborative Terminal Text Editor (C++20)

Working name: **crdt-edit** (rename freely). Source blueprint: `compass_artifact_wf-dec3391d-*.md` at repo root (move to `docs/research/blueprint.md` in Phase 0).

## What we are building

A terminal text editor (FTXUI) where multiple users on different machines edit one document simultaneously, backed by a from-scratch **YATA-style block-compressed sequence CRDT** in C++20, synced over a **standalone-Asio coroutine TCP transport** with **state-vector delta sync**, offline editing with convergence on reconnect, an **ephemeral presence layer** (remote colored cursors), and an **AI participant** that joins as just another CRDT replica. Benchmarked against the standard 259,778-op **automerge-perf** editing trace.

The portfolio story is **"distributed systems + systems C++"**, not "another editor." The non-negotiable core deliverable is the pure CRDT library verified by N-replica randomized property tests.

## Success criteria (project-level Definition of Done)

1. **Convergence:** thousands of randomized N-replica property-test trials with zero divergence (byte-identical `text()` across replicas under random concurrent ops and adversarial delivery orders).
2. **Performance:** full automerge-perf trace replay with reported ops/sec and bytes/char, before and after block compression. Target: within ~5–10× of Yjs/Automerge's ~600 ms on the same trace.
3. **Live demo:** two terminals on two machines editing live with colored remote cursors; kill the network, edit offline on both sides, reconnect, converge.
4. **AI participant:** an agent peer with its own replica ID proposing tracked-edit suggestions a human can accept/reject (deterministic fake agent for tests/demo; LLM behind an interface).
5. **Write-up:** README as a technical narrative — algorithm choice + why, architecture diagram, benchmark table, demo GIF, "what I'd do next: Eg-walker."

## Architecture

```
┌─────────────────────────── client process ───────────────────────────┐
│  editor/ (FTXUI TUI, gap buffer for pre-CRDT phase, key handling)    │
│     │ render text + remote cursors        ▲ local ops                │
│     ▼                                     │                          │
│  crdt/  Document (YATA, blocks, tombstones, state vector, diff)      │
│     │ Op broadcast                        ▲ applyRemote              │
│     ▼                                     │                          │
│  net/   Asio coroutine client: framing, SyncStep1/2/Update,          │
│         awareness, reconnect + backoff, out-of-order op buffer       │
└──────────────────────────────┬───────────────────────────────────────┘
                               │ TCP, hand-rolled binary frames
                    ┌──────────▼──────────┐        ┌──────────────────┐
                    │  relay server        │◄──────►│  agent/ peer     │
                    │  (headless replica   │        │  (AI participant,│
                    │   per doc, rooms,    │        │   own replicaID) │
                    │   broadcast, sync)   │        └──────────────────┘
                    └─────────────────────┘
```

Key architectural rules:
- `crdt/` is a **pure library**: zero dependency on TUI, network, or filesystem. This separation is itself an interview talking point.
- The server is not a dumb pipe: it hosts a **headless replica** per document (reusing `crdt/`), performs the sync handshake with each client, and rebroadcasts updates. Client initiates sync; server only replies (y-protocols model). This makes late-join and server-side persistence natural.
- Presence/awareness is **deliberately not CRDT state**: per-client last-write-wins register with a monotonic clock and a 30 s timeout.
- The AI agent is **just another client** of `net/` + `crdt/` — convergence guarantees apply for free.

## Repository layout

```
/crdt        # pure library: Id, Item/Block, Document, StateVector, Op, encode/decode  (no I/O)
/editor      # TUI, gap buffer (Phase 1 only), key handling, rendering (FTXUI)
/net         # Asio coroutines, framing, sync + awareness protocols, relay server + client lib
/agent       # AI participant peer (fake brain + LLM brain behind one interface)
/tests       # Catch2 unit + RapidCheck property + fuzz targets
/bench       # Google Benchmark; automerge-perf trace runner + fetch script
/docs        # WIRE_FORMAT.md, ARCHITECTURE.md, research/blueprint.md
/plans       # these files
```

## Tech stack (decided — do not relitigate in phase work)

| Concern | Choice | Rejected alternatives (mention in README) |
|---|---|---|
| CRDT algorithm | YATA-style list CRDT, block/run-length compressed; `integrate()` swappable to RGA; optional Fugue tie-break | Eg-walker (too complex for v1), Logoot/LSEQ (ID growth), WOOT (slow) |
| TUI | FTXUI | notcurses (C API, overkill), ncurses (ancient API) |
| Transport | standalone Asio, C++20 coroutines (`co_spawn`/`awaitable`), TCP, star-topology relay | QUIC/MsQuic (complexity ≫ benefit at typing speed), P2P/WebRTC (NAT traversal) |
| Serialization | hand-rolled binary: varints, length-prefixed frames, message-type bytes | Protobuf / FlatBuffers / Cap'n Proto (benchmark against FlatBuffers optional) |
| Tests | Catch2 + RapidCheck (property) + libFuzzer (deserializer) | GoogleTest/FuzzTest (fine, but pick one stack) |
| Bench | Google Benchmark + automerge-perf trace | — |
| Build | CMake presets + vcpkg manifest; clang-format/clang-tidy; ASan/UBSan/TSan build types; GitHub Actions matrix | — |
| Language | C++20 baseline; C++23 features (`std::expected`) only if pinned compilers support them, else `tl::expected` | C++20 modules (toolchain churn — mention only) |

## Phases, dependencies, and subagent parallelization

| Phase | File | Est. | Depends on |
|---|---|---|---|
| 0 — Foundation & CI | `phase-0-foundation.md` | ½–1 wk | — |
| 1 — Single-user editor core | `phase-1-editor.md` | 1–2 wk | 0 |
| 2 — CRDT core library (**the heart**) | `phase-2-crdt.md` | 3–4 wk | 0 |
| 3 — Networking & delta sync | `phase-3-network.md` | 2–3 wk | 2 (integrates 1) |
| 4 — Presence + persistence + polish | `phase-4-presence-persistence.md` | 1–2 wk | 3 |
| 5 — AI participant | `phase-5-ai-agent.md` | 2–3 wk | 3 (nicer after 4) |
| 6 — Benchmarks, README, demo assets | `phase-6-bench-portfolio.md` | ongoing + 1–2 wk finalize | harness in 2; finalize after 4/5 |

```
P0 ──┬──> P1 (editor) ────────┐
     └──> P2 (CRDT) ──────────┴──> P3 (net+sync) ──> P4 (presence) ──> P5 (AI agent)
              │                                                          │
              └── P6 bench harness starts inside P2 ── ... ── P6 finalize┘
```

**Parallel tracks:** after Phase 0, **Phase 1 and Phase 2 can run concurrently as two subagents** — they share no code (editor uses its gap buffer; CRDT is pure). Phase 6's bench harness is built inside Phase 2. Everything else is sequential. One agent per phase; never two agents in the same module concurrently.

**Calendar sketch** (part-time, starting 2026-07-20): P0 → Jul 26 · P1 ∥ P2 from Jul 27 · P2 done ~Aug 30 · P3 → ~Sep 20 · P4 → ~Oct 4 · P5 → ~Oct 25 · P6 finalize → early Nov. Note: **CRDT library + property tests done by end of August = resume-ready line items in time for fall internship recruiting.** If behind schedule, cut from the back (P5 → fake agent only), never from P2 testing.

## Shared contracts (source of truth — changes require a CONTRACT CHANGE note in STATUS.md)

### Core CRDT types

```cpp
struct Id { uint64_t agent; uint64_t seq; };   // (replicaID, per-replica Lamport clock)
// In the block-compressed form, an Id addresses a single character:
// char k of a block with first id (a, s) has id (a, s + k).

// Naive phase: one Item per char. Optimized phase: Item = run of chars (a "block").
struct Item {
    std::string content;              // 1 char naive; a run after block compression
    Id          id;                   // id of first char
    std::optional<Id> originLeft;     // left neighbor AT INSERTION TIME (nullopt = doc start)
    std::optional<Id> originRight;    // right neighbor AT INSERTION TIME (nullopt = doc end)
    bool        deleted = false;      // tombstone
};

using StateVector = /* map agent -> highest contiguous seq seen */;
```

### Document public API (crdt/, frozen shape)

```cpp
class Document {
public:
    explicit Document(AgentId agent);
    Op   localInsert(size_t index, std::string_view text);   // returns op to broadcast
    Op   localDelete(size_t index, size_t len);
    ApplyResult applyRemote(const Op& op);   // idempotent + commutative; Deferred if causal deps missing
    std::string text() const;                // materialize, skipping tombstones
    StateVector stateVector() const;
    std::vector<Op> diffSince(const StateVector& sv) const;  // delta for sync
};
// crdt/ also ships OpBuffer: stashes Deferred ops keyed by missing dep, re-applies when deps land.
// Used by net/ and by property tests. Causality/buffering lives here, not in the transport.
```

### Wire protocol (details in `docs/WIRE_FORMAT.md`, authored in Phase 3)

- Frame: `[u32 LE payload length][payload]`. Payload starts with a top-level type byte:
  `0 = Sync`, `1 = Awareness`, `2 = Control` (hello/join/room), `3 = Suggestion` (Phase 5).
- Sync sub-types (y-protocols numbering): `0 = SyncStep1` (my state vector), `1 = SyncStep2` (ops you're missing), `2 = Update` (live op). Client initiates Step1; server replies Step2 then sends its own Step1.
- Integers: unsigned LEB128 varints. Strings/blobs: varint length prefix. Every message type has a fuzz target.

### Awareness state schema (Phase 4)

Per-client entry: `{ clientId, clock (monotonic, incremented on every local change), state }` where `state = { name, colorIndex, cursor: { anchor: Id|END, head: Id|END } }`. Cursors are **anchored to CRDT char Ids, not indexes** (indexes shift under remote edits); resolve Id → index at render time; if the anchor char is tombstoned, fall back to nearest live successor. LWW by clock; drop entries not refreshed for 30 s; `state = null` means offline. Full-entry broadcast (no delta sync — entries are tiny).

## Cross-cutting conventions

- **Style:** clang-format (LLVM base, 100 cols, 4-space indent), `snake_case` files/functions, `PascalCase` types, `camelCase` members. clang-tidy clean on touched files.
- **Errors:** `std::expected`-style returns for parse/apply paths (pinned-compiler check in Phase 0; `tl::expected` fallback). Exceptions only at process boundaries. No raw `new`/`delete`.
- **Showcase deliberately:** coroutines (net), concepts (constrain `Serializable`), ranges (`views::filter` tombstone skipping), `std::span` (buffers), `std::format`.
- **Tests are not optional:** every phase's Definition of Done includes its tests green under ASan/UBSan (and TSan for net/). A phase is not done with red or skipped CI.
- **Honest claims only:** "verified by extensive randomized property testing," never "provably correct."
- **Commits:** small, imperative mood, per logical change. CI must be green on `main`.

## Instructions for subagents executing a phase

1. Read this file **fully**, then your phase file. The blueprint (`docs/research/blueprint.md`) is background; the plan files win on conflicts.
2. Do not modify Shared Contracts above. If a contract proves wrong in practice, stop, record a **CONTRACT CHANGE** entry in `plans/STATUS.md` with rationale, and update both documents together.
3. Update your phase's checkboxes in `plans/STATUS.md` as you complete tasks; add a dated note for anything the next phase must know.
4. Stay in your phase's modules. Never edit another phase's module in parallel with another agent.
5. Definition of Done is the acceptance list at the bottom of your phase file — all boxes, tests green in CI, no sanitizer findings.

## Non-goals (rejected with reasoning — do not build)

QUIC transport; P2P/WebRTC NAT traversal; global CRDT undo (research-grade — discussion section only); C++20 modules; tmux-style PTY session sharing; hosting/production hardening. Stretch tier (only after Phase 5, in order): libsodium E2E encryption, time-travel scrubbing, git-like branching.

## Risk register

| Risk | Mitigation |
|---|---|
| `integrate()` conflict-resolution subtly wrong → rare divergence | Port logic faithfully from josephg/reference-crdts; property tests with adversarial delivery orders from day one; targeted interleaving-anomaly test |
| Block compression introduces split/origin bugs | Land naive per-char version first, keep it behind a flag as differential-test oracle vs. the block version |
| Async transport data races | Single io_context strand per connection; TSan CI job is mandatory for net/ |
| automerge-perf replay too slow / memory blowup | Expected for naive version (document it as the "before" number); block compression is the fix; bench early (inside Phase 2) |
| AI agent feels bad (known-hard: LLM → clean CRDT ops) | Suggestion model with human accept/reject, deterministic fake agent first; LLM is a swappable brain |
| C++23 lib features missing on a pinned toolchain | Phase 0 feature check; `tl::expected` fallback pre-approved |
| Scope creep before core is solid | Recommendation #1 of the blueprint: CRDT library + property tests must never be compromised; cut from the back |

## Primary references

josephg/reference-crdts (the teaching model — port `integrate` from here) · Yjs INTERNALS + y-protocols PROTOCOL.md (verify wire formats against current source before finalizing ours) · Sypytkowski's Yrs deep-dives · Kleppmann et al., "Interleaving anomalies" (PaPoC 2019) · Weidner/Gentle/Kleppmann, Fugue (arXiv:2305.00583) · Gentle & Kleppmann, Eg-walker (EuroSys 2025) — "what I'd do next" · automerge/automerge-perf (trace + README numbers) · Ink & Switch, "Local-first software" (2019).
