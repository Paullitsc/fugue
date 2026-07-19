#pragma once

// Client transport: connects to a RelayServer, runs the sync handshake,
// and ferries live ops in both directions -- with reconnect + exponential
// backoff for offline-first operation. See plans/phase-3-network.md 3.3.
//
// Threading model (mirrors the server's strand discipline, adapted for a
// single connection): Client owns a background thread running its own
// asio::io_context ("the io thread"). The editor code that owns
// crdt::Document/OpBuffer lives on a separate thread ("the UI thread") --
// Document must NEVER be touched from the io thread, so Client's design is
// strictly message-passing:
//   * Inbound (io thread -> UI thread): every callback in `Callbacks`, and
//     every state change, is delivered by calling the `postToUi` function
//     supplied at construction. In the real editor this is
//     `ftxui::ScreenInteractive::Post` (+ `PostEvent(Event::Custom)` to
//     force a redraw) -- see editor/network_bridge.cpp. Deliberately NOT
//     hardcoded to FTXUI here: net/ has no UI-framework dependency, and
//     tests (net/loopback_test.cpp, net/partition_test.cpp) supply a tiny
//     manually-drained queue instead, so they can exercise the real
//     Client/RelayServer over real sockets without a running FTXUI loop.
//   * Outbound (UI thread -> io thread): every public send*/ method here
//     internally does `asio::post(ioCtx_, ...)` before touching any
//     socket/channel state, regardless of which thread calls it.
// There is no shared mutable state read directly across the two threads;
// everything is handed off as a value through one of the two mechanisms
// above.

#include "awareness.h"
#include "protocol.h"
#include "suggestion.h"

#include <asio/awaitable.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/steady_timer.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace net {

enum class ConnState : std::uint8_t { Offline, Connecting, Syncing, Online };

[[nodiscard]] std::string_view toString(ConnState state);

class Client {
public:
    struct Callbacks {
        // One or more remote ops arrived (a live Update, or a SyncStep2
        // catch-up batch after (re)connecting) and should be applied, in
        // order, via the local OpBuffer. Invoked on the UI thread.
        std::function<void(const std::vector<crdt::Op>&)> onRemoteOps;

        // The client must send ITS OWN state vector to the server --
        // happens once, right after the handshake completes (the client
        // always initiates sync per the wire protocol). Invoked on the UI
        // thread; the returned StateVector is sent as our SyncStep1.
        std::function<crdt::StateVector()> onNeedStateVector;

        // The server just sent ITS state vector (its own SyncStep1,
        // arriving right after ours) -- diff the local Document against
        // it. Invoked on the UI thread; the returned ops are sent as our
        // SyncStep2 (this is how offline local edits reach the server).
        std::function<std::vector<crdt::Op>(const crdt::StateVector&)> onNeedDiff;

        // Connection state changed. Invoked on the UI thread.
        std::function<void(ConnState, std::string)> onStateChange;

        // Phase 4: one or more awareness entries arrived (a live update, or
        // the server's synthesized `state=null` on a peer's disconnect --
        // see docs/WIRE_FORMAT.md). Invoked on the UI thread. This Client
        // does NOT merge/deduplicate/timeout entries itself (that's
        // AwarenessTable's job, awareness.h) -- it just delivers whatever
        // arrived, verbatim, same "dumb transport" role sendOp/onRemoteOps
        // play for Sync.
        std::function<void(const std::vector<AwarenessEntry>&)> onAwareness;

        // Phase 4: the server's Welcome arrived -- delivers the
        // presence colorIndex it assigned us (see protocol.h's
        // Welcome::colorIndex) and its free-form roomInfo string, both
        // useful for status-bar display / building this client's own
        // outgoing AwarenessState. Invoked on the UI thread once per
        // (re)connection, before onStateChange(Online, ...).
        std::function<void(std::uint8_t colorIndex, std::string roomInfo)> onWelcome;

        // Phase 5: a Suggestion-protocol message (Propose/Withdraw/Resolved)
        // arrived -- delivered verbatim, same "dumb transport" role
        // onAwareness/onRemoteOps play for their own message types. This
        // Client does not track suggestion lifecycle itself (that is
        // net::SuggestionTable's job, suggestion.h); callers feed whatever
        // arrives into their own table. Invoked on the UI thread.
        std::function<void(const SuggestionMessage&)> onSuggestion;
    };

    // Safe to call from any thread; must eventually invoke the given
    // closure on whatever thread owns Document (the "UI thread"). See the
    // file-level comment above for what the real editor and tests each
    // supply here.
    using UiPoster = std::function<void(std::function<void()>)>;

    // `agentId` is fixed for this Client's whole lifetime, chosen by the
    // caller BEFORE construction (see protocol.h's Hello doc comment for
    // why -- Document's agent id must exist before any network I/O).
    Client(UiPoster postToUi, crdt::AgentId agentId, Callbacks callbacks);
    ~Client();

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Starts the background io thread and the connect/reconnect loop.
    // Call once. Safe to call even if the server isn't reachable yet --
    // the reconnect loop just keeps retrying with backoff.
    void start(std::string host, std::uint16_t port, std::string docName, std::string clientName);

    // Stops the reconnect loop, closes any live connection's socket (a
    // REAL close -- the server sees a genuine EOF, not just this process
    // losing interest), and joins the io thread. Safe to call multiple
    // times / call from the destructor implicitly (called there if not
    // already stopped).
    void stop();

    // Best-effort: enqueues `op` for transmission if currently connected;
    // silently dropped (never blocks the caller) if offline or if the
    // outbound queue is momentarily full. This is NOT the delivery
    // guarantee -- the local Document already has `op` applied/logged
    // before this is ever called, and diffSince()-based catch-up sync on
    // the next (re)connect is what actually guarantees the peer
    // eventually receives it. Safe to call from the UI thread (the only
    // thread that should call it).
    void sendOp(crdt::Op op);

    // Phase 4: sets/replaces this client's own local awareness state (name,
    // color, cursor) and broadcasts it -- subject to rate-limiting:
    // coalesced to at most one send per kAwarenessMinSendInterval (calls
    // arriving faster than that replace whatever's pending rather than
    // queueing; only the LATEST state as of when the interval elapses is
    // ever actually sent -- "coalesce, don't queue" per the phase's own
    // pitfalls list). Also re-armed as the value re-broadcast by the
    // kAwarenessHeartbeatInterval heartbeat while unchanged, so a peer's
    // 30s timeout sweep never fires just because we're idle (not typing or
    // moving the cursor), not disconnected. Best-effort / silently dropped
    // while offline, same policy as sendOp. Safe to call from the UI
    // thread (the only thread that should call it) on every local
    // cursor/selection change, however often -- the rate limiting above is
    // exactly what makes that safe against a fast typist flooding the
    // room.
    void sendAwareness(AwarenessState state);

    // Phase 5: best-effort send of one Suggestion-protocol message
    // (Propose/Withdraw/Resolved) -- same "logged locally first, wire
    // delivery is best-effort" policy as sendOp/sendAwareness. Unlike Sync,
    // there is no diffSince()-based catch-up for a dropped Suggestion frame
    // (suggestions are ephemeral, not CRDT state -- see net/suggestion.h);
    // a Propose lost to a momentarily-full/offline connection simply never
    // reaches that peer, mirroring Awareness's own accepted trade-off. Safe
    // to call from the UI thread (the only thread that should call it).
    void sendSuggestion(SuggestionMessage msg);

    // Lock-free snapshot of the current connection state -- a convenience
    // for code (e.g. tests) that wants to poll rather than wire up
    // Callbacks::onStateChange.
    [[nodiscard]] ConnState state() const {
        return state_.load(std::memory_order_relaxed);
    }

private:
    struct Connection; // io-thread-exclusive: socket + outbound channel.

    asio::awaitable<void> connectionLoop();
    asio::awaitable<void> runOneConnection(asio::ip::tcp::socket socket);
    asio::awaitable<void> writerLoop(std::shared_ptr<Connection> conn);

    void setState(ConnState state, std::string detail);
    void enqueueFrame(TopType type, std::vector<std::byte> topBody);

    // io-thread-only (see below): sends `localAwarenessState_` NOW if at
    // least kAwarenessMinSendInterval has passed since the last send;
    // otherwise (re)arms `awarenessCoalesceTimer_` for the remaining wait,
    // superseding whatever it was already waiting to fire (asio's
    // expires_at on an already-armed timer cancels the previous wait) --
    // this IS the coalescing: only the most recent call's target time and
    // (via localAwarenessState_, read fresh when the timer fires) most
    // recent state ever actually gets sent. Called both from
    // sendAwareness() and from the heartbeat timer.
    void maybeSendAwarenessNow();
    // io-thread-only: unconditionally encodes+enqueues
    // `*localAwarenessState_` (a no-op if unset), bumping the local
    // monotonic clock and recording the send time. The one place that
    // actually puts an Awareness frame on the wire.
    void flushAwarenessNow();
    // io-thread-only: re-arms itself every kAwarenessHeartbeatInterval,
    // calling maybeSendAwarenessNow() each tick. Started once, from
    // connectionLoop(), and keeps running across reconnects/backoff waits
    // (enqueueFrame's "not connected right now" no-op makes this safe
    // while offline, same as sendOp).
    void armAwarenessHeartbeat();

    UiPoster postToUi_;
    crdt::AgentId agentId_;
    Callbacks callbacks_;

    std::string host_;
    std::uint16_t port_ = 0;
    std::string docName_;
    std::string clientName_;

    asio::io_context ioCtx_;
    asio::steady_timer awarenessHeartbeatTimer_{ioCtx_};
    std::thread ioThread_;
    bool started_ = false;

    // Written and read only by code running ON the io thread (either
    // directly inside a coroutine, or inside an asio::post()-scheduled
    // closure) -- see the file-level threading comment above.
    std::shared_ptr<Connection> currentConnection_;
    std::optional<asio::steady_timer> backoffTimer_; // live only during a reconnect backoff wait.

    // Also io-thread-only, same discipline as currentConnection_/
    // backoffTimer_ above -- see maybeSendAwarenessNow()/
    // flushAwarenessNow()'s doc comments.
    std::optional<AwarenessState> localAwarenessState_;
    std::uint64_t awarenessClock_ = 0;
    std::optional<std::chrono::steady_clock::time_point> lastAwarenessSendAt_;
    std::optional<asio::steady_timer> awarenessCoalesceTimer_; // live only while a send is pending.

    std::atomic<ConnState> state_{ConnState::Offline};
};

} // namespace net
