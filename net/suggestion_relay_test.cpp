// End-to-end Suggestion relay tests: an in-process RelayServer + real
// net::Client connections over real localhost TCP sockets
// (net/test_support.h's TestServer/TestPeer, same harness net/loopback_test.cpp
// and net/awareness_relay_test.cpp use), exercising the FULL path --
// Client::sendSuggestion -> wire -> RelayServer relay -> wire ->
// SuggestionTable::receive -- not just the pure encode/decode or pure
// SuggestionTable logic net/suggestion_test.cpp already covers in isolation.
//
// The stale-suggestion accept race (plans/phase-5-ai-agent.md 5.2's
// explicitly-required test) is covered end-to-end in agent/'s own loopback
// test, which drives a real FakeBrain-backed agent + two human-like peers;
// this file focuses on the relay/transport side of the protocol only,
// mirroring net/awareness_relay_test.cpp's scope for Awareness.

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

Propose makePropose(SuggestionId id, crdt::AgentId agentClientId) {
    return Propose{
        .suggestionId = id,
        .agentClientId = agentClientId,
        .anchorStart = crdt::Id{agentClientId, 0},
        .anchorEnd = crdt::Id{agentClientId, 3},
        .originalText = "teh",
        .replacement = "the",
        .rationale = "typo fix",
    };
}

} // namespace

TEST_CASE("suggestion relay: a Propose reaches the other room member", "[net][suggestion]") {
    TestServer server;
    TestPeer alice(9501);
    TestPeer bob(9502);
    std::vector<TestPeer*> both{&alice, &bob};

    alice.connect(server.port(), "doc-suggestion-basic", "alice");
    bob.connect(server.port(), "doc-suggestion-basic", "bob");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));

    const Propose p = makePropose(1, 9501);
    alice.sendSuggestion(SuggestionMessage{p});

    REQUIRE(poll_until([&] { drain_all(both); },
                       [&] { return bob.suggestions().active().contains(1); }));
    CHECK(bob.suggestions().active().at(1) == p);

    // Not a CRDT op -- must never have touched bob's Document, same
    // structural boundary as Awareness.
    CHECK(bob.text().empty());
    // The sender does not see its own message reflected back (the relay
    // excludes the sender, same as Awareness/Sync).
    CHECK_FALSE(alice.suggestions().active().contains(1));
}

TEST_CASE("suggestion relay: Withdraw removes the suggestion for the other member",
          "[net][suggestion]") {
    TestServer server;
    TestPeer alice(9511);
    TestPeer bob(9512);
    std::vector<TestPeer*> both{&alice, &bob};

    alice.connect(server.port(), "doc-suggestion-withdraw", "alice");
    bob.connect(server.port(), "doc-suggestion-withdraw", "bob");
    REQUIRE(poll_until([&] { drain_all(both); }, [&] { return all_online(both); }));

    alice.sendSuggestion(SuggestionMessage{makePropose(1, 9511)});
    REQUIRE(poll_until([&] { drain_all(both); },
                       [&] { return bob.suggestions().active().contains(1); }));

    alice.sendSuggestion(SuggestionMessage{Withdraw{.suggestionId = 1, .agentClientId = 9511}});
    REQUIRE(poll_until([&] { drain_all(both); },
                       [&] { return !bob.suggestions().active().contains(1); }));
}

TEST_CASE("suggestion relay: Resolved removes the suggestion for every other member",
          "[net][suggestion]") {
    TestServer server;
    TestPeer alice(9521);
    TestPeer bob(9522);
    TestPeer carol(9523);
    std::vector<TestPeer*> all{&alice, &bob, &carol};

    alice.connect(server.port(), "doc-suggestion-resolved", "alice");
    bob.connect(server.port(), "doc-suggestion-resolved", "bob");
    carol.connect(server.port(), "doc-suggestion-resolved", "carol");
    REQUIRE(poll_until([&] { drain_all(all); }, [&] { return all_online(all); }));

    // The agent (alice, standing in) proposes; both bob and carol see it.
    alice.sendSuggestion(SuggestionMessage{makePropose(1, 9521)});
    REQUIRE(poll_until([&] { drain_all(all); },
                       [&] {
                           return bob.suggestions().active().contains(1) &&
                                  carol.suggestions().active().contains(1);
                       }));

    // bob accepts (broadcasts Resolved{Accepted}) -- carol's copy disappears
    // too, exactly like the plan's "rejected/withdrawn suggestions disappear
    // everywhere" acceptance criterion (accepted is symmetric with rejected
    // here: both terminate the suggestion's lifecycle for every peer).
    bob.sendSuggestion(
        SuggestionMessage{Resolved{.suggestionId = 1, .outcome = ResolvedOutcome::Accepted}});
    REQUIRE(poll_until([&] { drain_all(all); },
                       [&] {
                           return !carol.suggestions().active().contains(1) &&
                                  !alice.suggestions().active().contains(1);
                       }));
}

TEST_CASE("suggestion relay: three peers each see a proposal from the other two",
          "[net][suggestion]") {
    TestServer server;
    TestPeer a(9531);
    TestPeer b(9532);
    TestPeer c(9533);
    std::vector<TestPeer*> all{&a, &b, &c};

    a.connect(server.port(), "doc-suggestion-three", "a");
    b.connect(server.port(), "doc-suggestion-three", "b");
    c.connect(server.port(), "doc-suggestion-three", "c");
    REQUIRE(poll_until([&] { drain_all(all); }, [&] { return all_online(all); }));

    a.sendSuggestion(SuggestionMessage{makePropose(101, 9531)});
    b.sendSuggestion(SuggestionMessage{makePropose(102, 9532)});
    c.sendSuggestion(SuggestionMessage{makePropose(103, 9533)});

    REQUIRE(poll_until([&] { drain_all(all); },
                       [&] {
                           return a.suggestions().size() == 2 && b.suggestions().size() == 2 &&
                                  c.suggestions().size() == 2;
                       }));
    CHECK_FALSE(a.suggestions().active().contains(101));
    CHECK_FALSE(b.suggestions().active().contains(102));
    CHECK_FALSE(c.suggestions().active().contains(103));
}
