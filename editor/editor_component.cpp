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

// Phase 5: suggestion highlight colors. Deliberately NOT namespace-scope
// `const` globals (unlike editor/palette.cpp's kPalette array) -- that
// pattern constructs the ftxui::Color as part of static/global
// initialization, which runs before main() in an UNSPECIFIED order relative
// to other translation units' own static initializers. ftxui::Color's
// constructor transitively calls ftxui::Terminal::ColorSupport() (see
// <ftxui/screen/color.cpp>), which touches ftxui::Terminal's own internal
// state -- constructing a Color this early crashed with a real, reproducible
// EXC_BAD_ACCESS null-pointer dereference inside
// ftxui::Terminal::Quirks::SetColorSupport (observed via lldb when actually
// running the built editor binary, not caught by any unit test since none
// of them exercise a real process's static-init sequence or OnRender()) the
// moment a second such global was added to this translation unit and
// apparently shifted cross-TU init order. Function-local statics (below)
// are initialized lazily on FIRST CALL instead -- guaranteed to happen well
// after main() starts (by which point FTXUI's own terminal setup has
// already run), sidestepping the static-initialization-order fiasco
// entirely. Deliberately distinct from the presence palette's own Yellow
// entry in intent even though the base color value happens to coincide
// (palette.cpp's 8-color presence palette and this 2-color suggestion
// palette serve different, non-overlapping visual roles -- a bgcolor span
// for a suggestion range vs. an inverted single-cell caret for a remote
// cursor -- so a value coincidence isn't a real ambiguity).
ftxui::Color suggestion_color() {
    static const ftxui::Color color = ftxui::Color::Yellow;
    return color;
}
ftxui::Color focused_suggestion_color() {
    static const ftxui::Color color = ftxui::Color::Orange1;
    return color;
}

// Builds suggestion-range RemoteMark entries (reusing the exact same
// per-line highlight machinery remote cursors use -- see RemoteMark/
// render_line above) for every ACTIVE suggestion in `suggestions`, colored
// focused_suggestion_color() for `focusedId` and suggestion_color() for
// every other one. A no-op (nothing added) when `suggestions.document`/
// `suggestions.suggestions` are null -- SuggestionSource's default-
// constructed, standalone-mode state, same principle as
// build_remote_marks/PresenceSource.
void add_suggestion_marks(std::unordered_map<size_t, std::vector<RemoteMark>>& by_line,
                          const SuggestionSource& suggestions,
                          const std::vector<std::string>& ls,
                          const std::optional<net::SuggestionId>& focusedId) {
    if (!suggestions.document || !suggestions.suggestions) {
        return;
    }
    for (const auto& [id, propose] : suggestions.suggestions->active()) {
        const std::size_t fromIdx =
            crdt::resolveAnchorToVisibleIndex(suggestions.document->items(), propose.anchorStart);
        const std::size_t toIdx =
            crdt::resolveAnchorToVisibleIndex(suggestions.document->items(), propose.anchorEnd);
        const ftxui::Color color =
            (focusedId && *focusedId == id) ? focused_suggestion_color() : suggestion_color();
        add_remote_marks(by_line, ls, fromIdx, toIdx, color);
    }
}

// One status-line row summarizing the FOCUSED suggestion (replacement text
// + rationale) plus a cycle position ("2/3") and key hints, or a quiet
// "no active suggestions" placeholder when there's a SuggestionSource but
// nothing currently active. Returns nullopt (no row at all, not even a
// blank one) only when there's no SuggestionSource -- standalone mode's
// default-constructed SuggestionSource -- so the row's presence itself
// tells you "this is collab mode," independent of whether anything is
// active right now (keeps the text viewport's height stable across a
// session rather than jumping every time a suggestion appears/disappears).
std::optional<ftxui::Element>
render_suggestion_panel(const SuggestionSource& suggestions,
                        const std::optional<net::SuggestionId>& focusedId,
                        int width) {
    if (!suggestions.suggestions) {
        return std::nullopt;
    }

    ftxui::Elements row;
    const bool haveFocused = focusedId && suggestions.suggestions->active().contains(*focusedId);
    if (!haveFocused) {
        row.push_back(ftxui::text("[AI] no active suggestions") | ftxui::dim);
    } else {
        const net::Propose& p = suggestions.suggestions->active().at(*focusedId);
        const std::vector<net::SuggestionId>& order = suggestions.suggestions->order();
        const auto it = std::find(order.begin(), order.end(), *focusedId);
        const std::size_t position = static_cast<std::size_t>(std::distance(order.begin(), it)) + 1;

        std::string body = p.originalText.empty()
                               ? ("insert \"" + p.replacement + "\"")
                               : ("\"" + p.originalText + "\" -> \"" + p.replacement + "\"");

        row.push_back(ftxui::text("[AI " + std::to_string(position) + "/" +
                                  std::to_string(order.size()) + "] ") |
                      ftxui::color(focused_suggestion_color()) | ftxui::bold);
        row.push_back(ftxui::text(body + "  "));
        row.push_back(ftxui::text(p.rationale) | ftxui::dim);
        row.push_back(ftxui::filler());
        row.push_back(ftxui::text("Ctrl-A accept · Ctrl-R reject · Ctrl-N/P cycle") | ftxui::dim);
    }

    auto bar = ftxui::hbox(std::move(row));
    if (width > 0) {
        bar = bar | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, width);
    }
    return bar;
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
                        PresenceSource presence,
                        SuggestionSource suggestions)
        : state_(state), screen_(screen), keymap_(default_keymap()), hooks_(std::move(hooks)),
          presence_(presence), suggestions_(suggestions) {}

    ftxui::Element OnRender() override {
        ensure_focused_suggestion();

        // Read terminal dimensions fresh every frame rather than caching a
        // stale value, so resizes never leave stale layout math behind.
        const ftxui::Dimensions term_size = ftxui::Terminal::Size();

        constexpr int kStatusRows = 1;
        constexpr int kSeparatorRows = 1;
        const int kPanelRows = suggestions_.suggestions ? 1 : 0;
        int visible_rows_signed = term_size.dimy - kStatusRows - kSeparatorRows - kPanelRows;
        if (visible_rows_signed < 1) {
            visible_rows_signed = 1;
        }
        const size_t visible_rows = static_cast<size_t>(visible_rows_signed);

        state_.scroll_into_view(visible_rows);

        const std::vector<std::string> ls = state_.lines();
        const auto [cursor_line, cursor_col] = state_.cursor_line_col(ls);

        // Phase 4/5: remote cursors/selections and active AI suggestions,
        // both resolved fresh from current Document/AwarenessTable/
        // SuggestionTable state every frame -- never cached (see
        // crdt/anchor.h's own "resolve at render time" note on exactly
        // this point: an edit landing between two renders can move where
        // any given anchor resolves to).
        std::unordered_map<size_t, std::vector<RemoteMark>> remote_marks_by_line =
            build_remote_marks(presence_, ls);
        add_suggestion_marks(remote_marks_by_line, suggestions_, ls, focused_suggestion_);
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

        ftxui::Elements rows;
        rows.push_back(ftxui::vbox(std::move(text_lines)) | ftxui::flex);
        rows.push_back(ftxui::separator());
        if (auto panel =
                render_suggestion_panel(suggestions_, focused_suggestion_, term_size.dimx)) {
            rows.push_back(std::move(*panel));
        }
        rows.push_back(
            render_status_bar(state_, cursor_line, cursor_col, presence_, term_size.dimx));
        return ftxui::vbox(std::move(rows));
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

    // Phase 5: keeps focused_suggestion_ pointing at a currently-active
    // suggestion whenever at least one exists -- auto-selects the first
    // one (insertion order, net::SuggestionTable::order()) the moment
    // nothing is focused or the previously-focused one is gone (resolved/
    // withdrawn elsewhere), so a freshly-arrived suggestion is immediately
    // visible and actionable without requiring a Ctrl-N first. A no-op in
    // standalone mode (suggestions_.suggestions unset) or when nothing is
    // active at all.
    void ensure_focused_suggestion() {
        if (!suggestions_.suggestions) {
            focused_suggestion_.reset();
            return;
        }
        const std::vector<net::SuggestionId>& order = suggestions_.suggestions->order();
        if (order.empty()) {
            focused_suggestion_.reset();
            return;
        }
        if (focused_suggestion_ &&
            std::find(order.begin(), order.end(), *focused_suggestion_) != order.end()) {
            return; // still valid -- leave the user's current focus alone.
        }
        focused_suggestion_ = order.front();
    }

    // Moves focus by +1 (next) or -1 (prev), wrapping around
    // net::SuggestionTable::order() -- insertion order, the same stable
    // cycling order the phase's "next/prev suggestion" keys imply. A no-op
    // if there's nothing active at all.
    void cycle_suggestion(int direction) {
        ensure_focused_suggestion();
        if (!focused_suggestion_) {
            return; // nothing active -- ensure_focused_suggestion() already reset it.
        }
        const std::vector<net::SuggestionId>& order = suggestions_.suggestions->order();
        const auto it = std::find(order.begin(), order.end(), *focused_suggestion_);
        const std::size_t current = static_cast<std::size_t>(std::distance(order.begin(), it));
        const std::size_t next = direction > 0 ? (current + 1) % order.size()
                                               : (current + order.size() - 1) % order.size();
        focused_suggestion_ = order[next];
    }

    // Accepts the currently-focused suggestion via SuggestionSource::onAccept
    // (see NetworkBridge::accept_suggestion for what actually happens: the
    // agent's own process never applies the edit -- THIS client's Document
    // is mutated locally, or the suggestion is rejected-as-stale if the
    // range drifted since it was proposed). Either way the suggestion is
    // gone afterward, so focus always clears -- ensure_focused_suggestion()
    // picks a fresh one (if any remain) on the next render.
    void accept_focused_suggestion() {
        ensure_focused_suggestion();
        if (!focused_suggestion_ || !suggestions_.onAccept) {
            return;
        }
        const net::SuggestionId id = *focused_suggestion_;
        const bool applied = suggestions_.onAccept(id);
        focused_suggestion_.reset();
        if (applied) {
            state_.clear_status_message();
            // Treated exactly like any other local edit: the Document was
            // just mutated (localDelete+localInsert inside
            // NetworkBridge::accept_suggestion), so it needs the same
            // flush-and-persist treatment a keystroke gets.
            notify_local_edit();
        } else {
            state_.set_status_message(
                "Suggestion no longer matches the live text -- discarded, not applied");
        }
    }

    // Rejects the currently-focused suggestion via SuggestionSource::onReject
    // (see NetworkBridge::reject_suggestion) -- never touches the Document,
    // so unlike accept there's no notify_local_edit() to call.
    void reject_focused_suggestion() {
        ensure_focused_suggestion();
        if (!focused_suggestion_ || !suggestions_.onReject) {
            return;
        }
        suggestions_.onReject(*focused_suggestion_);
        focused_suggestion_.reset();
        state_.set_status_message("Suggestion rejected");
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
        case Action::kSuggestionNext:
            cycle_suggestion(+1);
            break;
        case Action::kSuggestionPrev:
            cycle_suggestion(-1);
            break;
        case Action::kSuggestionAccept:
            accept_focused_suggestion();
            break;
        case Action::kSuggestionReject:
            reject_focused_suggestion();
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
    SuggestionSource suggestions_;
    // Which suggestion Ctrl-A/Ctrl-R currently act on -- see
    // ensure_focused_suggestion()/cycle_suggestion() for how this is kept
    // valid across renders as suggestions come and go.
    std::optional<net::SuggestionId> focused_suggestion_;
};

} // namespace

ftxui::Component make_editor_component(EditorState& state,
                                       ftxui::ScreenInteractive& screen,
                                       EditorHooks hooks,
                                       PresenceSource presence,
                                       SuggestionSource suggestions) {
    return ftxui::Make<EditorComponentBase>(state, screen, std::move(hooks), presence, suggestions);
}

} // namespace editor
