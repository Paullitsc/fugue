#include "editor_component.h"

#include "file_io.h"
#include "keymap.h"

#include <algorithm>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>
#include <optional>
#include <string>

namespace editor {
namespace {

// Renders one display line, truncated to `width` columns (byte-based
// truncation — the phase's ASCII/UTF-8-bytes-first stance), with the
// cursor drawn as an inverted cell at `cursor_col` when present.
ftxui::Element render_line(const std::string& line, std::optional<size_t> cursor_col, int width) {
    std::string display = line;
    if (width > 0 && display.size() > static_cast<size_t>(width)) {
        display = display.substr(0, static_cast<size_t>(width));
    }

    if (!cursor_col.has_value()) {
        return ftxui::text(display);
    }

    const size_t col = *cursor_col;
    if (col > display.size()) {
        // Cursor sits past the truncated portion of a very long line —
        // render the line without a visible cursor mark rather than fail.
        return ftxui::text(display);
    }

    ftxui::Elements parts;
    if (col > 0) {
        parts.push_back(ftxui::text(display.substr(0, col)));
    }
    if (col < display.size()) {
        parts.push_back(ftxui::text(std::string(1, display[col])) | ftxui::inverted);
        if (col + 1 < display.size()) {
            parts.push_back(ftxui::text(display.substr(col + 1)));
        }
    } else {
        // Cursor at end of line: an inverted blank cell marks it.
        parts.push_back(ftxui::text(" ") | ftxui::inverted);
    }
    return ftxui::hbox(std::move(parts));
}

ftxui::Element
render_status_bar(const EditorState& state, size_t cursor_line, size_t cursor_col, int width) {
    std::string left = state.filename();
    if (state.dirty()) {
        left += " [+]";
    }
    // Phase 3: connection state (online/offline/syncing/...), or nothing
    // at all in standalone mode -- connection_status() is only ever set
    // by a NetworkBridge, so this is a complete no-op visually unless
    // networked mode is actually in use.
    if (!state.connection_status().empty()) {
        left += " [" + state.connection_status() + "]";
    }
    std::string right =
        "Ln " + std::to_string(cursor_line + 1) + ", Col " + std::to_string(cursor_col + 1);

    ftxui::Elements row;
    row.push_back(ftxui::text(left));
    row.push_back(ftxui::filler());
    if (!state.status_message().empty()) {
        row.push_back(ftxui::text(state.status_message()));
        row.push_back(ftxui::text("  "));
    }
    row.push_back(ftxui::text(right));

    auto bar = ftxui::hbox(std::move(row)) | ftxui::inverted;
    if (width > 0) {
        bar = bar | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, width);
    }
    return bar;
}

class EditorComponentBase : public ftxui::ComponentBase {
public:
    EditorComponentBase(EditorState& state,
                        ftxui::ScreenInteractive& screen,
                        std::function<void()> on_local_edit)
        : state_(state), screen_(screen), keymap_(default_keymap()),
          on_local_edit_(std::move(on_local_edit)) {}

    ftxui::Element OnRender() override {
        // Read terminal dimensions fresh every frame rather than caching a
        // stale value, so resizes never leave stale layout math behind.
        const ftxui::Dimensions term_size = ftxui::Terminal::Size();

        constexpr int kStatusRows = 1;
        constexpr int kSeparatorRows = 1;
        int visible_rows_signed = term_size.dimy - kStatusRows - kSeparatorRows;
        if (visible_rows_signed < 1) {
            visible_rows_signed = 1;
        }
        const size_t visible_rows = static_cast<size_t>(visible_rows_signed);

        state_.scroll_into_view(visible_rows);

        const std::vector<std::string> ls = state_.lines();
        const auto [cursor_line, cursor_col] = state_.cursor_line_col(ls);

        ftxui::Elements text_lines;
        const size_t top = state_.viewport_top();
        const size_t bottom = std::min(ls.size(), top + visible_rows);
        for (size_t i = top; i < bottom; ++i) {
            const std::optional<size_t> col =
                (i == cursor_line) ? std::optional<size_t>(cursor_col) : std::nullopt;
            text_lines.push_back(render_line(ls[i], col, term_size.dimx));
        }
        while (text_lines.size() < visible_rows) {
            text_lines.push_back(ftxui::text(""));
        }

        return ftxui::vbox({
            ftxui::vbox(std::move(text_lines)) | ftxui::flex,
            ftxui::separator(),
            render_status_bar(state_, cursor_line, cursor_col, term_size.dimx),
        });
    }

    bool OnEvent(ftxui::Event event) override {
        if (const auto action = lookup_action(keymap_, event)) {
            dispatch(*action);
            return true;
        }
        if (event.is_character() && !event.character().empty()) {
            state_.insert_text(event.character());
            pending_quit_confirm_ = false;
            state_.clear_status_message();
            notify_local_edit();
            return true;
        }
        return false;
    }

private:
    // Phase 3: called right after every state-mutating action caused by a
    // LOCAL keystroke (typed characters, Enter, Backspace, Delete -- never
    // cursor moves, save, or quit, which don't touch buffer content). A
    // complete no-op in standalone mode (on_local_edit_ is unset).
    void notify_local_edit() {
        if (on_local_edit_) {
            on_local_edit_();
        }
    }

    void dispatch(Action action) {
        // Any action other than a repeated Ctrl-Q cancels a pending quit
        // confirmation.
        if (action != Action::kQuit && pending_quit_confirm_) {
            pending_quit_confirm_ = false;
        }

        switch (action) {
        case Action::kBackspace:
            state_.backspace();
            state_.clear_status_message();
            notify_local_edit();
            break;
        case Action::kDelete:
            state_.delete_forward();
            state_.clear_status_message();
            notify_local_edit();
            break;
        case Action::kMoveLeft:
            state_.move_left();
            break;
        case Action::kMoveRight:
            state_.move_right();
            break;
        case Action::kMoveUp:
            state_.move_up();
            break;
        case Action::kMoveDown:
            state_.move_down();
            break;
        case Action::kHome:
            state_.move_home();
            break;
        case Action::kEnd:
            state_.move_end();
            break;
        case Action::kPageUp:
            state_.page_up(page_size());
            break;
        case Action::kPageDown:
            state_.page_down(page_size());
            break;
        case Action::kNewline:
            state_.insert_text("\n");
            state_.clear_status_message();
            notify_local_edit();
            break;
        case Action::kSave:
            save();
            break;
        case Action::kQuit:
            request_quit();
            break;
        }
    }

    size_t page_size() const {
        const ftxui::Dimensions term_size = ftxui::Terminal::Size();
        constexpr int kStatusRows = 1;
        constexpr int kSeparatorRows = 1;
        const int rows = term_size.dimy - kStatusRows - kSeparatorRows;
        return rows > 1 ? static_cast<size_t>(rows) : 1;
    }

    void save() {
        const SaveResult result = save_file(state_.filename(), state_.buffer().str());
        if (result.ok) {
            state_.mark_saved();
            state_.set_status_message("Saved " + state_.filename());
        } else {
            state_.set_status_message("Save failed: " + result.error);
        }
    }

    void request_quit() {
        if (!state_.dirty() || pending_quit_confirm_) {
            screen_.ExitLoopClosure()();
            return;
        }
        pending_quit_confirm_ = true;
        state_.set_status_message("Unsaved changes — press Ctrl-Q again to quit without saving "
                                  "(Ctrl-S to save first)");
    }

    EditorState& state_;
    ftxui::ScreenInteractive& screen_;
    std::vector<KeyBinding> keymap_;
    bool pending_quit_confirm_ = false;
    std::function<void()> on_local_edit_;
};

} // namespace

ftxui::Component make_editor_component(EditorState& state,
                                       ftxui::ScreenInteractive& screen,
                                       std::function<void()> on_local_edit) {
    return ftxui::Make<EditorComponentBase>(state, screen, std::move(on_local_edit));
}

} // namespace editor
