#pragma once

#include "text_buffer.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace editor {

// 0-indexed (line, col) of byte offset `offset` against a `lines` split
// (from EditorState::lines() or an equivalent split of the same text --
// see that method's own doc comment for the "no extra empty line from a
// trailing newline" convention this respects). col is a byte offset
// within that line; `offset` past the logical end clamps to the end of
// the last line. A free function (not just a private EditorState method)
// specifically so Phase 4's remote-cursor rendering can map an arbitrary
// resolved anchor position the same way EditorState maps its OWN cursor_
// (EditorState::cursor_line_col delegates to this with offset = cursor_)
// -- one tested implementation of the byte-offset -> (line, col) mapping,
// not two.
[[nodiscard]] std::pair<size_t, size_t> line_col_of(size_t offset,
                                                    const std::vector<std::string>& ls);

// Editor-level state kept separate from the text store itself: cursor
// position, viewport scroll offset, dirty flag, filename, and a status-bar
// message. Owns the TextBuffer it edits (GapBufferText today; CrdtText in
// Phase 3 — this class doesn't care which, it only calls the TextBuffer
// interface).
class EditorState {
public:
    EditorState(std::unique_ptr<TextBuffer> buffer, std::string filename);

    // Read-only: all mutation must go through the methods below so cursor_
    // and dirty_ never drift out of sync with the buffer's actual content.
    const TextBuffer& buffer() const {
        return *buffer_;
    }

    // Cursor as a byte offset into buffer().str().
    size_t cursor() const {
        return cursor_;
    }

    size_t viewport_top() const {
        return viewport_top_;
    }

    bool dirty() const {
        return dirty_;
    }

    const std::string& filename() const {
        return filename_;
    }
    void set_filename(std::string name) {
        filename_ = std::move(name);
    }

    const std::string& status_message() const {
        return status_message_;
    }
    void set_status_message(std::string message) {
        status_message_ = std::move(message);
    }
    void clear_status_message() {
        status_message_.clear();
    }

    // Splits the current buffer contents into display lines (no trailing
    // '\n' per entry; a trailing newline in the file does not produce an
    // extra empty line — see TextBuffer::line_count). O(n) in buffer size;
    // it materializes the whole buffer via str(). Call once per frame /
    // per edit and reuse rather than calling repeatedly in a loop.
    std::vector<std::string> lines() const;

    // 0-indexed (line, col) of the cursor against a `lines` split obtained
    // from lines(). col is a byte offset within that line.
    std::pair<size_t, size_t> cursor_line_col(const std::vector<std::string>& ls) const;

    // Editing operations. All update the buffer, move the cursor, and set
    // the dirty flag as appropriate.
    void insert_text(std::string_view text);
    void backspace();
    void delete_forward();
    void move_left();
    void move_right();
    void move_up();
    void move_down();
    void move_home();
    void move_end();
    void page_up(size_t page_size);
    void page_down(size_t page_size);

    void mark_saved() {
        dirty_ = false;
    }

    // Keeps the cursor's line within [viewport_top_, viewport_top_ +
    // visible_rows), scrolling the minimum amount necessary. Also clamps
    // viewport_top_ so it never scrolls past the point where the last line
    // is still visible (when the buffer is shorter than visible_rows).
    void scroll_into_view(size_t visible_rows);

    // Phase 3: called after a REMOTE edit has already mutated buffer() in
    // place (via CrdtText::applyRemote, driven by the network layer) --
    // this is NOT a mutation entry point itself (nothing here touches the
    // buffer), it only keeps cursor_/dirty_ in sync with a change that
    // happened underneath this EditorState. `pos`/`removed_len`/
    // `inserted_len` describe the edit exactly the way
    // editor::adjust_cursor_for_remote_edit expects (see cursor_adjust.h
    // for the full rule -- this is deliberately the ONLY call site for
    // that function, to keep the cursor-stability logic in one tested
    // place rather than inlined ad hoc).
    void note_external_edit(size_t pos, size_t removed_len, size_t inserted_len);

    // Phase 3: connection status surfaced in the status bar
    // ("online"/"offline"/"syncing..." etc, or empty in standalone mode --
    // render_status_bar only shows it when non-empty, so this is a no-op
    // visually unless a NetworkBridge is actually wired up).
    const std::string& connection_status() const {
        return connection_status_;
    }
    void set_connection_status(std::string status) {
        connection_status_ = std::move(status);
    }

private:
    size_t offset_of_line_col(const std::vector<std::string>& ls, size_t line, size_t col) const;

    std::unique_ptr<TextBuffer> buffer_;
    size_t cursor_ = 0;
    size_t viewport_top_ = 0;
    // "Sticky" column remembered across vertical moves so that arrowing up
    // through a short line and back down restores the original column,
    // matching common editor behavior.
    size_t preferred_col_ = 0;
    bool dirty_ = false;
    std::string filename_;
    std::string status_message_;
    std::string connection_status_;
};

} // namespace editor
