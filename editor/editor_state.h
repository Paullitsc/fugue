#pragma once

#include "text_buffer.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace editor {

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
};

} // namespace editor
