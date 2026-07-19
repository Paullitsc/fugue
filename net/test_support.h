#pragma once

// Test-only helpers shared by net/loopback_test.cpp and
// net/partition_test.cpp: a headless "UI thread" substitute
// (ManualUiQueue), an in-process RelayServer on its own thread pool
// (TestServer), and a peer that wires a real net::Client to a real
// crdt::Document + crdt::OpBuffer exactly the way editor/network_bridge.cpp
// wires up the real editor (TestPeer) -- see plans/phase-3-network.md 3.5:
// these tests must drive net::Client/crdt::Document/crdt::OpBuffer
// directly, not through the FTXUI UI layer.

#include "client.h"
#include "document.h"
#include "op_buffer.h"
#include "relay_server.h"

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace net::test {

// A trivial thread-safe closure queue standing in for the FTXUI event
// loop's Post/PostEvent mechanism: Client's io thread pushes onto it
// (via the Client::UiPoster returned by poster()), and the TEST thread
// drains it explicitly and synchronously -- giving the test full,
// deterministic control over exactly when "UI thread" work runs, without
// depending on FTXUI at all.
class ManualUiQueue {
public:
    Client::UiPoster poster() {
        return [this](std::function<void()> fn) {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(std::move(fn));
        };
    }

    // Runs everything queued as of this call (not things queued by
    // callbacks that this very call triggers -- one generation only).
    void drainOnce() {
        std::deque<std::function<void()>> local;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            std::swap(local, queue_);
        }
        for (auto& fn : local)
            fn();
    }

private:
    std::mutex mutex_;
    std::deque<std::function<void()>> queue_;
};

// Polls `drainAll` + `pred` until `pred()` is true or `timeout` elapses.
// Returns whether `pred()` ended up true. `drainAll` should drain every
// peer's ManualUiQueue once per call.
template <typename DrainFn, typename Pred>
bool poll_until(DrainFn drainAll,
                Pred pred,
                std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        drainAll();
        if (pred())
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return pred();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

// An in-process RelayServer bound to an OS-assigned loopback port, running
// on its own io_context + thread pool for the lifetime of the object.
class TestServer {
public:
    explicit TestServer(unsigned numThreads = 2) : server_(ctx_) {
        port_ = server_.start(0);
        workGuard_.emplace(asio::make_work_guard(ctx_));
        threads_.reserve(numThreads);
        for (unsigned i = 0; i < numThreads; ++i)
            threads_.emplace_back([this] { ctx_.run(); });
    }

    ~TestServer() {
        workGuard_.reset();
        ctx_.stop();
        for (auto& t : threads_)
            t.join();
    }

    TestServer(const TestServer&) = delete;
    TestServer& operator=(const TestServer&) = delete;

    [[nodiscard]] std::uint16_t port() const {
        return port_;
    }

private:
    asio::io_context ctx_;
    RelayServer server_;
    std::uint16_t port_ = 0;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> workGuard_;
    std::vector<std::thread> threads_;
};

// A headless client peer: a real crdt::Document + crdt::OpBuffer driving,
// and driven by, a real net::Client -- the exact wiring
// editor/network_bridge.cpp uses for the real editor, minus FTXUI.
class TestPeer {
public:
    explicit TestPeer(crdt::AgentId agent) : doc_(agent), buf_(doc_) {
        Client::Callbacks callbacks;
        callbacks.onRemoteOps = [this](const std::vector<crdt::Op>& ops) {
            for (const crdt::Op& op : ops)
                buf_.apply(op);
        };
        callbacks.onNeedStateVector = [this] { return doc_.stateVector(); };
        callbacks.onNeedDiff = [this](const crdt::StateVector& sv) { return doc_.diffSince(sv); };
        callbacks.onStateChange = [this](ConnState s, std::string detail) {
            lastStateDetail_ = std::move(detail);
            (void)s;
        };
        client_ = std::make_unique<Client>(uiQueue_.poster(), agent, std::move(callbacks));
    }

    void connect(std::uint16_t port, const std::string& docName, const std::string& name) {
        client_->start("127.0.0.1", port, docName, name);
    }

    void disconnect() {
        client_->stop();
    }

    // Local edit driven directly against the Document (mirrors what
    // CrdtText does for a real keystroke): mutate, then send every op the
    // mutation produced (almost always exactly one, but localDelete can
    // log more than one for a multi-origin range -- see document.h).
    void localInsert(std::size_t index, std::string_view text) {
        const crdt::StateVector before = doc_.stateVector();
        doc_.localInsert(index, text);
        for (crdt::Op& op : doc_.diffSince(before))
            client_->sendOp(op);
    }
    void localDelete(std::size_t index, std::size_t len) {
        const crdt::StateVector before = doc_.stateVector();
        doc_.localDelete(index, len);
        for (crdt::Op& op : doc_.diffSince(before))
            client_->sendOp(op);
    }

    void drain() {
        uiQueue_.drainOnce();
    }

    [[nodiscard]] std::string text() const {
        return doc_.text();
    }
    [[nodiscard]] ConnState state() const {
        return client_->state();
    }
    [[nodiscard]] const std::string& lastStateDetail() const {
        return lastStateDetail_;
    }
    [[nodiscard]] crdt::Document& document() {
        return doc_;
    }

private:
    crdt::Document doc_;
    crdt::OpBuffer buf_;
    ManualUiQueue uiQueue_;
    std::unique_ptr<Client> client_;
    std::string lastStateDetail_;
};

} // namespace net::test
