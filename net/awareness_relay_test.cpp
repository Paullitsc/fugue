// End-to-end awareness relay tests: an in-process RelayServer + real
// net::Client connections over real localhost TCP sockets (net/test_support.h's
// TestServer/TestPeer, same harness net/loopback_test.cpp and
// net/partition_test.cpp use for the Sync side), exercising the FULL path
// -- Client::sendAwareness -> wire -> RelayServer relay -> wire ->
// AwarenessTable::receive -- not just the pure encode/decode or pure
// AwarenessTable logic net/awareness_test.cpp already covers in isolation.
//
// Also covers the acceptance criterion "closing one removes its cursor
// promptly (null on disconnect) and the timeout path is test-covered" at
// the relay-server level: RelayServer::leaveRoomOnStrand synthesizing a
// state=null entry, not just AwarenessTable accepting one if it arrived.

#include "test_support.h"

#include <catch2/catch_test_macros.hpp>
#include <string>

using namespace net::test;
using namespace net;

namespace {

void drain_all(const std::vector<TestPeer*>& peers) {
    for (auto* p : peers)
        p->drain();
}

bool all_online(const std::vector<TestPeer*>& peers) {
    for (auto* p : peers) {
        if (p->state() != net::ConnState::Online)
            return false;
    }
    return true;
}

AwarenessState cursorAt(crdt::Id id, std::string name) {
    return AwarenessState{
        .name = std::move(name),
        .colorIndex = 0,
        .cursor = {.anchor = id, .head = id},
    };
}

} // namespace

TEST_CASE("awareness relay: a peer's cursor update reaches the other member", "[net][awareness]") {
    TestServer server;
    TestPeer alice(9001);
    TestPeer bob(9002);
    std::vector<TestPeer*> both{&alice, &bob};

    alice.connect(server.port(), "doc-awareness-basic", "alice");
    bob.connect(server.port(), "doc-awareness-basic", "bob");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));

    alice.sendAwareness(cursorAt(crdt::Id{9001, 0}, "alice"));

    REQUIRE(poll_until([&] { drain_all(both); },
                       [&] { return bob.awareness().liveEntries().contains(9001); }));
    const AwarenessEntry& seen = bob.awareness().liveEntries().at(9001);
    CHECK(seen.state->name == "alice");
    CHECK(seen.clientId == 9001);

    // Not a CRDT op -- must never have touched bob's Document.
    CHECK(bob.text().empty());
}

TEST_CASE("awareness relay: disconnecting a peer removes its cursor promptly (null on disconnect)",
          "[net][awareness]") {
    TestServer server;
    TestPeer alice(9101);
    TestPeer bob(9102);
    std::vector<TestPeer*> both{&alice, &bob};

    alice.connect(server.port(), "doc-awareness-disconnect", "alice");
    bob.connect(server.port(), "doc-awareness-disconnect", "bob");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));

    alice.sendAwareness(cursorAt(crdt::Id{9101, 0}, "alice"));
    REQUIRE(poll_until([&] { drain_all(both); },
                       [&] { return bob.awareness().liveEntries().contains(9101); }));

    // A real socket close, not waiting out the 30s idle timeout -- the
    // server's leaveRoomOnStrand should proactively broadcast state=null.
    alice.disconnect();
    std::vector<TestPeer*> bobOnly{&bob};
    REQUIRE(poll_until([&] { drain_all(bobOnly); },
                       [&] { return !bob.awareness().liveEntries().contains(9101); },
                       std::chrono::seconds(10)));
}

TEST_CASE("awareness relay: three peers each see the other two, none see themselves",
          "[net][awareness]") {
    TestServer server;
    TestPeer a(9201);
    TestPeer b(9202);
    TestPeer c(9203);
    std::vector<TestPeer*> all{&a, &b, &c};

    a.connect(server.port(), "doc-awareness-three", "a");
    b.connect(server.port(), "doc-awareness-three", "b");
    c.connect(server.port(), "doc-awareness-three", "c");
    REQUIRE(poll_until([&] { drain_all(all); }, [&] { return all_online(all); }));

    a.sendAwareness(cursorAt(crdt::Id{9201, 0}, "a"));
    b.sendAwareness(cursorAt(crdt::Id{9202, 0}, "b"));
    c.sendAwareness(cursorAt(crdt::Id{9203, 0}, "c"));

    REQUIRE(poll_until([&] { drain_all(all); },
                       [&] {
                           return a.awareness().size() == 2 && b.awareness().size() == 2 &&
                                  c.awareness().size() == 2;
                       }));
    CHECK_FALSE(a.awareness().liveEntries().contains(9201));
    CHECK_FALSE(b.awareness().liveEntries().contains(9202));
    CHECK_FALSE(c.awareness().liveEntries().contains(9203));
}

TEST_CASE("awareness relay: colorIndex is assigned round-robin over the palette by join order",
          "[net][awareness]") {
    TestServer server;
    TestPeer a(9301);
    TestPeer b(9302);
    TestPeer c(9303);

    a.connect(server.port(), "doc-awareness-color", "a");
    REQUIRE(poll_until([&] { a.drain(); }, [&] { return a.state() == net::ConnState::Online; }));
    b.connect(server.port(), "doc-awareness-color", "b");
    REQUIRE(poll_until([&] { b.drain(); }, [&] { return b.state() == net::ConnState::Online; }));
    c.connect(server.port(), "doc-awareness-color", "c");
    REQUIRE(poll_until([&] { c.drain(); }, [&] { return c.state() == net::ConnState::Online; }));

    CHECK(a.colorIndex() == 0);
    CHECK(b.colorIndex() == 1);
    CHECK(c.colorIndex() == 2);
}

TEST_CASE("awareness relay: rapid cursor moves are rate-limited, not dropped entirely",
          "[net][awareness]") {
    // Sends a burst of updates far faster than kAwarenessMinSendInterval --
    // the receiver should end up with SOME live, non-stale entry (the
    // coalescing must still deliver the LATEST state eventually, not
    // silently swallow everything).
    TestServer server;
    TestPeer alice(9401);
    TestPeer bob(9402);
    std::vector<TestPeer*> both{&alice, &bob};

    alice.connect(server.port(), "doc-awareness-burst", "alice");
    bob.connect(server.port(), "doc-awareness-burst", "bob");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));

    for (int i = 0; i < 50; ++i) {
        alice.sendAwareness(cursorAt(crdt::Id{9401, static_cast<std::uint64_t>(i)}, "alice"));
        drain_all(both);
    }

    REQUIRE(poll_until([&] { drain_all(both); },
                       [&] { return bob.awareness().liveEntries().contains(9401); },
                       std::chrono::seconds(5)));
    // The exact anchor delivered depends on timing (coalescing keeps only
    // the LATEST as of whenever the rate limiter actually let a send
    // through), but SOME valid entry from alice must have arrived.
    CHECK(bob.awareness().liveEntries().at(9401).state->name == "alice");
}
