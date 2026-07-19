#include "cursor_adjust.h"

namespace editor {

std::size_t adjust_cursor_for_remote_edit(std::size_t cursor,
                                          std::size_t editPos,
                                          std::size_t removedLen,
                                          std::size_t insertedLen) {
    if (editPos >= cursor) {
        return cursor;
    }
    const std::size_t editEnd = editPos + removedLen;
    if (cursor >= editEnd) {
        return cursor - removedLen + insertedLen;
    }
    return editPos;
}

} // namespace editor
