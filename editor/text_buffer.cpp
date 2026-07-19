#include "text_buffer.h"

namespace editor {

size_t line_count_of(const std::string& text) {
    if (text.empty()) {
        return 1;
    }
    size_t count = 1;
    for (const char c : text) {
        if (c == '\n') {
            ++count;
        }
    }
    // A trailing newline terminates the last line rather than starting a
    // new empty one (a file ending in '\n' has as many lines as newlines).
    if (text.back() == '\n') {
        --count;
    }
    return count;
}

std::string line_of(const std::string& text, size_t line) {
    size_t start = 0;
    size_t current = 0;
    while (current < line) {
        const size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            return {}; // requested line past end of buffer; defensive empty.
        }
        start = nl + 1;
        ++current;
    }
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
        end = text.size();
    }
    return text.substr(start, end - start);
}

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
    return line_count_of(buffer_.str());
}

std::string GapBufferText::line(size_t line) const {
    return line_of(buffer_.str(), line);
}

} // namespace editor
