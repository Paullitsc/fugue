#pragma once

// The one place editor/ and net/ actually touch each other: wires a
// net::Client to a CrdtText + EditorState pair, translating between
// Client's message-passing callbacks (io-thread-safe, never touches
// Document itself) and the concrete CRDT/editor types that DO live on the
// UI thread. See plans/phase-3-network.md section 3.4 and
// net/client.h's file-level threading comment for the contract this
// relies on.

#include "awareness.h"
#include "client.h"
#include "crdt_text.h"
#include "editor_state.h"
#include "suggestion.h"

#include <cstdint>
#include <ftxui/component/screen_interactive.hpp>
#include <functional>
#include <memory>
#include <string>

namespace editor {

// Generates a random 64-bit agent id (never 0 -- reserved for the relay
// server's own headless replica, see net/relay_server.h::kServerAgentId).
// Called once, before any networking happens, so a CrdtText/Document can
// exist and be fully editable in standalone/offline mode with no server
// ever reachable -- see net/protocol.h's Hello doc comment for the full
// rationale (the server assigning an id, per a literal reading of the
// phase plan, is incompatible with offline-first startup since Document's
// agent id is fixed at construction, before any handshake could occur).
[[nodiscard]] crdt::AgentId generate_random_agent_id();

class NetworkBridge {
public:
    // `crdtText` and `state` must outlive this bridge -- both are owned by
    // main.cpp for the process's lifetime, same as `screen`, which
    // supplies the UI-thread posting mechanism net::Client needs.
    NetworkBridge(CrdtText& crdtText, EditorState& state, ftxui::ScreenInteractive& screen);
    ~NetworkBridge();

    NetworkBridge(const NetworkBridge&) = delete;
    NetworkBridge& operator=(const NetworkBridge&) = delete;

    void connect(std::string host, std::uint16_t port, std::string docName, std::string clientName);

    // Call after every EditorState mutation caused by a local keystroke
    // (insert_text/backspace/delete_forward/...): drains whatever ops
    // that mutation produced from CrdtText and sends them out. Cheap
    // no-op if nothing was produced; harmless (and still just queues
    // best-effort, per net::Client::sendOp) if not currently connected --
    // offline edits aren't lost, diffSince() on the next (re)connect is
    // what actually delivers them, per the phase's offline-first design.
    void flush_local_edits();

    // Phase 4: call after ANY action that moves the local cursor (typing,
    // arrow keys, Home/End, page up/down -- editor_component.cpp calls
    // this from a dedicated on_cursor_move hook, separate from
    // on_local_edit above, since a cursor move alone produces no CRDT
    // ops). Resolves the CURRENT cursor position to a CRDT anchor
    // (crdt::visibleIndexToAnchor) and broadcasts it via
    // net::Client::sendAwareness -- which itself rate-limits/coalesces,
    // so it's safe to call this on every single cursor-moving keystroke.
    void note_local_cursor_moved();

    // Live remote presence, merged via AwarenessTable's LWW/timeout rules
    // as net::Client::Callbacks::onAwareness delivers frames -- read
    // fresh every render (editor_component.cpp), never cached across
    // frames.
    [[nodiscard]] const net::AwarenessTable& awareness() const {
        return awareness_;
    }

    // This client's own clientId (== its CRDT agent id -- the awareness
    // schema and Hello/Welcome share one identity space, see
    // net/awareness.h) -- lets the renderer skip drawing our own cursor a
    // second time from the awareness table.
    [[nodiscard]] crdt::AgentId selfClientId() const {
        return crdtText_.document().agent();
    }

    // Phase 4 persistence hook: if set (before connect()), called every
    // time a REMOTE op actually changed the document's visible content
    // (i.e. applyRemote didn't just stash it behind a still-missing causal
    // dependency). main.cpp wires this to persist remote-origin ops the
    // same way it persists local ones via flush_local_edits() -- there's
    // no equivalent "drain" for remote ops (they go through CrdtText's
    // OpBuffer, not the pendingLocalOps_ local-op log), so main.cpp's
    // handler is expected to capture what changed via
    // crdtText.document().diffSince(<state vector as of the last
    // persist>) rather than this callback carrying the ops directly.
    std::function<void()> on_document_changed;

    // Phase 5: active (Proposed, not yet Withdrawn/Resolved) AI-participant
    // suggestions, merged as net::Client::Callbacks::onSuggestion delivers
    // frames -- read fresh every render (editor_component.cpp), never
    // touches crdtText_/Document itself (see net/suggestion.h's own
    // boundary note), same structural separation awareness_ already has.
    [[nodiscard]] const net::SuggestionTable& suggestions() const {
        return suggestions_;
    }

    // Attempts to accept `id`: resolves anchors against THIS client's
    // CURRENT Document (net::checkSuggestionStale) and, if the live text in
    // the resolved range still matches what was proposed, applies
    // crdtText_.erase(range)+crdtText_.insert(range, replacement) on THIS
    // client's own Document -- the agent's own process NEVER applies the
    // edit, see plans/phase-5-ai-agent.md's #1 pitfall -- and adjusts the
    // local cursor via EditorState::note_external_edit (this edit lands
    // wherever the suggestion's range was, not necessarily at the cursor,
    // so it needs the same cursor-pinning treatment a remote edit gets, not
    // the cursor-relative treatment EditorState::insert_text/backspace
    // give a real keystroke). Broadcasts Resolved{Accepted} either way it
    // resolves -- unless `id` isn't currently active, which is a complete
    // no-op (nothing to resolve, nothing to broadcast).
    //
    // If the range has drifted since the proposal (net::checkSuggestionStale
    // says stale), applies nothing and broadcasts Resolved{Rejected}
    // instead ("reject-with-stale" -- plans/phase-5-ai-agent.md 5.2's
    // explicitly-required race).
    //
    // Returns true iff the Document was actually mutated -- the caller
    // (editor_component.cpp) must then treat this exactly like any other
    // local edit: call the SAME on_local_edit hook a keystroke would (flush
    // + persist). Returns false for both the stale and unknown-id cases
    // (nothing to flush in either).
    bool accept_suggestion(net::SuggestionId id);

    // Rejects `id` outright -- no staleness check (rejection never touches
    // the Document). No-op if `id` isn't currently active.
    void reject_suggestion(net::SuggestionId id);

private:
    CrdtText& crdtText_;
    EditorState& state_;
    ftxui::ScreenInteractive& screen_;
    std::unique_ptr<net::Client> client_;
    net::AwarenessTable awareness_;
    std::uint8_t colorIndex_ = 0; // server-assigned (Welcome::colorIndex); 0 until then.
    std::string clientName_;      // set in connect(); used to build our own AwarenessState.
    net::SuggestionTable suggestions_;
};

} // namespace editor
