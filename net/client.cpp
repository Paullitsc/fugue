#include "client.h"

#include "framing.h"

#include <asio/co_spawn.hpp>
#include <asio/connect.hpp>
#include <asio/detached.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <cstdio>
#include <random>

using asio::awaitable;
using asio::co_spawn;
using asio::use_awaitable;
using asio::ip::tcp;

namespace net {

namespace {
constexpr std::size_t kClientOutboxCapacity = 1024;
constexpr double kInitialBackoffSeconds = 0.5;
constexpr double kMaxBackoffSeconds = 30.0;
} // namespace

std::string_view toString(ConnState state) {
    switch (state) {
    case ConnState::Offline:
        return "offline";
    case ConnState::Connecting:
        return "connecting";
    case ConnState::Syncing:
        return "syncing";
    case ConnState::Online:
        return "online";
    }
    return "unknown";
}

struct Client::Connection {
    explicit Connection(tcp::socket sock, asio::any_io_executor channelEx)
        : socket(std::move(sock)), outbox(channelEx, kClientOutboxCapacity) {}

    tcp::socket socket;
    asio::experimental::concurrent_channel<void(std::error_code, std::vector<std::byte>)> outbox;
};

Client::Client(UiPoster postToUi, crdt::AgentId agentId, Callbacks callbacks)
    : postToUi_(std::move(postToUi)), agentId_(agentId), callbacks_(std::move(callbacks)) {}

Client::~Client() {
    stop();
}

void Client::start(std::string host,
                   std::uint16_t port,
                   std::string docName,
                   std::string clientName) {
    if (started_)
        return;
    started_ = true;
    host_ = std::move(host);
    port_ = port;
    docName_ = std::move(docName);
    clientName_ = std::move(clientName);

    ioThread_ = std::thread([this] {
        auto workGuard = asio::make_work_guard(ioCtx_);
        co_spawn(ioCtx_, connectionLoop(), asio::detached);
        ioCtx_.run();
    });
}

void Client::stop() {
    if (!started_)
        return;
    started_ = false;

    // Wake up whatever the io thread is currently blocked on so
    // connectionLoop() notices `started_` went false promptly, AND
    // actually close the live socket (if any) as a real TCP close -- NOT
    // ioCtx_.stop(), which would abandon a suspended coroutine wherever it
    // happens to be (e.g. blocked in readFrame()) without ever resuming
    // it, silently skipping this exact cleanup and leaving the socket open
    // at the OS level (the peer/server would see nothing at all, not even
    // an EOF, until the process eventually exits). Posting this and
    // letting the coroutine chain unwind itself on its own executor is
    // what makes the close (and the server-visible EOF) actually happen.
    asio::post(ioCtx_, [this] {
        if (currentConnection_) {
            currentConnection_->outbox.close();
            std::error_code ec;
            currentConnection_->socket.close(ec);
        }
        if (backoffTimer_)
            backoffTimer_->cancel();
    });

    if (ioThread_.joinable())
        ioThread_.join();

    // io_context supports being run() again after stop() as long as
    // restart() is called first -- connectionLoop() itself calls
    // ioCtx_.stop() right before returning (see below), which is what
    // actually lets ioCtx_.run() (and therefore the io thread) return.
    ioCtx_.restart();
}

void Client::setState(ConnState newState, std::string detail) {
    state_.store(newState, std::memory_order_relaxed);
    postToUi_([this, newState, detail = std::move(detail)]() mutable {
        if (callbacks_.onStateChange)
            callbacks_.onStateChange(newState, std::move(detail));
    });
}

void Client::enqueueFrame(TopType type, std::vector<std::byte> topBody) {
    asio::post(ioCtx_, [this, type, topBody = std::move(topBody)]() mutable {
        if (!currentConnection_)
            return; // not connected right now -- diffSince() on next sync covers it.
        currentConnection_->outbox.try_send(std::error_code{}, encodeFrame(type, topBody));
    });
}

void Client::sendOp(crdt::Op op) {
    std::vector<crdt::Op> ops{std::move(op)};
    enqueueFrame(TopType::Sync, encodeSync(SyncMessage{Update{.ops = std::move(ops)}}));
}

awaitable<void> Client::connectionLoop() {
    std::mt19937 rng(std::random_device{}());
    double backoffSeconds = kInitialBackoffSeconds;

    while (started_) {
        setState(ConnState::Connecting, host_ + ":" + std::to_string(port_));
        bool connectedThisAttempt = false;
        try {
            tcp::resolver resolver(ioCtx_);
            auto endpoints =
                co_await resolver.async_resolve(host_, std::to_string(port_), use_awaitable);
            tcp::socket socket(ioCtx_);
            co_await asio::async_connect(socket, endpoints, use_awaitable);
            connectedThisAttempt = true;
            co_await runOneConnection(std::move(socket));
        } catch (const std::exception& e) {
            setState(ConnState::Offline, std::string("connection error: ") + e.what());
        }

        if (!started_)
            break;

        if (connectedThisAttempt) {
            // We got as far as a live connection at some point -- reset
            // backoff so a brief blip doesn't compound into a long wait.
            backoffSeconds = kInitialBackoffSeconds;
        }

        std::uniform_real_distribution<double> jitter(0.0, backoffSeconds * 0.25);
        const double waitSeconds = backoffSeconds + jitter(rng);
        setState(ConnState::Offline,
                 "reconnecting in " + std::to_string(waitSeconds).substr(0, 4) + "s");

        // A member (not a local) so stop() can reach in and cancel() it --
        // see the comment there. Only "live" (has_value()) during this
        // wait; reset right after so stop()'s posted closure doesn't touch
        // a stale/destroyed timer on a later iteration.
        backoffTimer_.emplace(ioCtx_);
        backoffTimer_->expires_after(
            std::chrono::milliseconds(static_cast<long>(waitSeconds * 1000)));
        try {
            co_await backoffTimer_->async_wait(use_awaitable);
        } catch (const std::exception&) {
            backoffTimer_.reset();
            break; // timer cancelled by stop().
        }
        backoffTimer_.reset();
        backoffSeconds = std::min(backoffSeconds * 2.0, kMaxBackoffSeconds);
    }
    setState(ConnState::Offline, "stopped");
    ioCtx_.stop(); // lets ioCtx_.run() (and the io thread) actually return.
}

awaitable<void> Client::writerLoop(std::shared_ptr<Connection> conn) {
    try {
        for (;;) {
            std::vector<std::byte> frame = co_await conn->outbox.async_receive(use_awaitable);
            co_await asio::async_write(conn->socket, asio::buffer(frame), use_awaitable);
        }
    } catch (const std::exception&) {
        std::error_code ec;
        conn->socket.close(ec);
    }
}

awaitable<void> Client::runOneConnection(tcp::socket socket) {
    auto conn = std::make_shared<Connection>(std::move(socket), ioCtx_.get_executor());
    currentConnection_ = conn;

    try {
        co_await writeFrame(conn->socket,
                            TopType::Control,
                            encodeControl(ControlMessage{Hello{
                                .protocolVersion = kProtocolVersion,
                                .docName = docName_,
                                .clientName = clientName_,
                                .agentId = agentId_,
                            }}));

        auto welcomeFrame = co_await readFrame(conn->socket);
        if (!welcomeFrame) {
            setState(ConnState::Offline,
                     std::string("handshake failed: ") +
                         std::string(toString(welcomeFrame.error())));
            currentConnection_.reset();
            co_return;
        }
        auto* control = std::get_if<ControlMessage>(&*welcomeFrame);
        if (!control || !std::holds_alternative<Welcome>(*control)) {
            std::string reason = "server did not welcome us";
            if (control && std::holds_alternative<Reject>(*control))
                reason = "rejected: " + std::get<Reject>(*control).reason;
            setState(ConnState::Offline, reason);
            currentConnection_.reset();
            co_return;
        }

        co_spawn(ioCtx_, writerLoop(conn), asio::detached);
        setState(ConnState::Syncing, "handshake ok, syncing...");

        // Client always initiates sync: send our own state vector first.
        // Needs Document, which only the UI thread may touch -- hop over,
        // get the answer, hop back (enqueueFrame does the hop-back).
        postToUi_([this] {
            crdt::StateVector sv =
                callbacks_.onNeedStateVector ? callbacks_.onNeedStateVector() : crdt::StateVector{};
            enqueueFrame(TopType::Sync, encodeSync(SyncMessage{SyncStep1{.stateVector = sv}}));
        });

        // Message pump.
        for (;;) {
            auto frame = co_await readFrame(conn->socket);
            if (!frame) {
                std::fprintf(stderr,
                             "[client] malformed frame (%s), dropping connection\n",
                             std::string(toString(frame.error())).c_str());
                break;
            }
            auto* sync = std::get_if<SyncMessage>(&*frame);
            if (!sync)
                continue; // Control resend / RawReserved (Awareness, Suggestion) -- ignored.

            if (auto* s1 = std::get_if<SyncStep1>(sync)) {
                // The server's own SyncStep1 -- reply with what WE have
                // that it doesn't (this is how offline local edits reach
                // the server). Needs Document -> UI-thread round trip.
                crdt::StateVector serverSv = s1->stateVector;
                postToUi_([this, serverSv] {
                    std::vector<crdt::Op> diff = callbacks_.onNeedDiff
                                                     ? callbacks_.onNeedDiff(serverSv)
                                                     : std::vector<crdt::Op>{};
                    enqueueFrame(TopType::Sync, encodeSync(SyncMessage{SyncStep2{.ops = diff}}));
                });
                setState(ConnState::Online, "synced");
            } else if (auto* s2 = std::get_if<SyncStep2>(sync)) {
                if (!s2->ops.empty()) {
                    std::vector<crdt::Op> ops = s2->ops;
                    postToUi_([this, ops = std::move(ops)] {
                        if (callbacks_.onRemoteOps)
                            callbacks_.onRemoteOps(ops);
                    });
                }
            } else if (auto* upd = std::get_if<Update>(sync)) {
                if (!upd->ops.empty()) {
                    std::vector<crdt::Op> ops = upd->ops;
                    postToUi_([this, ops = std::move(ops)] {
                        if (callbacks_.onRemoteOps)
                            callbacks_.onRemoteOps(ops);
                    });
                }
            }
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[client] connection error: %s\n", e.what());
    }

    conn->outbox.close();
    std::error_code ec;
    conn->socket.close(ec);
    currentConnection_.reset();
}

} // namespace net
