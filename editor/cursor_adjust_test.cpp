#include "cursor_adjust.h"

#include <catch2/catch_test_macros.hpp>

using editor::adjust_cursor_for_remote_edit;

// ---- Pure inserts (removedLen == 0) --------------------------------------

TEST_CASE("insert strictly after the cursor doesn't move it", "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(5, 10, 0, 3) == 5);
}

TEST_CASE("insert exactly at the cursor doesn't move it (appears to the right)",
          "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(5, 5, 0, 3) == 5);
}

TEST_CASE("insert strictly before the cursor shifts it by the inserted length",
          "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(10, 3, 0, 4) == 14);
}

TEST_CASE("insert at the very start of the document shifts every later cursor",
          "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(0, 0, 0, 1) == 0); // at cursor == 0: no move.
    CHECK(adjust_cursor_for_remote_edit(1, 0, 0, 1) == 2);
}

// ---- Pure deletes (insertedLen == 0) -------------------------------------

TEST_CASE("delete strictly after the cursor doesn't move it", "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(5, 10, 3, 0) == 5);
}

TEST_CASE("delete strictly before the cursor shifts it back by the deleted length",
          "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(10, 3, 4, 0) == 6);
}

TEST_CASE("delete range ending exactly at the cursor shifts it back", "[cursor_adjust]") {
    // Deletes [2, 5); cursor was at 5 (right at the boundary) -- entirely
    // before the cursor, so it shifts back by the deleted length.
    CHECK(adjust_cursor_for_remote_edit(5, 2, 3, 0) == 2);
}

TEST_CASE("delete range starting exactly at the cursor doesn't move it", "[cursor_adjust]") {
    // editPos == cursor -- region 1 (at/after the cursor): no move.
    CHECK(adjust_cursor_for_remote_edit(5, 5, 3, 0) == 5);
}

TEST_CASE("delete range strictly containing the cursor clamps it to the delete start",
          "[cursor_adjust]") {
    // Deletes [2, 8); cursor was at 5, strictly inside -- clamp to 2.
    CHECK(adjust_cursor_for_remote_edit(5, 2, 6, 0) == 2);
}

TEST_CASE("delete of the whole document clamps a mid-document cursor to 0",
          "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(7, 0, 20, 0) == 0);
}

// ---- Combined replace (removedLen > 0 && insertedLen > 0) ----------------

TEST_CASE("replace entirely before the cursor shifts by the net delta -- growing",
          "[cursor_adjust]") {
    // Replaces [0, 3) (3 bytes) with 10 bytes -- net +7.
    CHECK(adjust_cursor_for_remote_edit(20, 0, 3, 10) == 27);
}

TEST_CASE("replace entirely before the cursor shifts by the net delta -- shrinking",
          "[cursor_adjust]") {
    // Replaces [0, 10) (10 bytes) with 3 bytes -- net -7.
    CHECK(adjust_cursor_for_remote_edit(20, 0, 10, 3) == 13);
}

TEST_CASE("replace whose removed range contains the cursor clamps to the replace start",
          "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(5, 2, 6, 100) == 2);
}

TEST_CASE("replace at/after the cursor doesn't move it regardless of size",
          "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(5, 5, 50, 1) == 5);
    CHECK(adjust_cursor_for_remote_edit(5, 9, 1, 50) == 5);
}

// ---- Boundary/degenerate cases --------------------------------------------

TEST_CASE("no-op edit (zero length both ways) never moves the cursor", "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(5, 0, 0, 0) == 5);
    CHECK(adjust_cursor_for_remote_edit(5, 5, 0, 0) == 5);
    CHECK(adjust_cursor_for_remote_edit(5, 10, 0, 0) == 5);
}

TEST_CASE("cursor at 0 is only ever clamped or left at 0, never moved backward past it",
          "[cursor_adjust]") {
    CHECK(adjust_cursor_for_remote_edit(0, 0, 5, 0) == 0);
    CHECK(adjust_cursor_for_remote_edit(0, 0, 0, 5) == 0);
}
