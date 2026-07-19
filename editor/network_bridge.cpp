#include "network_bridge.h"

#include "anchor.h"

#include <chrono>
#include <ftxui/component/event.hpp>
#include <limits>
#include <random>
#include <utility>

namespace editor {

crdt::AgentId generate_random_agent_id() {
    std::random_device rd;
    std::mt19937_64 rng(rd());
    std::uniform_int_distribution<crdt::AgentId> dist(1, std::numeric_limits<crdt::AgentId>::max());
    return dist(rng); // never 0 -- reserved for the server's headless replica.
}

NetworkBridge::NetworkBridge(CrdtText& crdtText,
                             EditorState& state,
                             ftxui::ScreenInteractive& screen)
    : crdtText_(crdtText), state_(state), screen_(screen) {
    net::Client::Callbacks callbacks;

    callbacks.onRemoteOps = [this](const std::vector<crdt::Op>& ops) {
        bool changed = false;
        for (const crdt::Op& op : ops) {
            std::optional<RemoteEditDelta> delta = crdtText_.applyRemote(op);
            if (delta.has_value()) {
                state_.note_external_edit(delta->pos, delta->removedLen, delta->insertedLen);
                changed = true;
            }
        }
        // Phase 4: see on_document_changed's doc comment -- main.cpp's
        // handler re-derives exactly what to persist via diffSince(),
        // rather than this passing `ops` through directly, since a single
        // op landing here can transitively drain a larger backlog via
        // CrdtText's OpBuffer (see CrdtText::applyRemote's own doc
        // comment) than just the ones in this specific callback.
        if (changed && on_document_changed) {
            on_document_changed();
        }
    };
    callbacks.onNeedStateVector = [this] { return crdtText_.document().stateVector(); };
    callbacks.onNeedDiff = [this](const crdt::StateVector& sv) {
        return crdtText_.document().diffSince(sv);
    };
    callbacks.onStateChange = [this](net::ConnState connState, std::string detail) {
        std::string message(net::toString(connState));
        if (!detail.empty()) {
            message += ": " + detail;
        }
        state_.set_connection_status(message);
    };
    // Phase 4: merge into our AwarenessTable (LWW-by-clock, timeout-swept
    // on render -- see editor_component.cpp) -- never touches
    // crdtText_/Document, matching net::Client's own boundary.
    callbacks.onAwareness = [this](const std::vector<net::AwarenessEntry>& entries) {
        awareness_.receive(entries, std::chrono::steady_clock::now());
    };
    callbacks.onWelcome = [this](std::uint8_t colorIndex, std::string /*roomInfo*/) {
        colorIndex_ = colorIndex;
    };
    // Phase 5: merge into our SuggestionTable -- never touches
    // crdtText_/Document (see net/suggestion.h's own boundary note), same
    // structural separation as onAwareness above.
    callbacks.onSuggestion = [this](const net::SuggestionMessage& msg) {
        suggestions_.receive(msg);
    };

    net::Client::UiPoster poster = [this](std::function<void()> fn) {
        screen_.Post(std::move(fn));
        // Forces a redraw pass: Post() alone only queues the closure, but
        // FTXUI's render loop otherwise only wakes on new
        // input/tasks/events -- this is the same idiom FTXUI's own
        // "clock" example uses for background-thread-driven UI updates.
        screen_.PostEvent(ftxui::Event::Custom);
    };

    client_ = std::make_unique<net::Client>(
        std::move(poster), crdtText_.document().agent(), std::move(callbacks));
}

NetworkBridge::~NetworkBridge() = default; // net::Client's own destructor stops it cleanly.

void NetworkBridge::connect(std::string host,
                            std::uint16_t port,
                            std::string docName,
                            std::string clientName) {
    clientName_ = clientName; // kept for building our own AwarenessState.
    client_->start(std::move(host), port, std::move(docName), std::move(clientName));
}

void NetworkBridge::flush_local_edits() {
    for (crdt::Op& op : crdtText_.drainLocalOps()) {
        client_->sendOp(std::move(op));
    }
}

void NetworkBridge::note_local_cursor_moved() {
    const std::optional<crdt::Id> anchor =
        crdt::visibleIndexToAnchor(crdtText_.document().items(), state_.cursor());
    client_->sendAwareness(net::AwarenessState{
        .name = clientName_,
        .colorIndex = colorIndex_,
        .cursor = {.anchor = anchor, .head = anchor},
    });
}

bool NetworkBridge::accept_suggestion(net::SuggestionId id) {
    const auto it = suggestions_.active().find(id);
    if (it == suggestions_.active().end()) {
        return false; // already gone (withdrawn/resolved elsewhere) -- nothing to do.
    }
    const net::Propose proposal = it->second; // copy -- suggestions_.receive() below erases it.

    const net::StaleCheck check = net::checkSuggestionStale(crdtText_.document().items(),
                                                            proposal.anchorStart,
                                                            proposal.anchorEnd,
                                                            proposal.originalText);

    if (check.stale) {
        const net::SuggestionMessage msg{
            net::Resolved{.suggestionId = id, .outcome = net::ResolvedOutcome::Rejected}};
        // Applied locally too -- the relay excludes the sender from its own
        // broadcast (see net/test_support.h's resolveSuggestionLocally doc
        // comment for the full rationale), so without this OUR OWN
        // suggestions_ would never learn this suggestion was just resolved.
        suggestions_.receive(msg);
        client_->sendSuggestion(msg);
        return false;
    }

    // NEVER the agent's own process -- this Document belongs to the human
    // accepting the suggestion (plans/phase-5-ai-agent.md's #1 pitfall).
    // Uses CrdtText's arbitrary-position insert/erase (not
    // EditorState::insert_text/backspace, which are cursor-relative) since
    // the suggestion's range is wherever it is, not necessarily at the
    // cursor.
    const std::size_t pos = check.range.startIndex;
    const std::size_t removedLen = check.range.endIndex - check.range.startIndex;
    if (removedLen > 0) {
        crdtText_.erase(pos, removedLen);
    }
    if (!proposal.replacement.empty()) {
        crdtText_.insert(pos, proposal.replacement);
    }
    // This edit lands wherever the suggestion's range was, not at the local
    // cursor -- the same cursor-pinning treatment a REMOTE edit gets (see
    // onRemoteOps above), not the cursor-relative treatment a real
    // keystroke gets from EditorState::insert_text/backspace.
    state_.note_external_edit(pos, removedLen, proposal.replacement.size());

    const net::SuggestionMessage msg{
        net::Resolved{.suggestionId = id, .outcome = net::ResolvedOutcome::Accepted}};
    suggestions_.receive(msg);
    client_->sendSuggestion(msg);
    return true;
}

void NetworkBridge::reject_suggestion(net::SuggestionId id) {
    if (!suggestions_.active().contains(id)) {
        return; // already gone -- nothing to resolve.
    }
    const net::SuggestionMessage msg{
        net::Resolved{.suggestionId = id, .outcome = net::ResolvedOutcome::Rejected}};
    suggestions_.receive(msg);
    client_->sendSuggestion(msg);
}

} // namespace editor
