#include "editor_component.h"

#include "anchor.h"
#include "file_io.h"
#include "keymap.h"
#include "palette.h"

#include <algorithm>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace editor {
namespace {

// A remote peer's caret (from == to) or selection range [from, to) within
// ONE display line's bytes, plus the color to render it in. Never cached
// across frames -- rebuilt from scratch in every OnRender() call from the
// live crdt::Document + AwarenessTable state (see the "resolve at render
// time" discipline crdt/anchor.h's own doc comment establishes).
struct RemoteMark {
    std::size_t from = 0;
    std::size_t to = 0;
    ftxui::Color color;
};

// Renders one display line, truncated to `width` columns (byte-based
// truncation — the phase's ASCII/UTF-8-bytes-first stance), with the local
// cursor drawn as a plain inverted cell at `cursor_col` when present, and
// each remote mark drawn as either a colored inverted cell (a caret,
// from == to) or a colored background span (a selection, from < to) --
// see PresenceSource's doc comment: this editor's own UI has no local
// text-selection feature, so in practice every remote mark reaching here
// is a caret; the range-rendering path exists for schema completeness
// (OVERVIEW.md's awareness schema always carries anchor+head) and is
// exercised by tests, just not by this editor's own input handling today.
ftxui::Element render_line(const std::string& line,
                           std::optional<size_t> cursor_col,
                           const std::vector<RemoteMark>& remote_marks,
                           int width) {
    std::string display = line;
    if (width > 0 && display.size() > static_cast<size_t>(width)) {
        display = display.substr(0, static_cast<size_t>(width));
    }
    const size_t n = display.size();

    // Boundary offsets (within [0, n]) where styling might change: the
    // start/end of the line, the local cursor (plus cursor+1, so it isolates
    // exactly one character rather than swallowing whatever chunk it landed
    // in), and every remote mark's from/to (plus from+1 for a caret, same
    // reasoning). A position past `n` (e.g. a remote cursor on a line
    // that's been truncated to fit the terminal width) is simply dropped --
    // "no visible mark rather than fail," matching the pre-existing local-
    // cursor policy.
    std::vector<size_t> boundaries = {0, n};
    const auto addBoundary = [&](size_t pos) {
        if (pos <= n)
            boundaries.push_back(pos);
    };
    if (cursor_col) {
        addBoundary(*cursor_col);
        addBoundary(std::min(*cursor_col + 1, n));
    }
    for (const RemoteMark& m : remote_marks) {
        addBoundary(m.from);
        addBoundary(m.to);
        if (m.from == m.to)
            addBoundary(std::min(m.from + 1, n));
    }
    std::sort(boundaries.begin(), boundaries.end());
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());

    ftxui::Elements parts;
    for (size_t i = 0; i + 1 < boundaries.size(); ++i) {
        const size_t start = boundaries[i];
        const size_t end = boundaries[i + 1];
        ftxui::Element chunk = ftxui::text(display.substr(start, end - start));

        // Remote selection background -- a chunk lies fully inside
        // [m.from, m.to) by construction of `boundaries` above (a real
        // range never gets split mid-way), so this is an exact match, not
        // an overlap test.
        for (const RemoteMark& m : remote_marks) {
            if (m.from < m.to && m.from <= start && end <= m.to) {
                chunk = chunk | ftxui::bgcolor(m.color);
                break;
            }
        }
        // Remote caret -- single-character chunk exactly at `start`
        // (guaranteed by the from/from+1 boundary pair above).
        for (const RemoteMark& m : remote_marks) {
            if (m.from == m.to && m.from == start && start < end) {
                chunk =
                    ftxui::text(display.substr(start, 1)) | ftxui::color(m.color) | ftxui::inverted;
                break;
            }
        }
        // Local cursor takes final precedence if it coincides with a
        // remote mark at the exact same position.
        if (cursor_col && *cursor_col == start && start < end) {
            chunk = ftxui::text(display.substr(start, 1)) | ftxui::inverted;
        }
        parts.push_back(chunk);
    }

    // End-of-line carets (position n, past the last real character) --
    // local and/or remote, each its own synthetic blank cell.
    if (cursor_col && *cursor_col == n) {
        parts.push_back(ftxui::text(" ") | ftxui::inverted);
    }
    for (const RemoteMark& m : remote_marks) {
        if (m.from == m.to && m.from == n) {
            parts.push_back(ftxui::text(" ") | ftxui::color(m.color) | ftxui::inverted);
        }
    }

    if (parts.empty()) {
        return ftxui::text(display);
    }
    return ftxui::hbox(std::move(parts));
}

// Splits a [fromIdx, toIdx) visible-character-index range (whole-document
// indices, the same convention crdt::resolveAnchorToVisibleIndex returns)
// into per-display-line RemoteMark entries, handling a range that spans
// multiple lines by clipping to each line's own [0, length] bounds. A
// caret (fromIdx == toIdx) always produces exactly one zero-width mark on
// one line.
void add_remote_marks(std::unordered_map<size_t, std::vector<RemoteMark>>& by_line,
                      const std::vector<std::string>& ls,
                      std::size_t fromIdx,
                      std::size_t toIdx,
                      ftxui::Color color) {
    if (fromIdx > toIdx) {
        std::swap(fromIdx, toIdx);
    }
    const auto [lineA, colA] = line_col_of(fromIdx, ls);
    const auto [lineB, colB] = line_col_of(toIdx, ls);

    if (lineA == lineB) {
        by_line[lineA].push_back({colA, colB, color});
        return;
    }
    by_line[lineA].push_back({colA, ls[lineA].size(), color});
    for (size_t l = lineA + 1; l < lineB; ++l) {
        by_line[l].push_back({0, ls[l].size(), color});
    }
    by_line[lineB].push_back({0, colB, color});
}

// Builds a peer -> RemoteMark-per-line map from every live awareness entry
// except `selfClientId`. Empty (a no-op) when `presence.document`/
// `presence.awareness` are null -- PresenceSource's default-constructed,
// standalone-mode state.
std::unordered_map<size_t, std::vector<RemoteMark>>
build_remote_marks(const PresenceSource& presence, const std::vector<std::string>& ls) {
    std::unordered_map<size_t, std::vector<RemoteMark>> by_line;
    if (!presence.document || !presence.awareness) {
        return by_line;
    }
    for (const auto& [clientId, entry] : presence.awareness->liveEntries()) {
        if (clientId == presence.selfClientId || !entry.state) {
            continue;
        }
        const std::size_t anchorIdx = crdt::resolveAnchorToVisibleIndex(presence.document->items(),
                                                                        entry.state->cursor.anchor);
        const std::size_t headIdx =
            crdt::resolveAnchorToVisibleIndex(presence.document->items(), entry.state->cursor.head);
        add_remote_marks(by_line, ls, anchorIdx, headIdx, palette_color(entry.state->colorIndex));
    }
    return by_line;
}

ftxui::Element render_status_bar(const EditorState& state,
                                 size_t cursor_line,
                                 size_t cursor_col,
                                 const PresenceSource& presence,
                                 int width) {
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

    // Phase 4: colored peer list, e.g. "· alice · bob" -- only ever
    // non-empty in networked mode with live remote presence.
    if (presence.awareness) {
        for (const auto& [clientId, entry] : presence.awareness->liveEntries()) {
            if (clientId == presence.selfClientId || !entry.state) {
                continue;
            }
            row.push_back(ftxui::text("  · "));
            row.push_back(ftxui::text(entry.state->name) |
                          ftxui::color(palette_color(entry.state->colorIndex)));
        }
    }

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
                        EditorHooks hooks,
                        PresenceSource presence)
        : state_(state), screen_(screen), keymap_(default_keymap()), hooks_(std::move(hooks)),
          presence_(presence) {}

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

        // Phase 4: remote cursors/selections, resolved fresh from current
        // Document/AwarenessTable state every frame -- never cached (see
        // crdt/anchor.h's own "resolve at render time" note on exactly
        // this point: a remote edit landing between two renders can move
        // where any given anchor resolves to).
        const std::unordered_map<size_t, std::vector<RemoteMark>> remote_marks_by_line =
            build_remote_marks(presence_, ls);
        static const std::vector<RemoteMark> kNoMarks;

        ftxui::Elements text_lines;
        const size_t top = state_.viewport_top();
        const size_t bottom = std::min(ls.size(), top + visible_rows);
        for (size_t i = top; i < bottom; ++i) {
            const std::optional<size_t> col =
                (i == cursor_line) ? std::optional<size_t>(cursor_col) : std::nullopt;
            const auto it = remote_marks_by_line.find(i);
            const std::vector<RemoteMark>& marks =
                (it != remote_marks_by_line.end()) ? it->second : kNoMarks;
            text_lines.push_back(render_line(ls[i], col, marks, term_size.dimx));
        }
        while (text_lines.size() < visible_rows) {
            text_lines.push_back(ftxui::text(""));
        }

        return ftxui::vbox({
            ftxui::vbox(std::move(text_lines)) | ftxui::flex,
            ftxui::separator(),
            render_status_bar(state_, cursor_line, cursor_col, presence_, term_size.dimx),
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
            notify_cursor_move();
            return true;
        }
        return false;
    }

private:
    // Phase 3: called right after every state-mutating action caused by a
    // LOCAL keystroke (typed characters, Enter, Backspace, Delete -- never
    // cursor moves, save, or quit, which don't touch buffer content). A
    // complete no-op in standalone mode (hooks_.on_local_edit is unset).
    void notify_local_edit() {
        if (hooks_.on_local_edit) {
            hooks_.on_local_edit();
        }
    }

    // Phase 4: called after ANY action that moves the cursor (a superset
    // of notify_local_edit's trigger set -- every edit moves the cursor,
    // but plain navigation does too). A complete no-op in standalone mode.
    void notify_cursor_move() {
        if (hooks_.on_cursor_move) {
            hooks_.on_cursor_move();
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
            notify_cursor_move();
            break;
        case Action::kDelete:
            state_.delete_forward();
            state_.clear_status_message();
            notify_local_edit();
            notify_cursor_move();
            break;
        case Action::kMoveLeft:
            state_.move_left();
            notify_cursor_move();
            break;
        case Action::kMoveRight:
            state_.move_right();
            notify_cursor_move();
            break;
        case Action::kMoveUp:
            state_.move_up();
            notify_cursor_move();
            break;
        case Action::kMoveDown:
            state_.move_down();
            notify_cursor_move();
            break;
        case Action::kHome:
            state_.move_home();
            notify_cursor_move();
            break;
        case Action::kEnd:
            state_.move_end();
            notify_cursor_move();
            break;
        case Action::kPageUp:
            state_.page_up(page_size());
            notify_cursor_move();
            break;
        case Action::kPageDown:
            state_.page_down(page_size());
            notify_cursor_move();
            break;
        case Action::kNewline:
            state_.insert_text("\n");
            state_.clear_status_message();
            notify_local_edit();
            notify_cursor_move();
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
            // Phase 4: "save" also means "persist the CRDT snapshot+oplog
            // now" in networked/offline mode -- a complete no-op (unset)
            // in standalone mode, same principle as the other hooks.
            if (hooks_.on_save) {
                hooks_.on_save();
            }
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
    EditorHooks hooks_;
    PresenceSource presence_;
};

} // namespace

ftxui::Component make_editor_component(EditorState& state,
                                       ftxui::ScreenInteractive& screen,
                                       EditorHooks hooks,
                                       PresenceSource presence) {
    return ftxui::Make<EditorComponentBase>(state, screen, std::move(hooks), presence);
}

} // namespace editor
