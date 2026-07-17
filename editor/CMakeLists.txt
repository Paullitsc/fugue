find_package(ftxui CONFIG REQUIRED)
find_package(Catch2 CONFIG REQUIRED)
include(Catch)

add_executable(editor main.cpp)
target_link_libraries(editor PRIVATE ftxui::component)

# Phase 1 gap-buffer / editor unit tests. tests/ is owned by another
# in-flight agent (Phase 2's CRDT tests), so this lives as its own CTest
# executable inside editor/ rather than adding a target under tests/.
add_executable(editor_tests
    gap_buffer.cpp
    text_buffer.cpp
    editor_state.cpp
    file_io.cpp
    gap_buffer_test.cpp
    integration_test.cpp
)
target_link_libraries(editor_tests PRIVATE Catch2::Catch2WithMain)
target_include_directories(editor_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
catch_discover_tests(editor_tests)
