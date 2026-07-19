// End-to-end "offline edit -> close -> reopen -> reconnect -> converge"
// test (plans/phase-4-presence-persistence.md's flagship persistence
// acceptance criterion): persist a client's Document to disk
// (crdt::storage), destroy that client object entirely, build a BRAND NEW
// one by loading from disk (crdt::storage::load, with a different agent id
// -- simulating a genuinely new process launch, see storage.h's doc
// comment on why the caller's agent must always win), and reconnect it to
// a peer that stayed online the whole time editing independently.
//
// Uses net::test::TestPeer (net/test_support.h) rather than the real
// editor::CrdtText/NetworkBridge: NetworkBridge's UiPoster is
// screen_.Post()/PostEvent(), which only actually runs queued work while a
// REAL ftxui::ScreenInteractive is inside Loop() -- not something a
// headless test can drive. TestPeer wires a real net::Client to a real
// crdt::Document exactly the way NetworkBridge wires it to CrdtText, minus
// FTXUI, which is the same substitution loopback_test.cpp/
// partition_test.cpp already make for their own (non-persisted)
// convergence tests. See net/test_support.h's TestPeer(Document) doc
// comment for the same rationale, spelled out where the constructor lives.

#include "storage.h"
#include "test_support.h"

#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <random>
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

bool all_converged(const std::vector<TestPeer*>& peers) {
    const std::string first = peers.front()->text();
    for (auto* p : peers) {
        if (p->text() != first)
            return false;
    }
    return true;
}

// A unique temp base path for one test case's client-side persistence
// files, removed in the destructor.
class TempBase {
public:
    TempBase() {
        std::random_device rd;
        path_ = std::filesystem::temp_directory_path() /
                ("net_persistence_test_" + std::to_string(rd()) + "_" + std::to_string(rd()));
    }
    ~TempBase() {
        std::error_code ec;
        std::filesystem::path snap = path_;
        snap += ".snapshot";
        std::filesystem::path oplog = path_;
        oplog += ".oplog";
        std::filesystem::remove(snap, ec);
        std::filesystem::remove(oplog, ec);
    }
    TempBase(const TempBase&) = delete;
    TempBase& operator=(const TempBase&) = delete;

    [[nodiscard]] const std::filesystem::path& base() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("persistence: offline edit -> close -> reopen -> reconnect -> converge",
          "[net][persistence]") {
    TestServer server;
    TempBase clientStorage;
    constexpr crdt::AgentId kFirstLaunchAgent = 5001;
    constexpr crdt::AgentId kSecondLaunchAgent =
        5002; // a DIFFERENT id, simulating a new process launch.

    // ---- "Session 1": edit fully offline (never connects), then persist
    // and destroy the client object -- as if the process were killed. ----
    {
        TestPeer alice(kFirstLaunchAgent);
        alice.localInsert(0, "offline edit | ");

        crdt::storage::Writer writer(clientStorage.base(), alice.document());
        const crdt::StateVector before; // empty -- nothing persisted yet.
        writer.append(alice.document().diffSince(before));
        // flush(), NOT compact(): a normal quit flushes the buffered op to
        // the oplog file as-is. compact() would fold it into a fresh
        // snapshot and empty the oplog -- fine for not losing data, but
        // Document::fromSnapshot's own doc comment flags that a snapshot-
        // only restore's opLog_ starts EMPTY, which would make THIS
        // specific scenario (a peer who has never synced with alice
        // before, meeting her for the first time right after restart)
        // unable to receive her content via diffSince(). flush() keeps
        // the real op in the oplog file, which DOES get replayed back
        // into the restored Document's opLog_ by load() below -- exactly
        // the "supported" flow that doc comment describes.
        writer.flush();
    }
    // `alice` (session 1) is now fully gone -- no lingering object, no
    // lingering connection.

    // ---- Meanwhile / concurrently: a peer that's been online the whole
    // time, editing independently. ----
    TestPeer bob(6001);
    bob.connect(server.port(), "doc-persist-e2e", "bob");
    std::vector<TestPeer*> bobOnly{&bob};
    REQUIRE(
        poll_until([&] { drain_all(bobOnly); }, [&] { return bob.state() == ConnState::Online; }));
    bob.localInsert(0, "bob's independent edit | ");

    // ---- "Session 2": reopen -- load from disk into a BRAND NEW Document/
    // TestPeer (different agent id, simulating a fresh process launch),
    // then reconnect. ----
    crdt::storage::LoadResult restored =
        crdt::storage::load(clientStorage.base(), kSecondLaunchAgent);
    REQUIRE(restored.warnings.empty());
    REQUIRE(restored.document.text() == "offline edit | ");
    REQUIRE(restored.document.agent() == kSecondLaunchAgent);

    TestPeer alice2(std::move(restored.document));
    alice2.connect(server.port(), "doc-persist-e2e", "alice");

    std::vector<TestPeer*> both{&alice2, &bob};
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));
    REQUIRE(poll_until(
        [&] { drain_all(both); }, [&] { return all_converged(both); }, std::chrono::seconds(15)));

    const std::string converged = alice2.text();
    INFO("converged text: " << converged);
    CHECK(converged.find("offline edit") != std::string::npos);
    CHECK(converged.find("bob's independent edit") != std::string::npos);
    CHECK(bob.text() == converged);
}
