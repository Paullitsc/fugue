#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace editor {

// A gap buffer over std::vector<char>. The "gap" is a contiguous run of
// unused capacity that sits at the current edit point; inserting or erasing
// right at the gap is amortized O(1), while moving the gap to a new
// position is O(distance moved). This makes localized typing (the common
// case) cheap while keeping the implementation simple (no tree, no rope).
//
// Byte-indexed, not grapheme-aware: `insert`/`erase`/`at` operate on byte
// offsets into the logical (gap-free) text. UTF-8 bytes are stored as-is;
// callers that care about grapheme boundaries must handle that themselves.
class GapBuffer {
public:
    GapBuffer();

    // Inserts `text` so that it begins at logical byte offset `pos`.
    // Precondition: pos <= size().
    void insert(size_t pos, std::string_view text);

    // Erases `len` bytes starting at logical byte offset `pos`. Clamps to
    // the end of the buffer if pos + len exceeds size().
    // Precondition: pos <= size().
    void erase(size_t pos, size_t len);

    // Number of logical bytes currently stored (excludes the gap).
    size_t size() const;

    // Byte at logical offset `pos`. Precondition: pos < size().
    char at(size_t pos) const;

    // Materializes the full logical contents as a contiguous string.
    std::string str() const;

    bool empty() const {
        return size() == 0;
    }

private:
    // Moves the gap so that it begins at logical offset `pos`.
    void move_gap(size_t pos);

    // Grows total storage (and thus the gap) so at least `min_gap` bytes of
    // gap capacity are available.
    void grow_gap(size_t min_gap);

    // Converts a logical offset to a physical index into buffer_ (accounts
    // for the gap sitting before or after that offset).
    size_t logical_to_physical(size_t pos) const;

    std::vector<char> buffer_;
    size_t gap_start_ = 0;
    size_t gap_end_ = 0; // one-past-the-end of the gap; [gap_start_, gap_end_) is unused.
};

} // namespace editor
