#include "editor_state.h"

#include "cursor_adjust.h"

#include <algorithm>

namespace editor {

std::pair<size_t, size_t> line_col_of(size_t offset, const std::vector<std::string>& ls) {
    if (ls.empty()) {
        return {0, 0};
    }
    size_t remaining = offset;
    for (size_t i = 0; i < ls.size(); ++i) {
        const size_t line_len = ls[i].size();
        if (remaining <= line_len) {
            return {i, remaining};
        }
        remaining -= line_len + 1; // +1 for the '\n' separator consumed
    }
    // offset at or past the logical end: clamp to the end of the last line.
    return {ls.size() - 1, ls.back().size()};
}

EditorState::EditorState(std::unique_ptr<TextBuffer> buffer, std::string filename)
    : buffer_(std::move(buffer)), filename_(std::move(filename)) {}

std::vector<std::string> EditorState::lines() const {
    std::vector<std::string> result;
    const std::string text = buffer_->str();
    size_t start = 0;
    while (start <= text.size()) {
        const size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            result.push_back(text.substr(start));
            break;
        }
        result.push_back(text.substr(start, nl - start));
        start = nl + 1;
        if (start == text.size()) {
            // Trailing newline: it terminates the last line rather than
            // starting a new empty one.
            break;
        }
    }
    return result;
}

std::pair<size_t, size_t> EditorState::cursor_line_col(const std::vector<std::string>& ls) const {
    return line_col_of(cursor_, ls);
}

size_t
EditorState::offset_of_line_col(const std::vector<std::string>& ls, size_t line, size_t col) const {
    if (ls.empty()) {
        return 0;
    }
    if (line >= ls.size()) {
        line = ls.size() - 1;
    }
    size_t offset = 0;
    for (size_t i = 0; i < line; ++i) {
        offset += ls[i].size() + 1; // +1 for '\n'
    }
    const size_t line_len = ls[line].size();
    if (col > line_len) {
        col = line_len;
    }
    return offset + col;
}

void EditorState::insert_text(std::string_view text) {
    if (text.empty()) {
        return;
    }
    buffer_->insert(cursor_, text);
    cursor_ += text.size();
    dirty_ = true;
    preferred_col_ = cursor_line_col(lines()).second;
}

void EditorState::backspace() {
    if (cursor_ == 0) {
        return;
    }
    buffer_->erase(cursor_ - 1, 1);
    --cursor_;
    dirty_ = true;
    preferred_col_ = cursor_line_col(lines()).second;
}

void EditorState::delete_forward() {
    if (cursor_ >= buffer_->size()) {
        return;
    }
    buffer_->erase(cursor_, 1);
    dirty_ = true;
    preferred_col_ = cursor_line_col(lines()).second;
}

void EditorState::move_left() {
    if (cursor_ == 0) {
        return;
    }
    --cursor_;
    preferred_col_ = cursor_line_col(lines()).second;
}

void EditorState::move_right() {
    if (cursor_ >= buffer_->size()) {
        return;
    }
    ++cursor_;
    preferred_col_ = cursor_line_col(lines()).second;
}

void EditorState::move_up() {
    const auto ls = lines();
    const auto [line, col] = cursor_line_col(ls);
    (void)col;
    if (line == 0) {
        return;
    }
    cursor_ = offset_of_line_col(ls, line - 1, preferred_col_);
}

void EditorState::move_down() {
    const auto ls = lines();
    const auto [line, col] = cursor_line_col(ls);
    (void)col;
    if (line + 1 >= ls.size()) {
        return;
    }
    cursor_ = offset_of_line_col(ls, line + 1, preferred_col_);
}

void EditorState::move_home() {
    const auto ls = lines();
    const auto [line, col] = cursor_line_col(ls);
    (void)col;
    cursor_ = offset_of_line_col(ls, line, 0);
    preferred_col_ = 0;
}

void EditorState::move_end() {
    const auto ls = lines();
    const auto [line, col] = cursor_line_col(ls);
    (void)col;
    const size_t end_col = ls.empty() ? 0 : ls[line].size();
    cursor_ = offset_of_line_col(ls, line, end_col);
    preferred_col_ = end_col;
}

void EditorState::page_up(size_t page_size) {
    if (page_size == 0) {
        return;
    }
    const auto ls = lines();
    const auto [line, col] = cursor_line_col(ls);
    (void)col;
    const size_t new_line = line > page_size ? line - page_size : 0;
    cursor_ = offset_of_line_col(ls, new_line, preferred_col_);
    viewport_top_ = viewport_top_ > page_size ? viewport_top_ - page_size : 0;
}

void EditorState::page_down(size_t page_size) {
    if (page_size == 0) {
        return;
    }
    const auto ls = lines();
    if (ls.empty()) {
        return;
    }
    const auto [line, col] = cursor_line_col(ls);
    (void)col;
    const size_t last_line = ls.size() - 1;
    const size_t new_line = std::min(line + page_size, last_line);
    cursor_ = offset_of_line_col(ls, new_line, preferred_col_);
    viewport_top_ += page_size;
}

void EditorState::note_external_edit(size_t pos, size_t removed_len, size_t inserted_len) {
    if (removed_len == 0 && inserted_len == 0) {
        return;
    }
    cursor_ = adjust_cursor_for_remote_edit(cursor_, pos, removed_len, inserted_len);
    preferred_col_ = cursor_line_col(lines()).second;
    // A remote edit changes buffer().str() the same as a local one does --
    // "dirty" means "differs from what's on disk," which is now true
    // regardless of which side authored the change.
    dirty_ = true;
}

void EditorState::scroll_into_view(size_t visible_rows) {
    if (visible_rows == 0) {
        return;
    }
    const auto ls = lines();
    const auto [line, col] = cursor_line_col(ls);
    (void)col;

    if (line < viewport_top_) {
        viewport_top_ = line;
    } else if (line >= viewport_top_ + visible_rows) {
        viewport_top_ = line - visible_rows + 1;
    }

    const size_t total_lines = ls.size();
    if (total_lines > visible_rows) {
        viewport_top_ = std::min(viewport_top_, total_lines - visible_rows);
    } else {
        viewport_top_ = 0;
    }
}

} // namespace editor
