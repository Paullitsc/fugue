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

# Phase 6, task 6.1 #3: the honest end-to-end remote-apply path (encode ->
# decode -> applyRemote via a causal-deferral buffer), as opposed to
# bench_replay's local-edit-only numbers. See bench_remote_apply.cpp's file
# header for why this needs its own binary rather than folding into
# bench_replay.cpp (different question: "how fast can a peer catch up",
# not "how fast can I type").
add_executable(bench_remote_apply
    bench_remote_apply.cpp
    trace.cpp
    counting_allocator.cpp
)
target_link_libraries(bench_remote_apply PRIVATE benchmark::benchmark crdt)
target_compile_definitions(bench_remote_apply PRIVATE
    BENCH_TRACE_JSON="${CMAKE_CURRENT_SOURCE_DIR}/data/trace.json")

# Phase 6, task 6.1 #4: real wire-protocol payload sizes (SyncStep2 at
# representative divergences, average Update bytes/keystroke), using the
# real net:: encoders -- the only bench/ target that links net_proto rather
# than crdt alone. Not a Google Benchmark target (see bench_sync_payload.cpp's
# file header): a small standalone reporter, run directly, not via ctest.
add_executable(bench_sync_payload
    bench_sync_payload.cpp
    trace.cpp
)
target_link_libraries(bench_sync_payload PRIVATE net_proto)
