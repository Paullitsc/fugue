#pragma once

// The one place editor/ and net/ actually touch each other: wires a
// net::Client to a CrdtText + EditorState pair, translating between
// Client's message-passing callbacks (io-thread-safe, never touches
// Document itself) and the concrete CRDT/editor types that DO live on the
// UI thread. See plans/phase-3-network.md section 3.4 and
// net/client.h's file-level threading comment for the contract this
// relies on.

#include "crdt_text.h"
#include "editor_state.h"

#include "client.h"

#include <cstdint>
#include <ftxui/component/screen_interactive.hpp>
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

private:
    CrdtText& crdtText_;
    EditorState& state_;
    ftxui::ScreenInteractive& screen_;
    std::unique_ptr<net::Client> client_;
};

} // namespace editor
