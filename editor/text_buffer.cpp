#include "text_buffer.h"

namespace editor {

GapBufferText::GapBufferText(std::string_view initial) {
    buffer_.insert(0, initial);
}

void GapBufferText::insert(size_t pos, std::string_view text) {
    buffer_.insert(pos, text);
}

void GapBufferText::erase(size_t pos, size_t len) {
    buffer_.erase(pos, len);
}

size_t GapBufferText::size() const {
    return buffer_.size();
}

std::string GapBufferText::str() const {
    return buffer_.str();
}

size_t GapBufferText::line_count() const {
    const std::string s = buffer_.str();
    if (s.empty()) {
        return 1;
    }
    size_t count = 1;
    for (const char c : s) {
        if (c == '\n') {
            ++count;
        }
    }
    // A trailing newline terminates the last line rather than starting a
    // new empty one (a file ending in '\n' has as many lines as newlines).
    if (s.back() == '\n') {
        --count;
    }
    return count;
}

std::string GapBufferText::line(size_t line) const {
    const std::string s = buffer_.str();
    size_t start = 0;
    size_t current = 0;
    while (current < line) {
        const size_t nl = s.find('\n', start);
        if (nl == std::string::npos) {
            return {}; // requested line past end of buffer; defensive empty.
        }
        start = nl + 1;
        ++current;
    }
    size_t end = s.find('\n', start);
    if (end == std::string::npos) {
        end = s.size();
    }
    return s.substr(start, end - start);
}

} // namespace editor
