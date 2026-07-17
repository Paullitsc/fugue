find_package(benchmark CONFIG REQUIRED)

add_executable(bench_stub bench_stub.cpp)
target_link_libraries(bench_stub PRIVATE benchmark::benchmark_main crdt)
