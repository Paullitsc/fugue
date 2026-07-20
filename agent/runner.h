#pragma once

// Headless agent runner (plans/phase-5-ai-agent.md 5.1): wires a real
// net::Client to a real crdt::Document + crdt::OpBuffer -- the exact
// pattern net/test_support.h's TestPeer and editor/network_bridge.cpp both
// use, minus FTXUI (this process has no UI at all). Drives an IBrain on a
// debounce timer and reconciles its own outstanding suggestions against the
// brain's fresh output every cycle: new candidates get Proposed, ones the
// brain no longer flags (fixed, or superseded) get Withdrawn -- see
// reconcileProposals() in runner.cpp for the exact fingerprint-based
// dedup/withdraw logic.
//
// Threading: single-threaded from the caller's point of view, exactly like
// net::test::TestPeer -- net::Client's own io thread is internal to it;
// everything it posts back arrives through a private queue this class
// drains via drain(). The real `agent` binary (agent/main.cpp) runs a
// simple poll loop (drain() + maybeRepropose() + sleep); tests call both
// explicitly for deterministic control, the same discipline
// net/loopback_test.cpp's poll_until() already establishes for TestPeer.

#include "brain.h"
#include "client.h"
#include "document.h"
#include "op_buffer.h"
#include "suggestion.h"

#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>

namespace agent {

struct RunnerConfig {
    std::string clientName = "Claude (agent)";
    // "React ~2s after edits settle, not per keystroke" -- the phase's own
    // pitfalls list ("an agent reacting per keystroke is both annoying and
    // floods the room"). Configurable so tests can use a short interval
    // instead of waiting out the production default.
    std::chrono::milliseconds debounceInterval{std::chrono::seconds(2)};
    // Budget (plan 5.5, applied uniformly to both brains so a FakeBrain demo
    // exercises the same cap LlmBrain would need in production): a sliding
    // 60s window: at most this many NEW Propose sends per minute. Proposals
    // held back by the cap are simply reconsidered on the next debounce
    // cycle, not dropped.
    unsigned maxProposalsPerMinute = 20;
};

class AgentRunner {
public:
    // `brain` must outlive this AgentRunner. `agentId` is chosen by the
    // caller before construction, same rationale as net::Client's own
    // agentId parameter (see net/protocol.h's Hello doc comment) --
    // generate with generateAgentId() below, never 0 (reserved for the
    // relay server's own headless replica, net::kServerAgentId).
    AgentRunner(IBrain& brain, crdt::AgentId agentId, RunnerConfig config = {});
    ~AgentRunner();

    AgentRunner(const AgentRunner&) = delete;
    AgentRunner& operator=(const AgentRunner&) = delete;

    void connect(std::string host, std::uint16_t port, std::string docName);
    void disconnect();

    // Runs whatever net::Client posted since the last call (mirrors
    // net::test::TestPeer::drain()). Must be called regularly for the
    // runner to make any progress at all (apply remote ops, learn
    // connection state, etc.) -- the real binary does this in main()'s poll
    // loop; tests call it explicitly, typically via a poll_until()-style
    // helper.
    void drain();

    // If at least config.debounceInterval has passed since the last
    // document change AND this cycle hasn't already reconciled since then,
    // asks the brain for fresh proposals and reconciles them against
    // outstandingSuggestions() (see runner.cpp's reconcileProposals): new
    // ones get Proposed (subject to the per-minute cap), ones no longer
    // present get Withdrawn. A no-op if nothing has changed since the last
    // reconciliation, so it's safe (and expected) to call this frequently
    // from a poll loop.
    void maybeRepropose();

    [[nodiscard]] net::ConnState state() const;
    [[nodiscard]] std::string documentText() const;

    // OUR OWN currently-active (Proposed, not yet Withdrawn/Resolved)
    // suggestions -- exposed for tests and for the demo's own logging.
    [[nodiscard]] const net::SuggestionTable& outstandingSuggestions() const {
        return outstanding_;
    }

private:
    struct UiQueue; // private closure queue, same role as net::test::ManualUiQueue.

    void onRemoteOpsApplied();
    void reconcileProposals();
    net::SuggestionId sendProposal(const Proposal& p);
    void withdraw(net::SuggestionId id);
    [[nodiscard]] net::SuggestionId generateSuggestionId();
    [[nodiscard]] bool underRateLimit(std::chrono::steady_clock::time_point now);
    // Broadcasts this agent's own presence (plans/phase-5-ai-agent.md 5.1:
    // "its cursor parks at the range it's currently reading/proposing --
    // great demo detail"): anchored at the first outstanding suggestion's
    // anchorStart if we currently have any active proposals out, else END
    // (idle). Called once right after the join handshake completes (so
    // presence appears immediately, before any reconciliation has run) and
    // again at the end of every reconcileProposals() cycle. A single call
    // is enough to keep presence alive thereafter -- net::Client's own 15s
    // heartbeat (net/awareness.h's kAwarenessHeartbeatInterval) automatically
    // re-sends whatever state was last given to sendAwareness(), well under
    // AwarenessTable's 30s idle timeout.
    void broadcastPresence();

    IBrain& brain_;
    RunnerConfig config_;
    crdt::Document doc_;
    crdt::OpBuffer buf_;
    std::unique_ptr<UiQueue> uiQueue_;
    std::unique_ptr<net::Client> client_;
    std::uint8_t colorIndex_ = 0; // server-assigned (Welcome::colorIndex); 0 until onWelcome fires.

    std::mt19937_64 idRng_;

    net::SuggestionTable outstanding_; // suggestions WE proposed, keyed by our own minted ids.
    // fingerprint(anchorStart, anchorEnd, replacement) -> the suggestionId we
    // sent for it -- lets reconcileProposals() tell "already outstanding,
    // don't resend" from "brand new, propose it" in O(1), and "no longer in
    // the brain's fresh output, withdraw it" by set difference.
    std::unordered_map<std::string, net::SuggestionId> fingerprintToId_;

    std::optional<std::chrono::steady_clock::time_point> lastChangeAt_;
    bool reconciledSinceLastChange_ = true; // no pending work until a change actually lands.

    std::deque<std::chrono::steady_clock::time_point> recentSends_; // sliding-window rate limit.
};

// Random 64-bit id, same generation scheme (and same "never 0" rule --
// AgentId 0 is net::kServerAgentId, reserved) as
// editor::generate_random_agent_id() (editor/network_bridge.cpp) -- kept as
// its own free function here rather than in net/ for the same reason that
// one lives in editor/, not net/: it's a CALLER's concern (net::Client
// itself never mints ids, only accepts one at construction).
[[nodiscard]] crdt::AgentId generateAgentId();

} // namespace agent
