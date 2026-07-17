# crdt-edit

A collaborative terminal text editor in C++20, backed by a from-scratch YATA-style
sequence CRDT, synced over a standalone-Asio coroutine transport. Work in progress —
see `plans/OVERVIEW.md` for the full project plan and `plans/STATUS.md` for current
progress. The full technical README (benchmarks, architecture, demos) lands in Phase 6.

## Building

Requires: CMake ≥ 3.25, a C++20/23 compiler (GCC 13+, Clang 17+, or AppleClang from a
recent Xcode), and the bundled vcpkg submodule.

```sh
git submodule update --init --recursive
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Other presets: `release`, `asan-ubsan`, `tsan`.
# fugue
