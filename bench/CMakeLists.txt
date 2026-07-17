find_package(benchmark CONFIG REQUIRED)

add_executable(bench_stub bench_stub.cpp)
target_link_libraries(bench_stub PRIVATE benchmark::benchmark_main crdt)

# Stage D (plans/phase-2-crdt.md): automerge-perf trace replay benchmarks.
# Links benchmark::benchmark (NOT benchmark_main) -- bench_replay.cpp
# provides its own main() so it can load+verify bench/data/trace.json (see
# bench/fetch_trace.sh) before registering benchmarks. counting_allocator.cpp
# overrides global operator new/delete for THIS EXECUTABLE ONLY to measure
# bytes-per-final-char; that override is intentionally scoped to this one
# binary, nowhere near crdt/ or bench_stub.
add_executable(bench_replay
    bench_replay.cpp
    trace.cpp
    counting_allocator.cpp
)
target_link_libraries(bench_replay PRIVATE benchmark::benchmark crdt)
target_compile_definitions(bench_replay PRIVATE
    BENCH_TRACE_JSON="${CMAKE_CURRENT_SOURCE_DIR}/data/trace.json")
