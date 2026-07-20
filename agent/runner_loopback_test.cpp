// The flagship Phase 5 integration test (plans/phase-5-ai-agent.md's
// required loopback scenario): real net::Client/RelayServer sockets (via
// net/test_support.h, the same harness net/loopback_test.cpp and
// net/suggestion_relay_test.cpp use), a real agent::AgentRunner driving a
// real FakeBrain (never LlmBrain -- see agent/llm_brain_test.cpp's own file
// comment on why no automated test ever calls LlmBrain::propose()), and
// plain net::test::TestPeer instances standing in for human clients (the
// same substitution net/loopback_test.cpp's own header comment documents:
// "two terminals on two machines" -> multiple local processes/objects over
// real TCP on 127.0.0.1).
//
// The accept/reject path implemented inline here (tryAcceptSuggestion) is
// exactly the logic editor/network_bridge.cpp's accept_suggestion/
// reject_suggestion also implement against the real CrdtText/FTXUI-backed
// editor -- proving the protocol-level correctness independent of the UI
// layer, per the project's established "drive net::Client/crdt::Document
// directly, not through FTXUI" testing discipline (plans/phase-3-network.md
// 3.5, still in force).

#include "fake_brain.h"
#include "runner.h"
#include "test_support.h"

#include <catch2/catch_test_macros.hpp>
#include <string>

using namespace net::test;
using namespace net;

namespace {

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

void drain_all(const std::vector<TestPeer*>& peers, agent::AgentRunner& runner) {
    for (auto* p : peers)
        p->drain();
    runner.drain();
    runner.maybeRepropose();
}

// Mirrors editor/network_bridge.cpp's accept path exactly: resolve anchors
// against the ACCEPTING PEER'S CURRENT document (net::checkSuggestionStale),
// and only mutate + broadcast Update if the live text still matches what was
// proposed -- otherwise broadcast Resolved{Rejected} without touching the
// document at all. Returns true iff applied (Accepted), false iff rejected
// as stale.
bool tryAcceptSuggestion(TestPeer& peer, SuggestionId id, const Propose& p) {
    const StaleCheck check =
        checkSuggestionStale(peer.document().items(), p.anchorStart, p.anchorEnd, p.originalText);
    if (check.stale) {
        const SuggestionMessage msg{
            Resolved{.suggestionId = id, .outcome = ResolvedOutcome::Rejected}};
        // Applied locally too -- the relay excludes the sender from its own
        // broadcast (see net/test_support.h's resolveSuggestionLocally doc
        // comment), so without this the accepting/rejecting peer's own
        // table would never learn its own suggestion was resolved.
        peer.resolveSuggestionLocally(msg);
        peer.sendSuggestion(msg);
        return false;
    }
    const std::size_t len = check.range.endIndex - check.range.startIndex;
    if (len > 0)
        peer.localDelete(check.range.startIndex, len);
    if (!p.replacement.empty())
        peer.localInsert(check.range.startIndex, p.replacement);
    const SuggestionMessage msg{Resolved{.suggestionId = id, .outcome = ResolvedOutcome::Accepted}};
    peer.resolveSuggestionLocally(msg);
    peer.sendSuggestion(msg);
    return true;
}

} // namespace

TEST_CASE("agent loopback: agent proposes via FakeBrain, a human accepts, all replicas (incl. a "
          "third observer) converge",
          "[agent][loopback]") {
    TestServer server;
    TestPeer alice(31001); // types the typo.
    TestPeer bob(31002);   // accepts the suggestion.
    TestPeer carol(31003); // pure observer -- never edits or resolves anything.
    std::vector<TestPeer*> humans{&alice, &bob, &carol};

    agent::FakeBrain brain;
    agent::RunnerConfig config;
    config.clientName = "Claude (agent)";
    config.debounceInterval = std::chrono::milliseconds(50); // short, for a fast test.
    agent::AgentRunner runner(brain, 31099, config);

    alice.connect(server.port(), "doc-agent-accept", "alice");
    bob.connect(server.port(), "doc-agent-accept", "bob");
    carol.connect(server.port(), "doc-agent-accept", "carol");
    runner.connect("127.0.0.1", server.port(), "doc-agent-accept");

    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return all_online(humans) && runner.state() == ConnState::Online; }));

    alice.localInsert(0, "I saw teh cat");
    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return all_converged(humans) && alice.text() == "I saw teh cat"; }));

    // The agent's debounce timer needs the document to have settled AND
    // enough wall-clock time to pass -- poll_until's own repeated drain()
    // calls (which include runner.maybeRepropose()) naturally provide that,
    // since the polling loop sleeps between attempts.
    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return !bob.suggestions().active().empty(); }));
    REQUIRE(bob.suggestions().active().size() == 1);
    const SuggestionId id = bob.suggestions().order().front();
    const Propose proposal = bob.suggestions().active().at(id);
    CHECK(proposal.replacement == "the");
    CHECK(proposal.originalText == "teh");
    CHECK(proposal.agentClientId == 31099);

    // carol also sees it (relayed to every OTHER room member, not just bob).
    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return carol.suggestions().active().contains(id); }));

    // bob accepts: applies the edit on HIS OWN Document, broadcasts a
    // normal Update (the CRDT convergence path) plus Resolved{Accepted}.
    CHECK(tryAcceptSuggestion(bob, id, proposal));
    CHECK(bob.text() == "I saw the cat");

    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return all_converged(humans) && alice.text() == "I saw the cat"; }));

    // The suggestion disappears everywhere -- including carol, who never
    // touched it, and alice, who authored the original typo.
    CHECK_FALSE(bob.suggestions().active().contains(id));
    CHECK_FALSE(carol.suggestions().active().contains(id));
    CHECK_FALSE(alice.suggestions().active().contains(id));

    // The agent's OWN bookkeeping also settles: once its document reflects
    // the fix (a normal CRDT sync of bob's Update, exactly like any other
    // replica), the next reconcile cycle finds FakeBrain no longer flags
    // "teh" and withdraws its own tracking -- see runner.cpp's
    // reconcileProposals() for why this self-heals without the runner
    // needing to process incoming Resolved messages at all.
    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return runner.outstandingSuggestions().size() == 0; }));
}

TEST_CASE("agent loopback: a concurrent edit inside the proposed range makes acceptance "
          "reject-with-stale, never a blind apply",
          "[agent][loopback]") {
    TestServer server;
    TestPeer alice(32001); // types the typo, then concurrently edits it away.
    TestPeer bob(32002);   // tries to accept using its own current (post-race) state.
    std::vector<TestPeer*> humans{&alice, &bob};

    agent::FakeBrain brain;
    agent::RunnerConfig config;
    config.clientName = "Claude (agent)";
    config.debounceInterval = std::chrono::milliseconds(50);
    agent::AgentRunner runner(brain, 32099, config);

    alice.connect(server.port(), "doc-agent-stale", "alice");
    bob.connect(server.port(), "doc-agent-stale", "bob");
    runner.connect("127.0.0.1", server.port(), "doc-agent-stale");

    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return all_online(humans) && runner.state() == ConnState::Online; }));

    // "I saw teh cat" -- "teh" spans visible indices [6, 9).
    alice.localInsert(0, "I saw teh cat");
    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return all_converged(humans) && alice.text() == "I saw teh cat"; }));

    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return !bob.suggestions().active().empty(); }));
    const SuggestionId id = bob.suggestions().order().front();
    const Propose proposal = bob.suggestions().active().at(id);
    REQUIRE(proposal.originalText == "teh");
    REQUIRE(proposal.replacement == "the");

    // THE RACE: alice concurrently edits the exact range the suggestion
    // targets -- BEFORE bob acts on it -- and that edit propagates to bob
    // first (simulating "bob is about to accept, but the room moved under
    // him"). "teh" -> "hot": "I saw teh cat" -> "I saw hot cat".
    alice.localDelete(6, 3);
    alice.localInsert(6, "hot");
    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return bob.text() == "I saw hot cat"; }));

    // Now bob tries to accept -- checkSuggestionStale must catch this
    // against bob's CURRENT document, not the state at proposal time.
    CHECK_FALSE(tryAcceptSuggestion(bob, id, proposal));

    // No blind apply: bob's document is exactly what alice's concurrent
    // edit produced, nothing more -- the acceptance attempt must not have
    // touched it at all.
    CHECK(bob.text() == "I saw hot cat");

    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return all_converged(humans) && alice.text() == "I saw hot cat"; }));

    // Resolved{Rejected} removed the suggestion everywhere, same as an
    // ordinary human rejection -- no third wire value for "stale" (see
    // net/suggestion.h's own doc comment on Resolved::outcome). bob's own
    // table already reflects this (resolveSuggestionLocally, applied
    // synchronously inside tryAcceptSuggestion); alice's requires the
    // relayed frame to actually arrive, hence the poll.
    CHECK_FALSE(bob.suggestions().active().contains(id));
    REQUIRE(poll_until([&] { drain_all(humans, runner); },
                       [&] { return !alice.suggestions().active().contains(id); }));
}
