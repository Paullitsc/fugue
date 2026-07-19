// Automated partition/reconnect regression test (plans/phase-3-network.md
// 3.5's flagship acceptance criterion): disconnect one client (a real
// socket close, via Client::stop()), both sides keep editing
// independently while partitioned, reconnect (Client::start() again --
// a full fresh Hello/Welcome + sync handshake, indistinguishable on the
// wire from an automatic backoff-driven reconnect), and assert
// convergence. This is a real CTest-registered test, not a manual demo
// step.

#include "test_support.h"

#include <catch2/catch_test_macros.hpp>
#include <string>

using namespace net::test;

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

bool all_converged(const std::vector<TestPeer*>& peers) {
    const std::string first = peers.front()->text();
    for (auto* p : peers) {
        if (p->text() != first)
            return false;
    }
    return true;
}

} // namespace

TEST_CASE("partition: offline edits on both sides converge on reconnect", "[net][partition]") {
    TestServer server;
    TestPeer a(501);
    TestPeer b(502);
    std::vector<TestPeer*> both{&a, &b};

    a.connect(server.port(), "doc-partition", "a");
    b.connect(server.port(), "doc-partition", "b");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));

    // Baseline: prove sync works before we break anything.
    a.localInsert(0, "start ");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_converged(both); }));
    REQUIRE(a.text() == "start ");

    // ---- Partition: close b's socket. ----
    b.disconnect();
    // Drain any in-flight completions from the disconnect itself.
    drain_all(both);
    REQUIRE(b.state() != net::ConnState::Online);

    // Both sides keep editing independently while partitioned. `a` is
    // still connected to the server (so its edits DO reach the room
    // immediately -- b just isn't there to receive them yet); `b` edits
    // purely against its own local Document while offline, exactly like
    // the real editor's offline-first behavior (CrdtText::insert/erase
    // work identically online or offline -- only the network send is a
    // best-effort no-op while disconnected).
    a.localInsert(a.text().size(), "| a-offline-edit");
    b.localInsert(b.text().size(), "| b-offline-edit");

    // Sanity: they've genuinely diverged during the partition.
    REQUIRE(a.text() != b.text());

    // ---- Reconnect: a fresh connection, same agent id, full re-handshake. ----
    b.connect(server.port(), "doc-partition", "b");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_converged(both); },
                        std::chrono::seconds(15)));

    const std::string converged = a.text();
    INFO("converged text: " << converged);
    CHECK(b.text() == converged);
    CHECK(converged.find("a-offline-edit") != std::string::npos);
    CHECK(converged.find("b-offline-edit") != std::string::npos);
}

TEST_CASE("partition: a client that never reconnects doesn't wedge the room for others",
          "[net][partition]") {
    TestServer server;
    TestPeer a(601);
    TestPeer b(602);
    std::vector<TestPeer*> both{&a, &b};

    a.connect(server.port(), "doc-partition-2", "a");
    b.connect(server.port(), "doc-partition-2", "b");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));

    a.localInsert(0, "hello");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_converged(both); }));

    b.disconnect();
    drain_all(both);

    // b is gone for good in this test; a keeps editing and must still work
    // fine on its own (the room isn't stalled by the departed member).
    std::vector<TestPeer*> aOnly{&a};
    a.localInsert(a.text().size(), " world");
    REQUIRE(poll_until([&] { drain_all(aOnly); }, [&] { return a.text() == "hello world"; }));
    CHECK(a.state() == net::ConnState::Online);
}
