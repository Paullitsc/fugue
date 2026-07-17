# Phase 2 — CRDT Core Library (3–4 weeks — THE HEART OF THE PROJECT)

**Goal:** a pure, standalone YATA-style list CRDT library with **zero dependency on TUI, network, or filesystem**, verified by N-replica randomized property tests, then optimized with block/run-length compression, with the automerge-perf benchmark harness attached.
**Depends on:** Phase 0. **Runs in parallel with:** Phase 1 (do not touch `editor/`).
**Modules:** `crdt/`, `tests/`, `bench/`.
**Read first:** `plans/OVERVIEW.md` — the Shared Contracts section is binding (Id, Item, Document API, OpBuffer).

This phase is the deliverable that must not be compromised. If the whole project stalled after this phase, N-replica randomized convergence testing alone clears the bar. Correctness first, blocks second, speed third.

## Stage A — Naive per-character YATA (correct before fast)

### A.1 Types (`crdt/types.h`)
Per Shared Contracts: `Id{agent, seq}`, `Item` (single char at this stage), `StateVector` (agent → highest **contiguous** seq), `Op` variants:
```cpp
struct InsertOp { Id id; std::optional<Id> originLeft, originRight; std::string content; };
struct DeleteOp { Id targetStart; uint64_t len; Id opId; };   // deleting replica's own id+clock
using Op = std::variant<InsertOp, DeleteOp>;
```
Note: deletes also carry an opId so the state vector covers them (a replica's clock advances on every op it authors, insert or delete).

### A.2 Document (`crdt/document.{h,cpp}`)
- Storage at this stage: `std::vector<Item>` in document order (simple, cache-friendly, fine for naive version).
- `localInsert(index, text)`: index (visible, tombstone-skipping) → position among items; capture originLeft = id of visible predecessor item, originRight = id of successor **at insertion time**; assign fresh `(agent, ++clock)`; integrate; return op. One char per op at this stage (one op per keystroke is also what the trace replays).
- `localDelete(index, len)`: mark tombstones; return DeleteOp.
- `applyRemote(op)`:
  - **Idempotence:** if op's id is already covered by the state vector → `Applied` (no-op).
  - **Causal readiness:** an InsertOp needs its origins present and its `(agent, seq)` to be exactly the next expected seq for that agent; DeleteOp needs its target present. If not ready → return `Deferred{missingDep}` — do NOT partially apply.
  - Otherwise integrate/mark and return `Applied`.
- `text()`: materialize skipping tombstones (`std::views::filter` — showcase ranges).
- `stateVector()`, `diffSince(sv)`: walk items + delete log, return ops the peer lacks. **Design note:** keep an append-only op log alongside the state (simplest correct `diffSince`; also feeds Phase 4 persistence and Phase 6 time-travel discussion).

### A.3 `integrate()` — the only hard function
**Port the logic faithfully from josephg/reference-crdts (`sequence.ts`, the `integrateYjsMod` variant) — do not improvise conflict resolution.** Shape:
1. Locate left origin item (or doc start) and right origin item (or doc end).
2. Scan candidates in `(left, right)`. These are concurrent inserts competing for the same spot.
3. Ordering rule (YATA): compare each candidate's originLeft position to ours — a candidate whose originLeft is further left sorts before us; further right sorts after; equal originLeft falls through to originRight comparison and finally **agent-id tiebreak** (deterministic total order).
4. Insert at the resolved position.

Also implement the **RGA variant** (`integrate()` swapped: single seq comparison + right-shift rule) behind a compile-time or ctor switch — reference-crdts proves they share nearly all code; this is a headline interview talking point. Property tests must pass for both.

Optional (recommended, small): **Fugue tie-break variant** for maximal non-interleaving — third switch value, cite arXiv:2305.00583.

### A.4 OpBuffer (`crdt/op_buffer.h`)
Per Shared Contracts: wraps a Document; `apply(op)` → applies if ready, else stashes keyed by missing dep; when an op lands, drains any stashed ops it unblocked (transitively). Unit-test with deliberately reordered streams. This is used by net/ (Phase 3) and by the property tests below — causality handling lives here, once.

### A.5 Serialization (`crdt/encode.{h,cpp}`)
Binary encode/decode for `Op`, `StateVector`, and full-document snapshot, per OVERVIEW wire conventions (LEB128 varints, length prefixes). Round-trip tests for every type; **libFuzzer target** for the decoder (malformed bytes must error via expected<>, never crash/UB) — this fuzzer is Phase 3's transport-safety cornerstone, build it now.

## Stage B — Property-based verification (the crown jewel)

RapidCheck + Catch2 (`tests/crdt_properties.cpp`). Model: spin up N in-memory `Document`s (each with an OpBuffer), generate random concurrent edit scripts, deliver with adversarial schedules, assert convergence.

Properties (each thousands of trials in CI, configurable up to millions locally):
1. **Convergence:** N ∈ {2..5} replicas, M random ops each (weighted insert/delete at random visible indexes, short random strings), all ops delivered to all replicas in **independently shuffled orders** → byte-identical `text()` on every replica.
2. **Order-independence:** same op set, two different global delivery orders → identical result.
3. **Idempotence:** re-deliver a random subset 2–3× → no change.
4. **Delta-sync correctness:** after divergence, exchange `diffSince(peer.stateVector())` both ways, apply → convergence. (This pre-verifies Phase 3's protocol logic without a network.)
5. **Naive-vs-block differential** (after Stage C): identical scripts into naive and block documents → identical `text()`.
- Shrinking matters: keep generators structured (script = list of {replica, op-kind, index, text}) so RapidCheck shrinks failures into minimal readable counterexamples.
- Also add **deterministic regression tests** for every property-test failure found during development (frozen seed → explicit test).

**Targeted interleaving test:** replicas A and B concurrently insert "Hello" / "World" at position 0 of an empty (or shared-prefix) doc, char-by-char as separate ops, deliver crosswise. Assert result keeps runs contiguous ("HelloWorld" or "WorldHello") under YATA/Fugue integrate; document (and demonstrate in a test) how a broken tiebreak yields interleaved garbage — standout portfolio moment, per PaPoC 2019.

## Stage C — Block/run-length compression (the production-grade leap)

Only start when Stage A+B are fully green.

- `Item.content` becomes a run; char k of a block starting at `(a, s)` has id `(a, s+k)`. Runs are created by consecutive typing: `localInsert` extends the current block when appending right after own last insert (same agent, seq contiguous, position adjacent, same deleted state).
- **Split:** inserting inside a block, deleting part of one, or an origin referencing mid-block → `split(block, offset)` producing two blocks with correct ids/origins (right half's originLeft = last char of left half; current-neighbor pointers rewired).
- Storage upgrade: doubly-linked list of blocks (Yjs model: `left/right` current neighbors + `originLeft/originRight` at insertion time), plus **id → block lookup**: `unordered_map<agent, sorted vector of (startSeq, block*)>`, binary search by seq. Index → block: linear walk with a cached last-(block,offset) hint (typing is local; hint hits dominate). Note in code: partial-sum tree is the scale-up path.
- Delete = split-to-boundaries + set `deleted` on whole blocks (tombstones remain, now cheap).
- The naive implementation **stays in-tree** as the differential-test oracle (property #5) and as the "before" benchmark configuration.

## Stage D — Benchmark harness (Phase 6 starts here)

- `bench/fetch_trace.sh`: download automerge-perf editing trace (automerge/automerge-perf repo), convert `editing-trace.js` → `trace.json` (python one-liner); **not committed** — fetched on demand, cached in CI. Verify counts on load: 259,778 ops = 182,315 ins + 77,463 del; final doc 104,852 chars.
- Google Benchmark runners: (1) trace replay ops/sec + wall-clock, naive vs. blocks; (2) memory — peak RSS and/or counting allocator → bytes per final char, naive vs. blocks; (3) `std::string::insert` replay as the speed-of-light baseline.
- Record first real numbers in STATUS.md. Expect the naive version to be painfully slow/heavy — that's the "before" story (automerge-perf README notes naive per-char Automerge.Text ground to a halt ~235k ops); blocks close the gap.

## Acceptance criteria (Definition of Done)
- [ ] All Stage-A unit tests + serialization round-trips green; decoder fuzzer runs clean (say, 10⁶ execs locally) — all under ASan/UBSan.
- [ ] All 5 property suites green: thousands of trials in CI, a documented larger local run (≥ 100k total trials), **zero divergence**.
- [ ] Interleaving-anomaly test passes; broken-tiebreak demonstration test exists.
- [ ] YATA and RGA variants both pass the full property suite.
- [ ] Block version passes everything incl. differential oracle; automerge-perf replay completes; before/after ops/sec and bytes/char recorded in STATUS.md.
- [ ] `crdt/` has zero includes from editor/net/OS APIs (pure library — enforce by building it standalone).
- [ ] STATUS.md Phase 2 boxes checked.

## Pitfalls
- **Do not invent integrate() logic.** Divergence bugs are subtle enough that published papers got proofs wrong. Port reference-crdts, then let property tests hunt.
- StateVector must track *contiguous* seqs; deletes consume clock too — forgetting either breaks idempotence/readiness checks.
- originLeft/originRight are neighbors **at insertion time**, never current neighbors — conflating these is the classic YATA implementation bug.
- Visible-index ↔ item-position conversion must skip tombstones consistently everywhere (insert vs. delete off-by-ones).
- Block splitting must preserve id arithmetic exactly; the differential oracle exists to catch this.
- Don't chase perf during Stage A — flat vector + linear scans are fine until Stage C.

**Resume unlocks:** "Implemented a sequence CRDT verified by property-based tests across N concurrent replicas with byte-identical convergence over massive randomized operation sets." · "Cut CRDT metadata to [Y] bytes/char via block/run-length compression — a [Z]× memory reduction."
