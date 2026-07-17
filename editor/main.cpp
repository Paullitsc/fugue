#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>

// Hello-world FTXUI window (Phase 0.3). The real editor (gap buffer, key
// handling, file I/O) is built out in Phase 1 — see plans/phase-1-editor.md.
int main() {
    using namespace ftxui;

    auto screen = ScreenInteractive::Fullscreen();

    auto renderer = Renderer([] {
        return vbox({
                   text("crdt-edit") | bold | center,
                   separator(),
                   text("Phase 0 hello-world — press 'q' to quit") | center,
               }) |
               border | center;
    });

    auto component = CatchEvent(renderer, [&](Event event) {
        if (event == Event::Character('q')) {
            screen.ExitLoopClosure()();
            return true;
        }
        return false;
    });

    screen.Loop(component);
    return 0;
}
