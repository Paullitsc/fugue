#pragma once

#include "gap_buffer.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace editor {

// Minimal abstract interface the TUI edits through. GapBufferText
// implements it now; Phase 3's CrdtText implements the same interface with
// crdt::Document as the source of truth, so the swap only touches this one
// seam. Keep this interface small on purpose.
class TextBuffer {
public:
    virtual ~TextBuffer() = default;

    virtual void insert(size_t pos, std::string_view text) = 0;
    virtual void erase(size_t pos, size_t len) = 0;
    virtual size_t size() const = 0;
    virtual std::string str() const = 0;

    // Number of lines ('\n'-separated; a trailing newline does not create
    // an extra empty line, matching the convention that a file ending in
    // '\n' has as many lines as newlines).
    virtual size_t line_count() const = 0;

    // Text of logical line `line` (0-indexed), without the trailing '\n'.
    virtual std::string line(size_t line) const = 0;
};

// Shared str()-based line splitting (scans for '\n' each call — O(n) per
// call rather than maintaining a line index; fine at the file sizes this
// phase targets, revisit with a maintained line-offset index if larger
// files matter). Used by both GapBufferText and CrdtText (editor/
// crdt_text.h) so the "trailing newline doesn't start an extra empty line"
// convention lives in exactly one place.
[[nodiscard]] size_t line_count_of(const std::string& text);
[[nodiscard]] std::string line_of(const std::string& text, size_t line);

// TextBuffer backed by GapBuffer. Line lookups are computed by scanning
// str() for '\n' each call — O(n) per call rather than maintaining a line
// index. Fine at the file sizes this phase targets (hundreds of lines);
// revisit with a maintained line-offset index if larger files matter.
class GapBufferText : public TextBuffer {
public:
    GapBufferText() = default;
    explicit GapBufferText(std::string_view initial);

    void insert(size_t pos, std::string_view text) override;
    void erase(size_t pos, size_t len) override;
    size_t size() const override;
    std::string str() const override;

    size_t line_count() const override;
    std::string line(size_t line) const override;

private:
    GapBuffer buffer_;
};

} // namespace editor
