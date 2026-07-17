# Phase 0 — Foundation & CI (½–1 week)

**Goal:** a reproducible build + CI skeleton so every later phase lands on green infrastructure. No product code beyond two hello-worlds.
**Depends on:** nothing. **Blocks:** everything.
**Read first:** `plans/OVERVIEW.md` (conventions, stack decisions).

## Deliverables

1. Git repo initialized at project root; layout from OVERVIEW.md created (`crdt/ editor/ net/ agent/ tests/ bench/ docs/`); blueprint moved to `docs/research/blueprint.md`.
2. CMake ≥ 3.25 with `CMakePresets.json`; vcpkg manifest mode.
3. Dependencies resolving: `ftxui`, `asio`, `catch2`, `rapidcheck`, `benchmark` (+ `tl-expected` if needed).
4. Hello-world FTXUI window (`editor/`), hello-world Asio coroutine echo server/client (`net/`).
5. Sanitizer build types, format/tidy configs, GitHub Actions CI matrix, green on Linux + macOS.

## Tasks

### 0.1 Repo + layout
- `git init`, `.gitignore` (build dirs, vcpkg_installed, `.cache`), `LICENSE` (MIT), stub `README.md` (one paragraph + build instructions; real README is Phase 6).
- Top-level `CMakeLists.txt` adding subdirectories; each module is a CMake target: `crdt` (static lib), `editor` (exe), `net` (lib + `relay_server` exe), `agent` (exe, empty stub), `tests`, `bench`.

### 0.2 Toolchain + presets
- `vcpkg.json` manifest with a **pinned `builtin-baseline`**; add ports: `ftxui`, `asio`, `catch2`, `rapidcheck`, `benchmark`. (If any port fights back, FetchContent is the pre-approved fallback for that dep — note it in STATUS.md.)
- `CMakePresets.json` configure+build+test presets:
  - `debug` — `-g -O0`, warnings-as-errors (`-Wall -Wextra -Wpedantic -Werror`)
  - `release` — `-O2 -DNDEBUG`
  - `asan-ubsan` — debug + `-fsanitize=address,undefined -fno-omit-frame-pointer`
  - `tsan` — debug + `-fsanitize=thread` (used from Phase 3, wired now)
- Standard: set C++23; **feature-check `std::expected`** on all pinned compilers (GCC 13+, Clang 17+, AppleClang from current Xcode). If any pinned compiler lacks it, add `tl-expected` and a `docs/` note; decide once, record in STATUS.md.
- Asio is standalone: define `ASIO_STANDALONE`; check coroutine support (`asio::awaitable`, `co_spawn`, `use_awaitable`) compiles on all pinned toolchains.

### 0.3 Hello-worlds (prove the two risky integrations)
- `editor/main.cpp`: FTXUI screen with a bordered box saying the project name, quits on `q`. Proves FTXUI links and renders.
- `net/echo_main.cpp` + a client mode: coroutine echo server (`co_spawn` an accept loop, per-connection `awaitable<void>` echo) and a client that sends "ping", asserts "ping" back, exits 0. Proves Asio coroutines work end-to-end. Wire this round-trip into a smoke test.

### 0.4 Quality gates
- `.clang-format` (LLVM base, 100 cols, 4-space indent) and `.clang-tidy` (start: `bugprone-*, performance-*, modernize-*, readability-*` minus noisy checks; tune later, don't churn).
- One placeholder Catch2 test target running in CTest, so the test pipeline is proven before Phase 2 needs it.

### 0.5 CI (GitHub Actions)
Matrix:
- ubuntu-latest × {gcc, clang} × {asan-ubsan preset, release preset}
- macos-latest × AppleClang × {debug, release}
- Steps: checkout → vcpkg cache (`vcpkg_installed` keyed on `vcpkg.json` hash) → configure preset → build → ctest → clang-format check (`--dry-run --Werror` on changed files or all).
- TSan job (ubuntu clang) exists but may run an empty test set until Phase 3.

## Acceptance criteria (Definition of Done)
- [ ] Fresh clone + documented two-command build works on macOS (this machine) and in Linux CI.
- [ ] All presets configure and build; echo round-trip smoke test and placeholder unit test pass in CTest.
- [ ] CI matrix fully green; format check enforced.
- [ ] `std::expected` decision recorded in STATUS.md.
- [ ] STATUS.md Phase 0 boxes checked.

## Pitfalls
- Don't let clang-tidy block progress with pedantic checks — start narrow.
- vcpkg first-run compiles can be slow in CI; the cache step is not optional.
- AppleClang lags libc++ features; test the `std::expected` check there first, not last.
- Keep hello-worlds trivial. Resist starting the editor here.

**Resume unlock:** "Set up a reproducible CMake/vcpkg build with a multi-compiler CI matrix and ASan/UBSan/TSan."
