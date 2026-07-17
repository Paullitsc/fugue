# Phase 6 — Benchmarks, README & Demo Assets (harness in Phase 2; 1–2 weeks to finalize)

**Goal:** turn working software into portfolio evidence: complete benchmark results on the standard trace, a README written as a technical narrative, demo GIFs, and quantified resume bullets. The write-up is half the portfolio value.
**Depends on:** harness exists from Phase 2 Stage D; finalize after Phase 4 (ideally 5).
**Modules:** `bench/`, `README.md`, `docs/ARCHITECTURE.md`, demo scripts.

## Rules of evidence (from blueprint caveats — binding)
- Claim **"verified by extensive randomized property testing"** — never "provably correct."
- Report methodology honestly (hardware, compiler, flags, trace version); don't over-claim vs. hand-optimized Rust libraries; note that RGA-vs-YATA perf differences are dominated by implementation, not algorithm.
- Numbers must be reproducible by a script: `bench/run_all.sh` regenerates every number in the README.

## Tasks

### 6.1 Benchmark suite (complete what Phase 2 started)
Measure and tabulate:
1. **Trace replay (local):** automerge-perf 259,778 ops — ops/sec + total wall-clock: naive per-char, block-compressed, and `std::string` baseline (speed-of-light reference; JS baseline ~5–6 s per the automerge-perf README). Reference points to cite: Yjs/Automerge 2.0 ≈ 600 ms on this trace.
2. **Memory:** bytes of CRDT metadata per final char (104,852 chars): naive vs. blocks — peak RSS + counting-allocator numbers; this is the headline before/after win.
3. **Remote-apply path:** replay the trace as *remote* ops through OpBuffer (encode → decode → applyRemote) — the honest end-to-end number.
4. **Sync payloads:** SyncStep2 size for representative divergences (100 / 1k / 10k ops behind); average Update bytes per keystroke.
5. **Convergence scale:** largest property-test run (N replicas × M ops × K shuffles) with zero divergence — report the actual biggest numbers you ran locally.
6. **Flamegraph** of trace replay hot path (`integrate()` expected dominant). macOS: Instruments or `samply`; Linux: `perf` + FlameGraph/hotspot. Export SVG into `docs/`.

### 6.2 Demo assets (record with `vhs` scripts — reproducible — or asciinema→agg)
1. **Hero GIF:** split view, two clients, live typing with colored named cursors. Top of README.
2. **Partition GIF:** disconnect (kill server or network), both sides keep editing offline, reconnect, converge.
3. **AI GIF:** agent cursor appears, proposes suggestion, human accepts, text integrates (FakeBrain — reproducible).
Keep each < 30 s, readable fonts, script committed to `bench/demos/`.

### 6.3 README as technical narrative (order matters)
1. Hero GIF + one-paragraph pitch + benchmark headline table `(configuration | ops/sec | wall-clock | bytes/char | peak mem)`.
2. Why CRDT over OT (offline merge, commutativity, no transform correctness swamp).
3. Algorithm: YATA with swappable RGA integrate (+ Fugue tie-break if built); the interleaving anomaly with the actual test as the example; tombstones and the block-compression before/after chart.
4. Architecture diagram (from OVERVIEW; redraw clean) — pure crdt/ core, strand-based Asio coroutines, reactive server-as-replica, state-vector delta sync, awareness-not-CRDT, Id-anchored cursors/suggestions.
5. Verification section: property-test design, adversarial delivery, differential naive-vs-block oracle, fuzzing, sanitizer matrix — with trial counts.
6. Benchmarks in full + methodology + flamegraph.
7. Evaluated-and-rejected: QUIC, P2P/WebRTC, Protobuf/FlatBuffers/Cap'n Proto, notcurses/ncurses, modules — each with the one-line reasoning (judgment is the signal).
8. "What I'd do next": Eg-walker (order-of-magnitude memory + load-time win), piece table/rope for huge files, E2E encryption, time-travel via the op log, branching; undo as a "why it's hard" discussion (selective-undo literature).
9. Build/run/demo instructions (tested on a fresh clone).

### 6.4 Resume bullets + interview prep
- Fill the blueprint's four bullet templates with real measured numbers ([X] ops/sec, [Y] bytes/char, [Z]× reduction, largest N×M×K).
- `docs/INTERVIEW.md` crib sheet — answers you can defend for: CRDT vs OT; convergence intuition (commutativity/idempotence, unique IDs + total order); Lamport clocks vs state vectors and how delta sync uses them; the interleaving anomaly + why doubly non-interleaving is impossible with 3+ sites; tombstones/memory + Eg-walker as future work; coroutines vs event loops, strands, where TSan caught things (keep a list as they happen!); partition behavior walkthrough; why presence is deliberately not a CRDT.

## Acceptance criteria (Definition of Done)
- [ ] `bench/run_all.sh` regenerates every README number on this machine in one command.
- [ ] Benchmark table complete incl. naive-vs-block memory win and convergence-scale numbers.
- [ ] Flamegraph SVG in docs/, referenced in README.
- [ ] Three GIFs recorded from committed scripts, embedded in README.
- [ ] README reads as a narrative (someone technical who has never seen the repo gets the full story in 5 minutes); fresh-clone build instructions verified.
- [ ] Resume bullets with real numbers written down; INTERVIEW.md complete.
- [ ] STATUS.md Phase 6 boxes checked.

## Pitfalls
- Don't benchmark Debug builds (embarrassing and common); pin Release + flags in the script.
- Record hardware/compiler in the README table caption or the numbers are meaningless.
- GIFs age fast — regenerate from scripts after any UI change, don't hand-record.
- Resist adding features during this phase; polish evidence instead.

**Resume unlock:** the whole resume story — all four quantified bullets, backed by a repo that proves them.
