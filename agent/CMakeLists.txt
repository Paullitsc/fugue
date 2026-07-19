find_package(Catch2 CONFIG REQUIRED)
find_package(CURL REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
include(Catch)

# Everything except main.cpp: the brain interface, FakeBrain (deterministic,
# no I/O, what every automated test uses), LlmBrain (real Anthropic API
# calls via libcurl -- kept OUT of crdt/net/editor's own dependency graph,
# see plans/phase-5-ai-agent.md 5.5's "keep it out of core" instruction: only
# THIS target links CURL/nlohmann_json), and the headless AgentRunner. Kept
# as a library so agent_tests can link the same code the `agent` binary
# runs, same convention editor_core/net_proto already establish.
add_library(agent_core STATIC
    fake_brain.cpp
    llm_brain.cpp
    runner.cpp
)
target_include_directories(agent_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(agent_core PUBLIC crdt net_proto CURL::libcurl nlohmann_json::nlohmann_json)

add_executable(agent main.cpp)
target_link_libraries(agent PRIVATE agent_core)

# Phase 5 unit + loopback tests. net/test_support.h (TestServer/TestPeer) is
# reused for the loopback test the same way editor/'s own tests reuse
# net_proto's real sockets -- see net/CMakeLists.txt's own note on why
# networking-flavored tests don't need to live under tests/.
add_executable(agent_tests
    fake_brain_test.cpp
    llm_brain_test.cpp
    runner_loopback_test.cpp
)
target_link_libraries(agent_tests PRIVATE Catch2::Catch2WithMain agent_core)
# Loopback tests spin up a real TestServer + real sockets and poll with
# multi-second timeouts, same discipline as net_tests -- see that
# CMakeLists.txt's own comment on why CTest itself needs a generous ceiling.
catch_discover_tests(agent_tests PROPERTIES TIMEOUT 120)
