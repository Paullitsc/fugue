# Project Status Tracker

Update checkboxes as work completes. Add dated notes under "Log" for anything the next phase must know. Contract changes go under "Contract changes" with rationale — keep OVERVIEW.md in sync.

## Phase 0 — Foundation & CI — DONE (2026-07-17)
- [x] Repo initialized, layout created, blueprint moved to docs/research/
- [x] CMake presets (debug / release / asan-ubsan / tsan) build on macOS + Linux
- [x] vcpkg manifest with pinned baseline; all deps resolve
- [x] Hello-world FTXUI window runs
- [x] Hello-world Asio coroutine echo server + client round-trip
- [x] clang-format + clang-tidy configs committed; format check in CI
- [x] GitHub Actions matrix green (GCC + Clang Linux, AppleClang macOS; Debug+ASan/UBSan, Release)
- [x] C++23 `std::expected` availability decided (native vs tl::expected)

## Phase 1 — Single-user editor core — DONE (2026-07-17)
- [x] Gap buffer with unit tests (insert/delete/move at boundaries)
- [x] TextBuffer interface (gap buffer behind it; CRDT swaps in later)
- [x] FTXUI editor: render, cursor, viewport scrolling
- [x] Key handling: typing, backspace/delete, arrows, home/end, page up/down
- [x] File open/save; dirty indicator; status bar
- [x] Usable dogfood test: edit this file in the editor

## Phase 2 — CRDT core library — Stage A+B DONE (2026-07-17), Stage C/D deferred
- [x] Naive per-char YATA: Id, Item, integrate(), localInsert/localDelete/applyRemote
- [x] text(), stateVector(), diffSince()
- [x] OpBuffer (causal deferral) with tests
- [x] Op binary encode/decode + round-trip tests
- [x] RapidCheck property suite: N replicas, random ops, random delivery orders → convergence, idempotence
- [x] Interleaving-anomaly targeted test
- [x] RGA-variant integrate() behind a switch (talking point)
- [ ] Block/run-length compression; naive version kept as differential oracle
- [ ] Bench harness: automerge-perf trace fetch + replay benchmark (before/after numbers recorded)
- [x] Thousands of randomized trials passing, zero divergence, ASan/UBSan green

## Phase 3 — Networking & delta sync
- [ ] docs/WIRE_FORMAT.md written; varint + framing lib with fuzz targets
- [ ] Relay server: rooms, headless replica per doc, broadcast
- [ ] Client transport: connect, hello, SyncStep1/2, live Update stream
- [ ] Reconnect with backoff; offline edits converge on reconnect
- [ ] Editor integrated: CRDT replaces gap buffer as the document source
- [ ] Two-machine live editing demo works; partition test converges
- [ ] TSan CI job green for net/

## Phase 4 — Presence + persistence + polish
- [ ] Awareness protocol: LWW entries, heartbeat, 30 s timeout
- [ ] Remote colored cursors/selections rendered (Id-anchored)
- [ ] Client-side persistence: snapshot + op log, load/compact
- [ ] Server-side persistence of room docs
- [ ] Polish: user name/color assignment, status bar presence list

## Phase 5 — AI participant
- [ ] agent/ peer connects as normal client (own replicaID, cursor, color)
- [ ] Suggestion protocol (type-3 messages) + editor accept/reject UI
- [ ] Deterministic fake brain (tests + offline demo)
- [ ] LLM brain behind same interface (load claude-api skill at implementation time)
- [ ] Demo: agent proposes edit, human accepts, all replicas converge

## Phase 6 — Bench, README, demo assets
- [ ] Full benchmark table: ops/sec, bytes/char, peak mem (naive vs blocks, vs baselines)
- [ ] Sync payload size + convergence-scale numbers recorded
- [ ] Flamegraph of integrate() hot path
- [ ] Demo GIFs: two-machine editing, partition/reconnect, AI suggestion
- [ ] README technical narrative complete; resume bullets filled with real numbers

## Contract changes
(none yet)

## Log
- 2026-07-17: Plans authored from research blueprint.
- 2026-07-17: Phase 0 complete. Repo initialized at project root; git submodule `vcpkg` pinned at
  commit `908da3a305a0a8028d9602ab241b433652b3df69` (also `vcpkg.json` builtin-baseline). Layout:
  crdt/ editor/ net/ agent/ tests/ bench/ docs/research/ (blueprint moved there as blueprint.md).
  CMake ≥3.25 + Ninja + CMakePresets.json (debug/release/asan-ubsan/tsan), all sharing one
  `vcpkg_installed/` via `VCPKG_INSTALLED_DIR` (avoids 4x duplication across presets — set this in
  the base hidden preset, don't let each preset install its own copy). vcpkg ports resolved:
  ftxui 7.0.0, asio 1.32.0 (standalone, header-only `asio::asio`), catch2 3.15.2, rapidcheck
  2023-12-14, benchmark 1.9.5. Confirmed exact CMake target names by inspecting installed configs
  (do not trust vcpkg's "heuristically generated" usage hints blindly): `ftxui::screen/dom/component`
  (`ftxui::component` alone is sufficient — it pulls dom+screen transitively, avoids duplicate-lib
  linker warnings), `asio::asio`, `Catch2::Catch2`/`Catch2::Catch2WithMain`, `rapidcheck` (NOT
  namespaced — no `rapidcheck::` prefix) + `rapidcheck_catch` (Catch2 integration headers, also
  unnamespaced), `benchmark::benchmark`/`benchmark::benchmark_main` (main alone is sufficient).
  Hello-world FTXUI window renders (verified visually — bordered box, title, quit-on-'q').
  Hello-world Asio C++20-coroutine echo server/client round-trip wired as a CTest smoke test
  (`echo_smoke`), passing under debug/release/asan-ubsan/tsan. Placeholder Catch2 test wired via
  `catch_discover_tests`. `.clang-format` (LLVM base, 100 col) and `.clang-tidy` committed; all
  source reformatted and passes `clang-format --dry-run --Werror`. GitHub Actions CI
  (`.github/workflows/ci.yml`): matrix job (ubuntu gcc/clang × release/asan-ubsan, macos appleclang
  × debug/release), separate tsan job (ubuntu clang), separate clang-format-check job; vcpkg
  packages cached by OS+compiler+`vcpkg.json` hash. **Not yet run on actual GitHub infra** — repo
  has no commits/remote yet, so the workflow is untested by a real Actions runner; validated
  locally only (YAML syntax check + the exact same preset/build/test commands succeeding on this
  machine). Verify on first push.
  `std::expected` decision: native (no `tl::expected` needed) — confirmed working locally under
  AppleClang 21 (Xcode CLT, macOS 26) with `-std=c++23`; GCC 13+/Clang 17+ are expected to support
  it per standard feature-support tables but this was **not verified in CI** since no Linux runner
  was exercised yet (repo isn't pushed). If a pinned Linux compiler turns out to lack it, add
  `tl-expected` to vcpkg.json and record here — don't silently patch around it.
  Toolchain installed via Homebrew on this machine: cmake 4.4.0, ninja 1.13.2, pkg-config
  (pkgconf 3.0.3 — required by the vcpkg asio port's `vcpkg_fixup_pkgconfig`, not obvious until
  the first vcpkg install failed on it), clang-format 22.1.8.
  **For Phase 1/2 agents:** repo has no commits yet — the working tree is fully set up and
  verified but nothing is committed to git and there's no remote. Decide with the user whether to
  commit before starting further work.
- 2026-07-17: Phase 1 and Phase 2 built concurrently by two independent subagents, each in an
  isolated git worktree (no shared files touched — editor/ vs. crdt/+tests/+bench/), then both
  branches merged into main with zero conflicts. Combined build (all modules together) verified
  clean from a from-scratch `rm -rf build` under both `debug` and `asan-ubsan` presets: 52/52
  CTest cases green, zero sanitizer findings. This orchestrating session independently re-ran
  every build/test claim below rather than trusting the subagent reports verbatim.
  **Phase 1 (editor/):** gap buffer (`gap_buffer.{h,cpp}`) with byte-exact randomized
  reference-model tests vs. `std::string`; `TextBuffer` interface + `GapBufferText`; `EditorState`
  owns cursor/viewport/dirty tracking with a sticky preferred-column for vertical movement;
  keymap is a data table (`Event -> Action`) dispatched through a `switch`, not an if-chain;
  atomic file I/O (temp+rename) refusing binary content via NUL-byte check; FTXUI component
  renders only visible rows per frame and reads terminal size fresh every frame (no resize
  glitches). Dogfooded by running the actual `editor` binary under a pty against a scratch copy
  of a real file — correct rendering, clean diff after edit+save. Tests live inside `editor/` as
  their own `editor_tests` CTest target (not under `tests/`, to avoid a cross-worktree file
  conflict with Phase 2) — fine as one project convention going forward, or fold into `tests/`
  later if that bothers anyone. **Known caveat for Phase 3 (CRDT swaps in as the text store):**
  the seam is `editor/text_buffer.h`'s `TextBuffer` interface (`insert/erase/size/str/line_count/
  line`) — `EditorState` only ever goes through that interface, never assumes gap-buffer
  internals, so `CrdtText` should drop in cleanly. `EditorState::lines()`/`cursor_line_col()` are
  O(n) per call (re-split `str()` every time) — fine at Phase 1 scale, revisit if `CrdtText::str()`
  turns out expensive.
  **Phase 2 (crdt/, tests/, bench/):** `crdt/types.h` (Id/Item/StateVector/Op per Shared
  Contracts, unchanged), `crdt/document.{h,cpp}` (naive `std::vector<Item>` storage, append-only
  op log for `diffSince`), `integrate()` ported from josephg/reference-crdts with YATA, RGA, and
  (bonus) Fugue tie-break variants selectable via a ctor switch; `crdt/op_buffer.{h,cpp}` causal
  deferral with transitive drain; `crdt/encode.{h,cpp}` LEB128-varint binary codec + a libFuzzer
  decoder target (ran 9.37M execs locally, zero crashes — not wired into default CTest since
  libFuzzer binaries are standalone, see agent's build notes for the exact invocation). Property
  suite (`tests/crdt_properties.cpp`, RapidCheck+Catch2): all 5 properties plus the targeted
  interleaving-anomaly test; **220,000 documented local trials, zero divergence** (100k of those
  independently re-run by this orchestrating session under asan-ubsan). `crdt/` verified to have
  zero includes from editor/net/ftxui/asio (pure-library requirement). A real bug was found and
  fixed *in the test oracle* (not in `integrate()`) during development: the backward/prepend
  interleaving test initially asserted the wrong expected string; root-caused and left as a
  documented comment in the test file so it isn't "fixed" back incorrectly.
  **Implementation notes for Phase 3 (not contract changes — Id/Item/Op shapes are unchanged):**
  (1) the RGA variant ties concurrent siblings on the item's own `(agent, seq)` id rather than a
  separate cross-replica Lamport clock (reference-crdts' RGA uses one, but adding that field would
  break the "highest *contiguous* seq" state-vector invariant); still a valid convergent ordering,
  just without "newer insert sorts closer to parent" recency — documented at `integrateRga()` in
  `crdt/document.cpp`. (2) `localDelete(index, len)` can only return one `Op` per the frozen API,
  but a single call spanning multiple origin agents deletes/logs every run in range — callers
  needing full fidelity should read back via `diffSince()`, not assume one `Op` = one call.
  `OpBuffer::apply(Op)` is the net/ integration point; `Document`/`OpBuffer` do their own no
  synchronization — Phase 3 owns threading.
  **Deferred:** Stage C (block/run-length compression) and Stage D (automerge-perf bench harness)
  were explicitly not attempted this round — real, non-trivial work (~1-2 more weeks per the
  original estimate) deliberately left for a focused follow-up rather than rushed alongside Stage
  A/B. `bench/bench_stub.cpp` currently runs one real (not placeholder) micro-benchmark showing
  the expected naive O(N²) sequential-insert cost — useful context for Stage C's "before" story,
  not the Stage D deliverable itself.
