find_package(asio CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(Catch2 CONFIG REQUIRED)
include(Catch)

add_library(net_proto STATIC
    echo.cpp
    protocol.cpp
    awareness.cpp
    suggestion.cpp
    framing.cpp
    relay_server.cpp
    client.cpp
)

target_include_directories(net_proto PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(net_proto PUBLIC asio::asio Threads::Threads crdt)
target_compile_definitions(net_proto PUBLIC ASIO_NO_DEPRECATED)

add_executable(echo_main echo_main.cpp)
target_link_libraries(echo_main PRIVATE net_proto)

add_executable(relay_server_main relay_server_main.cpp)
target_link_libraries(relay_server_main PRIVATE net_proto)

# net/'s own Catch2 test executable, alongside net_proto rather than under
# tests/ -- consistent with editor/'s convention (editor_tests) and, unlike
# Phase 1/2, there's no cross-worktree concurrency concern to avoid this
# phase, but colocating networking-flavored tests (real sockets, coroutines)
# with net/ keeps them next to the code they exercise.
add_executable(net_tests
    protocol_test.cpp
    awareness_test.cpp
    awareness_relay_test.cpp
    suggestion_test.cpp
    suggestion_relay_test.cpp
    framing_test.cpp
    loopback_test.cpp
    partition_test.cpp
    persistence_integration_test.cpp
)
target_link_libraries(net_tests PRIVATE Catch2::Catch2WithMain net_proto)
# Loopback/partition tests spin up real threads + real localhost sockets and
# poll with multi-second timeouts -- long enough that Catch2's default
# per-test-case timeout machinery isn't a concern, but give CTest itself a
# generous ceiling so a genuinely hung run fails instead of blocking CI
# forever.
catch_discover_tests(net_tests PROPERTIES TIMEOUT 120)

# Phase 3 extension of Phase 2's libFuzzer decoder target: whole-frame /
# message parsing in net/protocol.h. See net/fuzz_frame.cpp for build/run
# instructions; CRDT_BUILD_FUZZERS is declared once in the top-level
# CMakeLists.txt (shared with tests/fuzz_decode.cpp).
if(CRDT_BUILD_FUZZERS)
    add_executable(fuzz_frame fuzz_frame.cpp)
    target_link_libraries(fuzz_frame PRIVATE net_proto)
    target_compile_options(fuzz_frame PRIVATE -fsanitize=fuzzer,address)
    target_link_options(fuzz_frame PRIVATE -fsanitize=fuzzer,address)
endif()
