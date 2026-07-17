find_package(Catch2 CONFIG REQUIRED)
include(Catch)

add_executable(unit_tests
    placeholder_test.cpp
)
target_link_libraries(unit_tests PRIVATE Catch2::Catch2WithMain crdt)
catch_discover_tests(unit_tests)

# Phase 0.3 smoke test: proves the Asio coroutine echo server/client round-trip.
add_test(NAME echo_smoke COMMAND echo_main --self-test)
