#include "network_bridge.h"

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
        for (const crdt::Op& op : ops) {
            std::optional<RemoteEditDelta> delta = crdtText_.applyRemote(op);
            if (delta.has_value()) {
                state_.note_external_edit(delta->pos, delta->removedLen, delta->insertedLen);
            }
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
    client_->start(std::move(host), port, std::move(docName), std::move(clientName));
}

void NetworkBridge::flush_local_edits() {
    for (crdt::Op& op : crdtText_.drainLocalOps()) {
        client_->sendOp(std::move(op));
    }
}

} // namespace editor
