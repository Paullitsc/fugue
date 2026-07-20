#include "runner.h"

#include <cstdio>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <utility>

namespace agent {

// A trivial thread-safe closure queue, structurally identical to
// net::test::ManualUiQueue (net/test_support.h) but living here as
// AgentRunner's own private implementation detail rather than a test-only
// helper: net::Client's io thread pushes onto it via the UiPoster this
// class supplies at construction, and whatever thread calls drain() (the
// real binary's poll loop, or a test) runs everything queued so far,
// synchronously.
struct AgentRunner::UiQueue {
    net::Client::UiPoster poster() {
        return [this](std::function<void()> fn) {
            std::lock_guard<std::mutex> lock(mutex);
            queue.push_back(std::move(fn));
        };
    }

    void drainOnce() {
        std::deque<std::function<void()>> local;
        {
            std::lock_guard<std::mutex> lock(mutex);
            std::swap(local, queue);
        }
        for (auto& fn : local)
            fn();
    }

    std::mutex mutex;
    std::deque<std::function<void()>> queue;
};

namespace {

// A stable string key for "this exact edit" -- two anchors plus the
// replacement text. Anchors are CRDT Ids (or END), stable across unrelated
// concurrent edits (see net/suggestion.h's own doc comment on why anchors
// don't shift), so this fingerprint only changes when the actual proposed
// edit itself changes, which is exactly the "is this still the same
// suggestion" question reconcileProposals() needs answered.
std::string fingerprintOf(const std::optional<crdt::Id>& anchorStart,
                          const std::optional<crdt::Id>& anchorEnd,
                          const std::string& replacement) {
    auto appendId = [](std::string& out, const std::optional<crdt::Id>& id) {
        if (!id) {
            out += "END";
            return;
        }
        out += std::to_string(id->agent);
        out += ':';
        out += std::to_string(id->seq);
    };
    std::string key;
    appendId(key, anchorStart);
    key += '|';
    appendId(key, anchorEnd);
    key += '|';
    key += replacement;
    return key;
}

} // namespace

crdt::AgentId generateAgentId() {
    std::random_device rd;
    std::mt19937_64 rng(rd());
    std::uniform_int_distribution<crdt::AgentId> dist(1, std::numeric_limits<crdt::AgentId>::max());
    return dist(rng); // never 0 -- reserved for the server's headless replica.
}

AgentRunner::AgentRunner(IBrain& brain, crdt::AgentId agentId, RunnerConfig config)
    : brain_(brain), config_(std::move(config)), doc_(agentId), buf_(doc_),
      uiQueue_(std::make_unique<UiQueue>()), idRng_(std::random_device{}()) {
    net::Client::Callbacks callbacks;
    callbacks.onRemoteOps = [this](const std::vector<crdt::Op>& ops) {
        for (const crdt::Op& op : ops)
            buf_.apply(op);
        if (!ops.empty())
            onRemoteOpsApplied();
    };
    callbacks.onNeedStateVector = [this] { return doc_.stateVector(); };
    callbacks.onNeedDiff = [this](const crdt::StateVector& sv) { return doc_.diffSince(sv); };
    callbacks.onStateChange = [](net::ConnState state, std::string detail) {
        std::fprintf(stderr,
                     "[agent] %s%s%s\n",
                     std::string(net::toString(state)).c_str(),
                     detail.empty() ? "" : ": ",
                     detail.c_str());
    };
    // The agent doesn't render anything, so it has no need to track OTHER
    // peers' awareness/suggestion state -- onAwareness/onSuggestion are left
    // unset (a no-op default, same as every other optional Callbacks field).
    // onWelcome IS wired: the server-assigned colorIndex is needed to build
    // our own OUTGOING AwarenessState (see broadcastPresence()), and this is
    // also the first point at which broadcasting our own presence makes
    // sense (right after the join handshake, before any reconciliation).
    callbacks.onWelcome = [this](std::uint8_t colorIndex, std::string /*roomInfo*/) {
        colorIndex_ = colorIndex;
        broadcastPresence();
    };

    client_ = std::make_unique<net::Client>(uiQueue_->poster(), agentId, std::move(callbacks));
}

AgentRunner::~AgentRunner() = default;

void AgentRunner::connect(std::string host, std::uint16_t port, std::string docName) {
    client_->start(std::move(host), port, std::move(docName), config_.clientName);
}

void AgentRunner::disconnect() {
    client_->stop();
}

void AgentRunner::drain() {
    uiQueue_->drainOnce();
}

net::ConnState AgentRunner::state() const {
    return client_->state();
}

std::string AgentRunner::documentText() const {
    return doc_.text();
}

void AgentRunner::onRemoteOpsApplied() {
    lastChangeAt_ = std::chrono::steady_clock::now();
    reconciledSinceLastChange_ = false;
}

void AgentRunner::maybeRepropose() {
    if (!lastChangeAt_ || reconciledSinceLastChange_)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (now - *lastChangeAt_ < config_.debounceInterval)
        return;
    reconcileProposals();
    reconciledSinceLastChange_ = true;
}

bool AgentRunner::underRateLimit(std::chrono::steady_clock::time_point now) {
    while (!recentSends_.empty() && now - recentSends_.front() > std::chrono::minutes(1))
        recentSends_.pop_front();
    return recentSends_.size() < config_.maxProposalsPerMinute;
}

net::SuggestionId AgentRunner::generateSuggestionId() {
    std::uniform_int_distribution<net::SuggestionId> dist(
        1, std::numeric_limits<net::SuggestionId>::max());
    return dist(idRng_);
}

net::SuggestionId AgentRunner::sendProposal(const Proposal& p) {
    const net::SuggestionId id = generateSuggestionId();
    const net::Propose msg{
        .suggestionId = id,
        .agentClientId = doc_.agent(),
        .anchorStart = p.anchorStart,
        .anchorEnd = p.anchorEnd,
        .originalText = p.originalText,
        .replacement = p.replacement,
        .rationale = p.rationale,
    };
    outstanding_.receive(net::SuggestionMessage{msg});
    client_->sendSuggestion(net::SuggestionMessage{msg});
    recentSends_.push_back(std::chrono::steady_clock::now());
    return id;
}

void AgentRunner::withdraw(net::SuggestionId id) {
    const net::Withdraw msg{.suggestionId = id, .agentClientId = doc_.agent()};
    outstanding_.receive(net::SuggestionMessage{msg});
    client_->sendSuggestion(net::SuggestionMessage{msg});
}

void AgentRunner::reconcileProposals() {
    const std::vector<crdt::Item>& items = doc_.items();
    const DocView view{.text = doc_.text(), .items = &items};
    const std::vector<Proposal> fresh = brain_.propose(view);

    // Build the fresh fingerprint set once so both directions of the
    // reconciliation (withdraw-what's-gone, propose-what's-new) are O(1)
    // lookups rather than O(n^2) pairwise comparisons.
    std::unordered_map<std::string, const Proposal*> freshByFingerprint;
    freshByFingerprint.reserve(fresh.size());
    for (const Proposal& p : fresh)
        freshByFingerprint.emplace(fingerprintOf(p.anchorStart, p.anchorEnd, p.replacement), &p);

    // Withdraw anything WE previously proposed that the brain no longer
    // flags -- the fixed-or-superseded case plans/phase-5-ai-agent.md 5.1
    // calls "withdraw/refresh proposals when the underlying text changes".
    // Collect ids to withdraw first: withdraw() mutates fingerprintToId_ (as
    // a side effect via outstanding_ bookkeeping below), so mutating the map
    // while iterating it directly would be unsafe.
    std::vector<net::SuggestionId> toWithdraw;
    std::vector<std::string> toForget;
    for (const auto& [fingerprint, id] : fingerprintToId_) {
        if (!freshByFingerprint.contains(fingerprint)) {
            toWithdraw.push_back(id);
            toForget.push_back(fingerprint);
        }
    }
    for (net::SuggestionId id : toWithdraw)
        withdraw(id);
    for (const std::string& fingerprint : toForget)
        fingerprintToId_.erase(fingerprint);

    // Propose anything new, subject to the per-minute rate cap. A known,
    // deliberate simplification: a proposal held back by the cap is NOT
    // retried on a background timer -- it is only reconsidered the next
    // time a genuine document change triggers reconcileProposals() again
    // (maybeRepropose() only re-invokes this once per change, see
    // reconciledSinceLastChange_). In practice this means a burst large
    // enough to hit the cap in a quiet room waits for the NEXT edit before
    // the rest of the burst's proposals go out, rather than trickling out
    // on their own -- an acceptable trade-off for a cap whose purpose is
    // bounding worst-case chattiness, not guaranteeing eventual delivery of
    // every capped proposal on a fixed schedule.
    const auto now = std::chrono::steady_clock::now();
    for (const auto& [fingerprint, proposalPtr] : freshByFingerprint) {
        if (fingerprintToId_.contains(fingerprint))
            continue; // already outstanding -- nothing to do.
        if (!underRateLimit(now))
            break; // over budget this minute; try again on a future cycle.
        const net::SuggestionId id = sendProposal(*proposalPtr);
        fingerprintToId_.emplace(fingerprint, id);
    }

    broadcastPresence(); // cursor "parks" at wherever this cycle left us looking.
}

void AgentRunner::broadcastPresence() {
    std::optional<crdt::Id> anchor; // nullopt/END if we have nothing outstanding right now.
    if (!outstanding_.order().empty()) {
        const net::SuggestionId firstId = outstanding_.order().front();
        anchor = outstanding_.active().at(firstId).anchorStart;
    }
    client_->sendAwareness(net::AwarenessState{
        .name = config_.clientName,
        .colorIndex = colorIndex_,
        .cursor = {.anchor = anchor, .head = anchor},
    });
}

} // namespace agent
