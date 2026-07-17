// Deterministic sanity checks for BlockDocument (Stage C), mirroring
// document_test.cpp's naive-Document cases so the two are easy to compare by
// eye. tests/crdt_properties.cpp carries the randomized differential
// verification against Document; these are the cheap, readable checks plus a
// few tests specifically targeting split()/block-extension behavior that
// only make sense for the block-compressed storage.

#include "block_document.h"
#include "op_buffer.h"

#include <catch2/catch_test_macros.hpp>

using namespace crdt;

namespace {
constexpr AgentId kA = 1;
constexpr AgentId kB = 2;
} // namespace

TEST_CASE("block: single replica insert/delete", "[block_document]") {
    BlockDocument doc(kA);

    doc.localInsert(0, "hello");
    REQUIRE(doc.text() == "hello");

    doc.localInsert(5, " world");
    REQUIRE(doc.text() == "hello world");

    doc.localInsert(0, ">>");
    REQUIRE(doc.text() == ">>hello world");

    doc.localDelete(0, 2);
    REQUIRE(doc.text() == "hello world");

    doc.localDelete(5, 6);
    REQUIRE(doc.text() == "hello");
}

TEST_CASE("block: sequential typing extends one block instead of creating one per char",
          "[block_document]") {
    BlockDocument doc(kA);
    for (char c : std::string("hello world")) {
        doc.localInsert(doc.text().size(), std::string_view(&c, 1));
    }
    REQUIRE(doc.text() == "hello world");
    // The whole point of Stage C: 11 keystrokes, one contiguous block.
    REQUIRE(doc.blockCount() == 1);
}

TEST_CASE("block: typing in the middle does not extend the wrong block", "[block_document]") {
    BlockDocument doc(kA);
    doc.localInsert(0, "ac");    // one block "ac"
    doc.localInsert(1, "b");     // insert between -> must split, not extend
    REQUIRE(doc.text() == "abc");
    // "ac" splits into "a" and "c"; "b" is its own block (not agent-contiguous
    // with "a" in DOCUMENT ORDER even though it shares an agent) -- 3 blocks.
    REQUIRE(doc.blockCount() == 3);
}

TEST_CASE("block: two replicas converge on sequential delivery", "[block_document]") {
    BlockDocument a(kA);
    BlockDocument b(kB);

    Op op1 = a.localInsert(0, "abc");
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op1)));
    REQUIRE(a.text() == b.text());

    Op op2 = b.localInsert(3, "def");
    REQUIRE(std::holds_alternative<Applied>(a.applyRemote(op2)));
    REQUIRE(a.text() == b.text());
    REQUIRE(a.text() == "abcdef");
}

TEST_CASE("block: applyRemote is idempotent", "[block_document]") {
    BlockDocument a(kA);
    BlockDocument b(kB);

    Op op = a.localInsert(0, "xyz");
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    std::string once = b.text();

    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    REQUIRE(b.text() == once);
    REQUIRE(b.blockCount() == 1); // one InsertOp -> one block, re-delivery is a no-op.

    Op del = a.localDelete(0, 1);
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(del)));
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(del)));
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(del)));
    REQUIRE(b.text() == "yz");
}

TEST_CASE("block: applyRemote defers on missing causal deps and never partially applies",
          "[block_document]") {
    BlockDocument a(kA);
    BlockDocument b(kB);

    Op op1 = a.localInsert(0, "a"); // (kA, 0)
    Op op2 = a.localInsert(1, "b"); // (kA, 1) -- extends a's block, but still its own InsertOp
    Op op3 = a.localInsert(2, "c"); // (kA, 2)

    auto result = b.applyRemote(op3);
    REQUIRE(std::holds_alternative<Deferred>(result));
    REQUIRE(b.text().empty());

    result = b.applyRemote(op2);
    REQUIRE(std::holds_alternative<Deferred>(result)); // still missing op1.

    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op1)));
    REQUIRE(b.text() == "a");
    REQUIRE(b.text() == "a"); // op2/op3 still pending -- applyRemote doesn't auto-retry.
}

TEST_CASE("block: deleteOp defers when its target isn't present yet", "[block_document]") {
    BlockDocument a(kA);
    BlockDocument b(kB);

    Op ins = a.localInsert(0, "hello");
    Op del = a.localDelete(1, 3); // deletes "ell" -- forces a's own doc to split "hello".

    auto result = b.applyRemote(del);
    REQUIRE(std::holds_alternative<Deferred>(result));

    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(ins)));
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(del)));
    REQUIRE(b.text() == "ho");
}

TEST_CASE("block: state vector advances contiguously across mixed insert/delete ops",
          "[block_document]") {
    BlockDocument doc(kA);
    REQUIRE(doc.stateVector().empty());

    doc.localInsert(0, "abc");
    StateVector sv = doc.stateVector();
    REQUIRE(sv.at(kA) == 2);

    doc.localDelete(0, 1);
    sv = doc.stateVector();
    REQUIRE(sv.at(kA) == 3);

    doc.localInsert(0, "z"); // NOT contiguous with the "abc" block (delete consumed seq 3).
    sv = doc.stateVector();
    REQUIRE(sv.at(kA) == 4);
    REQUIRE(doc.text() == "zbc");
}

TEST_CASE("block: localDelete spanning multiple origin agents logs every run but returns only "
          "the first",
          "[block_document]") {
    BlockDocument a(kA);
    BlockDocument b(kB);

    Op opA = a.localInsert(0, "AA");
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(opA)));
    Op opB = b.localInsert(1, "BB");
    REQUIRE(std::holds_alternative<Applied>(a.applyRemote(opB)));
    REQUIRE(a.text() == "ABBA");
    REQUIRE(a.text() == b.text());

    StateVector before = a.stateVector();
    Op firstDel = a.localDelete(0, 4);
    REQUIRE(a.text().empty());

    std::vector<Op> diff = a.diffSince(before);
    REQUIRE(diff.size() >= 1);
    REQUIRE(diff.front() == firstDel);

    for (const Op& op : diff) {
        auto result = b.applyRemote(op);
        REQUIRE(std::holds_alternative<Applied>(result));
    }
    REQUIRE(b.text().empty());
    REQUIRE(a.text() == b.text());
}

TEST_CASE("block: diffSince returns exactly the ops a stale state vector is missing",
          "[block_document]") {
    BlockDocument a(kA);
    a.localInsert(0, "ab");
    StateVector checkpoint = a.stateVector();

    a.localInsert(2, "cd");
    a.localDelete(0, 1);

    std::vector<Op> diff = a.diffSince(checkpoint);
    REQUIRE(diff.size() == 2);

    BlockDocument b(kB);
    for (const Op& op : a.diffSince({})) {
        REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    }
    REQUIRE(a.text() == b.text());

    for (const Op& op : a.diffSince({})) {
        REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    }
    REQUIRE(a.text() == b.text());
}

// ---- split()-focused: concurrent insert referencing a mid-block origin ---
//
// This is the phase file's flagged highest-risk scenario: agent A types
// "ac" as one local edit (one block), then LATER types "x" between them
// (splitting "ac" into "a"/"c" locally) -- meanwhile a REMOTE op from B,
// created concurrently (before either of A's edits were visible to B),
// references an origin that ends up mid-block by the time it's applied.

TEST_CASE("block: remote insert whose origin is mid-block forces a split", "[block_document]") {
    BlockDocument a(kA);
    BlockDocument b(kB);

    Op op1 = a.localInsert(0, "ac"); // one block, ids (kA,0),(kA,1)
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op1)));
    REQUIRE(b.blockCount() == 1);

    // B concurrently inserts "X" referencing originLeft = (kA,0) ('a') --
    // i.e. "between a and c" -- built by hand so it's independent of B's own
    // local block-extension behavior.
    InsertOp concurrent{Id{kB, 0}, Id{kA, 0}, Id{kA, 1}, "X"};
    auto result = b.applyRemote(Op{concurrent});
    REQUIRE(std::holds_alternative<Applied>(result));
    REQUIRE(b.text() == "aXc");
    // "ac" (1 block) must have split into "a" + "c" to make room -- 3 blocks
    // total (a, X, c).
    REQUIRE(b.blockCount() == 3);

    // Deliver the same concurrent op to `a` (which only has the ORIGINAL,
    // unsplit "ac" block) -- exercises the exact same split path there.
    REQUIRE(std::holds_alternative<Applied>(a.applyRemote(Op{concurrent})));
    REQUIRE(a.text() == "aXc");
    REQUIRE(a.text() == b.text());
}

TEST_CASE("block: delete of a middle sub-range splits both boundaries", "[block_document]") {
    BlockDocument doc(kA);
    doc.localInsert(0, "abcdef"); // one block
    REQUIRE(doc.blockCount() == 1);

    doc.localDelete(2, 2); // delete "cd" -- middle of the block, both sides split.
    REQUIRE(doc.text() == "abef");

    // Re-insert right at the tombstone boundary to make sure the split
    // pointers/index are still coherent.
    doc.localInsert(2, "Z");
    REQUIRE(doc.text() == "abZef");
}
