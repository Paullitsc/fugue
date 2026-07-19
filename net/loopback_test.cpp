// Loopback integration test: an in-process RelayServer + 2-3 real
// net::Client connections over real localhost TCP sockets and real asio
// coroutines, scripted concurrent edits driven directly against
// net::Client/crdt::Document/crdt::OpBuffer (headless -- not through the
// FTXUI UI layer, per plans/phase-3-network.md 3.5), asserting every
// Document converges to an identical text().
//
// Substitution note (see the phase's own acceptance criteria): "two
// terminals on two real machines" is stood in for here, and everywhere
// else in this test suite, by multiple local processes/objects talking
// over real TCP on 127.0.0.1 through the real relay server -- the
// networking code itself doesn't know or care that the peers happen to be
// on the same machine.

#include "test_support.h"

#include <catch2/catch_test_macros.hpp>
#include <string>

using namespace net::test;

namespace {

bool all_online(const std::vector<TestPeer*>& peers) {
    for (auto* p : peers) {
        if (p->state() != net::ConnState::Online)
            return false;
    }
    return true;
}

void drain_all(const std::vector<TestPeer*>& peers) {
    for (auto* p : peers)
        p->drain();
}

bool all_converged(const std::vector<TestPeer*>& peers) {
    const std::string first = peers.front()->text();
    for (auto* p : peers) {
        if (p->text() != first)
            return false;
    }
    return true;
}

} // namespace

TEST_CASE("loopback: two clients converge on a single sequential edit", "[net][loopback]") {
    TestServer server;
    TestPeer alice(101);
    TestPeer bob(202);
    std::vector<TestPeer*> peers{&alice, &bob};

    alice.connect(server.port(), "doc-basic", "alice");
    bob.connect(server.port(), "doc-basic", "bob");

    REQUIRE(poll_until([&] { drain_all(peers); }, [&] { return all_online(peers); }));

    alice.localInsert(0, "hello");
    REQUIRE(poll_until([&] { drain_all(peers); }, [&] { return all_converged(peers); }));
    CHECK(alice.text() == "hello");
    CHECK(bob.text() == "hello");
}

TEST_CASE("loopback: three clients converge under concurrent interleaved edits",
          "[net][loopback]") {
    TestServer server;
    TestPeer a(1);
    TestPeer b(2);
    TestPeer c(3);
    std::vector<TestPeer*> peers{&a, &b, &c};

    a.connect(server.port(), "doc-concurrent", "a");
    b.connect(server.port(), "doc-concurrent", "b");
    c.connect(server.port(), "doc-concurrent", "c");

    REQUIRE(poll_until([&] { drain_all(peers); }, [&] { return all_online(peers); }));

    // All three start from the same (empty) document and type
    // concurrently, at overlapping wall-clock times, without waiting for
    // each other -- exactly the scenario the transport (not the CRDT
    // algorithm, already proven convergent by Phase 2's property suite)
    // needs to prove it delivers correctly.
    a.localInsert(0, "AAAAA");
    b.localInsert(0, "BBBBB");
    c.localInsert(0, "CCCCC");

    // A couple of partial drains before everything settles, to actually
    // exercise interleaved delivery rather than "type everything, then
    // wait" -- give the network a little time to partially propagate.
    drain_all(peers);
    a.localInsert(2, "-mid-");
    b.localDelete(0, 1);

    REQUIRE(poll_until([&] { drain_all(peers); }, [&] { return all_converged(peers); }));

    const std::string converged = a.text();
    INFO("converged text: " << converged);
    CHECK(b.text() == converged);
    CHECK(c.text() == converged);
    // Sanity on total length only (not substring layout or per-letter
    // counts -- concurrent inserts can legitimately interleave characters
    // from different authors, and b's delete-at-0 targets whatever
    // character b's local view happened to have at position 0 at that
    // moment, which depends on delivery order; which exact interleaving
    // wins is the CRDT algorithm's tie-break rule, already covered by
    // Phase 2's property suite, not something this transport test should
    // assert on). What DOES have to hold regardless of ordering: nothing
    // the transport relayed was dropped or duplicated, so the length is
    // deterministic even though the layout isn't: 5+5+5 inserted, 5 more
    // ("-mid-"), 1 deleted = 19.
    CHECK(converged.size() == 19);
}

TEST_CASE("loopback: late joiner catches up to the room's existing state", "[net][loopback]") {
    TestServer server;
    TestPeer early(11);
    std::vector<TestPeer*> earlyOnly{&early};

    early.connect(server.port(), "doc-latejoin", "early");
    REQUIRE(poll_until([&] { drain_all(earlyOnly); }, [&] { return all_online(earlyOnly); }));

    early.localInsert(0, "existing content");
    REQUIRE(poll_until([&] { drain_all(earlyOnly); },
                        [&] { return early.text() == "existing content"; }));

    TestPeer late(12);
    std::vector<TestPeer*> both{&early, &late};
    late.connect(server.port(), "doc-latejoin", "late");

    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_converged(both); }));
    CHECK(late.text() == "existing content");
}

TEST_CASE("loopback: an unreachable server leaves the client cleanly offline",
          "[net][loopback]") {
    TestPeer lonely(999);
    // Port 1 is a reserved/privileged port essentially guaranteed not to
    // have a listener in any test environment -- connect() should just
    // keep retrying with backoff, never crash, never touch the buffer
    // beyond what the caller does locally.
    lonely.connect(1, "doc-unreachable", "lonely");

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    lonely.drain();
    CHECK(lonely.state() != net::ConnState::Online);

    // Standalone/offline-first behavior: local edits still work with no
    // server reachable at all.
    lonely.localInsert(0, "still editable offline");
    CHECK(lonely.text() == "still editable offline");

    lonely.disconnect();
}
