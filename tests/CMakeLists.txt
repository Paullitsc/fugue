find_package(Catch2 CONFIG REQUIRED)
find_package(rapidcheck CONFIG REQUIRED)
include(Catch)

add_executable(unit_tests
    document_test.cpp
    block_document_test.cpp
    op_buffer_test.cpp
    encode_test.cpp
    crdt_properties.cpp
    anchor_test.cpp
    storage_test.cpp
)
target_link_libraries(unit_tests PRIVATE Catch2::Catch2WithMain crdt rapidcheck rapidcheck_catch)
# rapidcheck's Maybe.h uses std::aligned_storage, deprecated (not removed) in
# C++23; our warnings-as-errors build otherwise fails on this third-party
# header. Our own code stays warning-clean -- this only relaxes the one
# vendored-header deprecation, scoped to this target.
target_compile_options(unit_tests PRIVATE -Wno-deprecated-declarations)
catch_discover_tests(unit_tests)

# Phase 0.3 smoke test: proves the Asio coroutine echo server/client round-trip.
add_test(NAME echo_smoke COMMAND echo_main --self-test)

# Phase 2, Stage A.5: libFuzzer target for crdt/encode.h's decoders. Off by
# default (needs clang + -fsanitize=fuzzer, and libFuzzer binaries run
# standalone rather than under CTest) -- see tests/fuzz_decode.cpp for how to
# build and run it.
option(CRDT_BUILD_FUZZERS "Build the libFuzzer decoder target (clang, -fsanitize=fuzzer,address)" OFF)
if(CRDT_BUILD_FUZZERS)
    add_executable(fuzz_decode fuzz_decode.cpp)
    target_link_libraries(fuzz_decode PRIVATE crdt)
    target_compile_options(fuzz_decode PRIVATE -fsanitize=fuzzer,address)
    target_link_options(fuzz_decode PRIVATE -fsanitize=fuzzer,address)
endif()
