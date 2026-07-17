#include "op_buffer.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <random>

using namespace crdt;

namespace {
constexpr AgentId kA = 1;
constexpr AgentId kB = 2;
constexpr AgentId kC = 3;
} // namespace

TEST_CASE("OpBuffer stashes out-of-order ops and drains them once deps land", "[op_buffer]") {
    Document source(kA);
    Op op1 = source.localInsert(0, "a");
    Op op2 = source.localInsert(1, "b");
    Op op3 = source.localInsert(2, "c");
    Op op4 = source.localInsert(3, "d");

    Document dest(kB);
    OpBuffer buf(dest);

    // Deliver in reverse order.
    REQUIRE_FALSE(buf.apply(op4));
    REQUIRE(buf.pendingCount() == 1);
    REQUIRE_FALSE(buf.apply(op3));
    REQUIRE(buf.pendingCount() == 2);
    REQUIRE_FALSE(buf.apply(op2));
    REQUIRE(buf.pendingCount() == 3);
    REQUIRE(dest.text().empty());

    // The last piece lands -> everything cascades and drains transitively.
    REQUIRE(buf.apply(op1));
    REQUIRE(buf.pendingCount() == 0);
    REQUIRE(dest.text() == "abcd");
}

TEST_CASE("OpBuffer handles deletes that arrive before their target insert", "[op_buffer]") {
    Document source(kA);
    Op ins = source.localInsert(0, "hello");
    Op del = source.localDelete(1, 3); // "ell"

    Document dest(kB);
    OpBuffer buf(dest);

    REQUIRE_FALSE(buf.apply(del));
    REQUIRE(buf.pendingCount() == 1);
    REQUIRE(buf.apply(ins));
    REQUIRE(buf.pendingCount() == 0);
    REQUIRE(dest.text() == "ho");
}

TEST_CASE("OpBuffer converges under many random shuffled delivery orders", "[op_buffer]") {
    Document source(kA);
    std::vector<Op> ops;
    ops.push_back(source.localInsert(0, "the quick brown"));
    ops.push_back(source.localDelete(4, 6)); // remove "quick "
    ops.push_back(source.localInsert(4, "slow "));
    ops.push_back(source.localDelete(0, 4)); // remove "the "
    ops.push_back(source.localInsert(0, "a "));

    std::string expected = source.text();

    std::mt19937 rng(12345);
    for (int trial = 0; trial < 200; ++trial) {
        std::vector<Op> shuffled = ops;
        std::shuffle(shuffled.begin(), shuffled.end(), rng);

        Document dest(kB);
        OpBuffer buf(dest);
        for (const Op& op : shuffled)
            buf.apply(op);

        REQUIRE(buf.pendingCount() == 0);
        REQUIRE(dest.text() == expected);
    }
}

TEST_CASE("OpBuffer: multiple ops waiting on the same dep all drain", "[op_buffer]") {
    // Three independent single-char inserts, all anchored off the same
    // originLeft (nullopt / doc start) won't collide, so build a chain where
    // several later ops share one missing dependency instead: three
    // concurrent replicas' first ops all have originLeft = nullopt, and nothing
    // downstream depends on delivery order among themselves; instead we
    // construct a case where two *different* agents' ops both need the same
    // third op's id as their origin.
    Document source(kA);
    Op base = source.localInsert(0, "X"); // (kA, 0)

    Document branch(kB);
    REQUIRE(std::holds_alternative<Applied>(branch.applyRemote(base)));
    Op left = branch.localInsert(0, "L");  // originRight = X's id
    Op right = branch.localInsert(2, "R"); // originLeft = X's id

    Document dest(
        kC); // destination replica's own agent id is irrelevant here -- it never edits locally.
    OpBuffer buf(dest);
    REQUIRE_FALSE(buf.apply(left));
    REQUIRE_FALSE(buf.apply(right));
    REQUIRE(buf.pendingCount() == 2);

    REQUIRE(buf.apply(base));
    REQUIRE(buf.pendingCount() == 0);
    REQUIRE(dest.text() == "LXR");
}
