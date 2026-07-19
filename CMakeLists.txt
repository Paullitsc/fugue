cmake_minimum_required(VERSION 3.25)
project(crdt_edit CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "" FORCE)
endif()

enable_testing()

# Declared here (rather than only in tests/CMakeLists.txt) so it's visible
# to net/CMakeLists.txt regardless of add_subdirectory() processing order --
# both tests/fuzz_decode.cpp (Phase 2, crdt/encode.h) and
# net/fuzz_frame.cpp (Phase 3, net/protocol.h) build behind this same flag.
option(CRDT_BUILD_FUZZERS "Build libFuzzer targets (clang, -fsanitize=fuzzer,address)" OFF)

add_subdirectory(crdt)
# net/ before editor/: editor_core (Phase 3) links net_proto for CrdtText's
# net::Client integration (network_bridge.cpp), so the net_proto target
# must already exist by the time editor/CMakeLists.txt's
# target_link_libraries(editor_core ... net_proto) runs.
add_subdirectory(net)
add_subdirectory(editor)
add_subdirectory(agent)
add_subdirectory(tests)
add_subdirectory(bench)
