#include "editor_component.h"
#include "editor_state.h"
#include "file_io.h"
#include "text_buffer.h"

#include <ftxui/component/screen_interactive.hpp>
#include <memory>
#include <string>

// Phase 1 editor entry point — see plans/phase-1-editor.md. Opens the file
// named on argv[1] (or starts an untitled empty buffer if none is given),
// runs the FTXUI event loop, and exits when the user quits (Ctrl-Q).
int main(int argc, char** argv) {
    const std::string filename = argc > 1 ? argv[1] : "untitled.txt";

    const editor::LoadResult loaded = editor::load_file(filename);

    auto text_buffer = loaded.refused_binary
                           ? std::make_unique<editor::GapBufferText>()
                           : std::make_unique<editor::GapBufferText>(loaded.content);

    editor::EditorState state(std::move(text_buffer), filename);
    if (loaded.refused_binary) {
        state.set_status_message("Refused to open binary file (contains NUL byte): " + filename);
    } else if (!loaded.existed) {
        state.set_status_message("New file: " + filename);
    }

    auto screen = ftxui::ScreenInteractive::Fullscreen();
    auto app = editor::make_editor_component(std::move(state), screen);
    screen.Loop(app);
    return 0;
}
