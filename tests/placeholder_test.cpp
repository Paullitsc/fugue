#include "crdt.h"

#include <catch2/catch_test_macros.hpp>

// Proves the Catch2 + CTest pipeline works end-to-end. Replaced by real
// crdt/ unit and property tests in Phase 2 — see plans/phase-2-crdt.md.
TEST_CASE("test pipeline is wired up", "[placeholder]") {
    REQUIRE(crdt::placeholder_version() == 0);
}
