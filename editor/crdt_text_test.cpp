#include "crdt_text.h"

#include <catch2/catch_test_macros.hpp>

using editor::CrdtText;
using editor::RemoteEditDelta;

namespace {
constexpr crdt::AgentId kLocal = 1;
constexpr crdt::AgentId kRemote = 2;
} // namespace

// ---- Basic TextBuffer interface conformance -------------------------------

TEST_CASE("CrdtText: insert/erase/str/size behave like a plain string", "[crdt_text]") {
    CrdtText text(kLocal);
    CHECK(text.size() == 0);
    CHECK(text.str().empty());

    text.insert(0, "hello");
    CHECK(text.str() == "hello");
    CHECK(text.size() == 5);

    text.insert(5, " world");
    CHECK(text.str() == "hello world");

    text.insert(5, ",");
    CHECK(text.str() == "hello, world");

    text.erase(5, 1); // remove the comma again.
    CHECK(text.str() == "hello world");

    text.erase(0, 6); // remove "hello ".
    CHECK(text.str() == "world");
}

TEST_CASE("CrdtText: constructing with initial content seeds the document", "[crdt_text]") {
    CrdtText text(kLocal, "seeded");
    CHECK(text.str() == "seeded");
    CHECK(text.size() == 6);
}

TEST_CASE("CrdtText: constructing from a pre-built Document (persistence load path) works",
          "[crdt_text]") {
    crdt::Document loaded =
        crdt::Document::fromSnapshot(kLocal, {}, {}); // an empty restored document.
    CrdtText text(std::move(loaded));
    CHECK(text.str().empty());
    CHECK(text.document().agent() == kLocal);

    // Still fully usable afterward -- local edits/drainLocalOps work
    // exactly like a freshly-constructed CrdtText.
    text.insert(0, "restored");
    CHECK(text.str() == "restored");
    CHECK_FALSE(text.drainLocalOps().empty());
}

TEST_CASE("CrdtText: line_count/line match manual splitting, including a trailing newline",
          "[crdt_text]") {
    CrdtText text(kLocal, "abc\nde\nfghij");
    CHECK(text.line_count() == 3);
    CHECK(text.line(0) == "abc");
    CHECK(text.line(1) == "de");
    CHECK(text.line(2) == "fghij");

    CrdtText trailing(kLocal, "one\ntwo\n");
    CHECK(trailing.line_count() == 2); // trailing '\n' doesn't start an extra empty line.
    CHECK(trailing.line(0) == "one");
    CHECK(trailing.line(1) == "two");

    CrdtText empty(kLocal);
    CHECK(empty.line_count() == 1);
    CHECK(empty.line(0).empty());
}

TEST_CASE("CrdtText: empty insert/erase are no-ops (don't queue spurious local ops)",
          "[crdt_text]") {
    CrdtText text(kLocal, "hello");
    (void)text.drainLocalOps(); // clear the seed op.
    text.insert(2, "");
    text.erase(2, 0);
    CHECK(text.str() == "hello");
    CHECK(text.drainLocalOps().empty());
}

// ---- drainLocalOps() --------------------------------------------------

TEST_CASE("CrdtText: drainLocalOps returns exactly the ops produced since the last drain",
          "[crdt_text]") {
    CrdtText text(kLocal);
    CHECK(text.drainLocalOps().empty()); // nothing yet.

    text.insert(0, "ab");
    auto ops1 = text.drainLocalOps();
    REQUIRE(ops1.size() == 1); // one localInsert call -> one Op, per document.h's contract.
    CHECK(text.drainLocalOps().empty()); // drained already -- second call is empty.

    text.erase(0, 1);
    text.insert(1, "X");
    auto ops2 = text.drainLocalOps();
    CHECK(ops2.size() == 2); // two separate calls -> two ops, accumulated since the last drain.
}

TEST_CASE("CrdtText: ops from drainLocalOps replay correctly on a fresh peer Document",
          "[crdt_text]") {
    CrdtText text(kLocal);
    text.insert(0, "hello");
    text.insert(5, " world");
    text.erase(0, 1); // drop the 'h'.
    auto ops = text.drainLocalOps();
    REQUIRE(ops.size() == 3);

    crdt::Document peer(kRemote);
    crdt::OpBuffer peerBuf(peer);
    for (const crdt::Op& op : ops) {
        REQUIRE(peerBuf.apply(op));
    }
    CHECK(peer.text() == text.str());
    CHECK(peer.text() == "ello world");
}

// ---- applyRemote() ------------------------------------------------------

TEST_CASE("CrdtText: applyRemote applies an in-order remote insert and reports the delta",
          "[crdt_text]") {
    crdt::Document source(kRemote);
    crdt::Op op = source.localInsert(0, "hi");

    CrdtText text(kLocal);
    auto delta = text.applyRemote(op);
    REQUIRE(delta.has_value());
    CHECK(delta->pos == 0);
    CHECK(delta->removedLen == 0);
    CHECK(delta->insertedLen == 2);
    CHECK(text.str() == "hi");
}

TEST_CASE("CrdtText: applyRemote applies an in-order remote delete and reports the delta",
          "[crdt_text]") {
    crdt::Document source(kRemote);
    crdt::Op ins = source.localInsert(0, "hello");

    CrdtText text(kLocal);
    REQUIRE(text.applyRemote(ins).has_value());
    CHECK(text.str() == "hello");

    crdt::Op del = source.localDelete(1, 3); // "ell"
    auto delta = text.applyRemote(del);
    REQUIRE(delta.has_value());
    CHECK(delta->pos == 1);
    CHECK(delta->removedLen == 3);
    CHECK(delta->insertedLen == 0);
    CHECK(text.str() == "ho");
}

TEST_CASE("CrdtText: applyRemote defers a causally-blocked op and returns nullopt", "[crdt_text]") {
    crdt::Document source(kRemote);
    crdt::Op op1 = source.localInsert(0, "a");
    crdt::Op op2 = source.localInsert(1, "b");

    CrdtText text(kLocal);
    // op2's origin is op1, which hasn't arrived yet -- must defer.
    auto deferred = text.applyRemote(op2);
    CHECK_FALSE(deferred.has_value());
    CHECK(text.str().empty()); // nothing visibly changed.

    // Landing the dependency drains BOTH ops in one call; the reported
    // delta describes their combined net effect (see crdt_text.h's
    // documented approximation for this multi-drain case).
    auto combined = text.applyRemote(op1);
    REQUIRE(combined.has_value());
    CHECK(text.str() == "ab");
    CHECK(combined->insertedLen == 2);
    CHECK(combined->removedLen == 0);
}

TEST_CASE("CrdtText: applyRemote interleaved with local edits stays consistent with a peer",
          "[crdt_text]") {
    CrdtText local(kLocal);
    crdt::Document remote(kRemote);
    crdt::OpBuffer remoteBuf(remote);

    local.insert(0, "local ");
    for (auto& op : local.drainLocalOps())
        REQUIRE(remoteBuf.apply(op));

    crdt::Op remoteOp = remote.localInsert(remote.text().size(), "remote");
    auto delta = local.applyRemote(remoteOp);
    REQUIRE(delta.has_value());

    CHECK(local.str() == remote.text());
    CHECK(local.str() == "local remote");
}
