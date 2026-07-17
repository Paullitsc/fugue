find_package(ftxui CONFIG REQUIRED)
find_package(Catch2 CONFIG REQUIRED)
include(Catch)

# Everything except main.cpp: gap buffer, TextBuffer/GapBufferText, editor
# state (cursor/viewport/dirty), keymap table, file I/O, and the FTXUI
# component. Kept as a library so the test executable below can link the
# same code the editor binary runs, without a second copy of main().
add_library(editor_core STATIC
    gap_buffer.cpp
    text_buffer.cpp
    editor_state.cpp
    file_io.cpp
    keymap.cpp
    editor_component.cpp
)
target_include_directories(editor_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(editor_core PUBLIC ftxui::component)

add_executable(editor main.cpp)
target_link_libraries(editor PRIVATE editor_core)

# Phase 1 gap-buffer / editor unit tests. tests/ is owned by another
# in-flight agent (Phase 2's CRDT tests), so this lives as its own CTest
# executable inside editor/ rather than adding a target under tests/.
add_executable(editor_tests
    gap_buffer_test.cpp
    integration_test.cpp
)
target_link_libraries(editor_tests PRIVATE Catch2::Catch2WithMain editor_core)
catch_discover_tests(editor_tests)
