#include "document.h"
#include "op_buffer.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

using namespace crdt;

namespace {
constexpr AgentId kA = 1;
constexpr AgentId kB = 2;

// Every integrate() variant runs through the same unit tests -- Stage A
// pitfall list: "YATA and RGA variants both pass the full property suite."
// These are the cheap deterministic checks; tests/crdt_properties.cpp does
// the randomized convergence verification.
IntegrateAlgorithm anyAlgorithm() {
    return GENERATE(
        IntegrateAlgorithm::YataMod, IntegrateAlgorithm::Rga, IntegrateAlgorithm::Fugue);
}
} // namespace

TEST_CASE("single replica insert/delete", "[document]") {
    Document doc(kA, anyAlgorithm());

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

TEST_CASE("two replicas converge on sequential delivery", "[document]") {
    IntegrateAlgorithm algo = anyAlgorithm();
    Document a(kA, algo);
    Document b(kB, algo);

    Op op1 = a.localInsert(0, "abc");
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op1)));
    REQUIRE(a.text() == b.text());

    Op op2 = b.localInsert(3, "def");
    REQUIRE(std::holds_alternative<Applied>(a.applyRemote(op2)));
    REQUIRE(a.text() == b.text());
    REQUIRE(a.text() == "abcdef");
}

TEST_CASE("applyRemote is idempotent", "[document]") {
    IntegrateAlgorithm algo = anyAlgorithm();
    Document a(kA, algo);
    Document b(kB, algo);

    Op op = a.localInsert(0, "xyz");
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    std::string once = b.text();

    // Re-delivering the same op must be a pure no-op, any number of times.
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    REQUIRE(b.text() == once);
    REQUIRE(b.itemCount() == 3);

    Op del = a.localDelete(0, 1);
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(del)));
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(del)));
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(del)));
    REQUIRE(b.text() == "yz");
}

TEST_CASE("applyRemote defers on missing causal deps and never partially applies", "[document]") {
    IntegrateAlgorithm algo = anyAlgorithm();
    Document a(kA, algo);
    Document b(kB, algo);

    Op op1 = a.localInsert(0, "a"); // (kA, 0)
    Op op2 = a.localInsert(1, "b"); // (kA, 1), originLeft = (kA,0)
    Op op3 = a.localInsert(2, "c"); // (kA, 2), originLeft = (kA,1)

    // Deliver out of order: op3 needs op2 (its origin, and the state-vector
    // gap) before it can apply.
    auto result = b.applyRemote(op3);
    REQUIRE(std::holds_alternative<Deferred>(result));
    REQUIRE(b.text().empty()); // must not partially apply.
    REQUIRE(b.itemCount() == 0);

    result = b.applyRemote(op2);
    REQUIRE(std::holds_alternative<Deferred>(result)); // still missing op1.
    REQUIRE(b.itemCount() == 0);

    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op1)));
    REQUIRE(b.text() == "a");

    // op2 and op3 are still not applied automatically -- applyRemote alone
    // doesn't retry; that's OpBuffer's job (tested separately).
    REQUIRE(b.text() == "a");
}

TEST_CASE("deleteOp defers when its target isn't present yet", "[document]") {
    IntegrateAlgorithm algo = anyAlgorithm();
    Document a(kA, algo);
    Document b(kB, algo);

    Op ins = a.localInsert(0, "hello");
    Op del = a.localDelete(1, 3); // deletes "ell"

    auto result = b.applyRemote(del);
    REQUIRE(std::holds_alternative<Deferred>(result));

    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(ins)));
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(del)));
    REQUIRE(b.text() == "ho");
}

TEST_CASE("state vector advances contiguously across mixed insert/delete ops", "[document]") {
    Document doc(kA);
    REQUIRE(doc.stateVector().empty());

    doc.localInsert(0, "abc"); // consumes seq 0,1,2
    StateVector sv = doc.stateVector();
    REQUIRE(sv.at(kA) == 2);

    doc.localDelete(0, 1); // consumes seq 3 (own clock advances on deletes too)
    sv = doc.stateVector();
    REQUIRE(sv.at(kA) == 3);

    doc.localInsert(0, "z"); // consumes seq 4
    sv = doc.stateVector();
    REQUIRE(sv.at(kA) == 4);
}

TEST_CASE("localDelete spanning multiple origin agents logs every run but returns only the first",
          "[document]") {
    Document a(kA);
    Document b(kB);

    // Interleave two agents' inserts so a single visible delete range spans
    // both origins: a inserts "AA" at 0, b inserts "BB" at 1 -> "ABBA".
    Op opA = a.localInsert(0, "AA");
    REQUIRE(std::holds_alternative<Applied>(b.applyRemote(opA)));
    Op opB = b.localInsert(1, "BB");
    REQUIRE(std::holds_alternative<Applied>(a.applyRemote(opB)));
    REQUIRE(a.text() == "ABBA");
    REQUIRE(a.text() == b.text());

    StateVector before = a.stateVector();
    Op firstDel = a.localDelete(0, 4); // delete the whole "ABBA" -- spans kA and kB runs.
    REQUIRE(a.text().empty());

    // The directly-returned op alone is not the full picture for a
    // multi-origin range; diffSince surfaces every DeleteOp actually logged.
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

TEST_CASE("diffSince returns exactly the ops a stale state vector is missing", "[document]") {
    Document a(kA);
    a.localInsert(0, "ab");
    StateVector checkpoint = a.stateVector();

    a.localInsert(2, "cd");
    a.localDelete(0, 1);

    std::vector<Op> diff = a.diffSince(checkpoint);
    REQUIRE(diff.size() == 2); // the "cd" insert and the delete; not the original "ab" insert.

    Document b(kB);
    for (const Op& op : a.diffSince({})) {
        REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    }
    REQUIRE(a.text() == b.text());

    // Applying the same diff again must be a pure no-op (diffSince/applyRemote
    // together are the delta-sync primitive; re-sync must be safe).
    for (const Op& op : a.diffSince({})) {
        REQUIRE(std::holds_alternative<Applied>(b.applyRemote(op)));
    }
    REQUIRE(a.text() == b.text());
}
