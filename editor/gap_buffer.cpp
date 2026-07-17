#include "gap_buffer.h"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace editor {

GapBuffer::GapBuffer() = default;

size_t GapBuffer::size() const {
    return buffer_.size() - (gap_end_ - gap_start_);
}

size_t GapBuffer::logical_to_physical(size_t pos) const {
    return pos < gap_start_ ? pos : pos + (gap_end_ - gap_start_);
}

char GapBuffer::at(size_t pos) const {
    assert(pos < size());
    return buffer_[logical_to_physical(pos)];
}

std::string GapBuffer::str() const {
    std::string result;
    result.reserve(size());
    result.append(buffer_.data(), gap_start_);
    result.append(buffer_.data() + gap_end_, buffer_.size() - gap_end_);
    return result;
}

void GapBuffer::move_gap(size_t pos) {
    assert(pos <= size());
    if (pos == gap_start_) {
        return;
    }
    const size_t gap_len = gap_end_ - gap_start_;
    if (pos < gap_start_) {
        // Gap moves left: shift the bytes in [pos, gap_start_) up past the
        // gap so they end at the new gap_end_.
        const size_t count = gap_start_ - pos;
        std::memmove(buffer_.data() + pos + gap_len, buffer_.data() + pos, count);
    } else {
        // Gap moves right: shift the bytes in [gap_end_, gap_end_ + count)
        // down to start at the current gap_start_.
        const size_t count = pos - gap_start_;
        std::memmove(buffer_.data() + gap_start_, buffer_.data() + gap_end_, count);
    }
    gap_start_ = pos;
    gap_end_ = pos + gap_len;
}

void GapBuffer::grow_gap(size_t min_gap) {
    const size_t gap_len = gap_end_ - gap_start_;
    if (gap_len >= min_gap) {
        return;
    }
    const size_t needed_extra = min_gap - gap_len;
    // Amortize future growth: grow by at least a doubling (or a small
    // floor for tiny buffers) so repeated small inserts stay cheap.
    const size_t growth = std::max(needed_extra, std::max<size_t>(buffer_.size(), 64));

    std::vector<char> new_buffer(buffer_.size() + growth);
    std::copy(buffer_.begin(),
              buffer_.begin() + static_cast<std::ptrdiff_t>(gap_start_),
              new_buffer.begin());
    const size_t new_gap_end = gap_start_ + gap_len + growth;
    std::copy(buffer_.begin() + static_cast<std::ptrdiff_t>(gap_end_),
              buffer_.end(),
              new_buffer.begin() + static_cast<std::ptrdiff_t>(new_gap_end));

    buffer_ = std::move(new_buffer);
    gap_end_ = new_gap_end;
}

void GapBuffer::insert(size_t pos, std::string_view text) {
    assert(pos <= size());
    if (text.empty()) {
        return;
    }
    move_gap(pos);
    if (text.size() > gap_end_ - gap_start_) {
        grow_gap(text.size());
    }
    std::copy(text.begin(), text.end(), buffer_.begin() + static_cast<std::ptrdiff_t>(gap_start_));
    gap_start_ += text.size();
}

void GapBuffer::erase(size_t pos, size_t len) {
    assert(pos <= size());
    const size_t n = size();
    if (len > n - pos) {
        len = n - pos;
    }
    if (len == 0) {
        return;
    }
    // Move the gap to the erase point, then simply absorb the len bytes
    // that now sit immediately after the gap: O(move) + O(1).
    move_gap(pos);
    gap_end_ += len;
}

} // namespace editor
