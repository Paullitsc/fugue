#pragma once

#include <cstddef>

namespace editor {

// Adjusts a cursor byte-offset when a remote edit lands somewhere else in
// the buffer, so the cursor stays "pinned" to the same logical character
// it was pointing at rather than silently drifting -- this is the classic
// off-by-one nest the phase plan calls out, so it's kept in exactly one,
// well-tested function (see cursor_adjust_test.cpp) rather than inlined
// ad hoc wherever a remote op gets applied.
//
// The edit is described the same way a diff describes a change: it
// replaced `removedLen` bytes starting at `editPos` (in the buffer's
// BEFORE-the-edit coordinates) with `insertedLen` new bytes. A pure
// insert has removedLen == 0; a pure delete has insertedLen == 0.
//
// Three regions, in BEFORE-the-edit coordinates:
//   1. editPos >= cursor           -- edit is at/after the cursor: cursor
//      doesn't move. (An edit exactly AT the cursor's position is treated
//      as happening to its right, matching how most editors show a
//      concurrent remote insert appearing after your own cursor rather
//      than shoving it forward.)
//   2. editPos + removedLen <= cursor -- edit is entirely before the
//      cursor: shift by the net length delta (insertedLen - removedLen).
//   3. otherwise -- the removed range straddles the cursor's old
//      position: clamp the cursor to editPos (it "rides" to just before
//      the edited region rather than pointing into the middle of text
//      that no longer exists).
[[nodiscard]] std::size_t adjust_cursor_for_remote_edit(std::size_t cursor,
                                                        std::size_t editPos,
                                                        std::size_t removedLen,
                                                        std::size_t insertedLen);

} // namespace editor
