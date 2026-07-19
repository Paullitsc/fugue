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
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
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
//
// Phase 4: the server now persists each room to
// `<dataDir>/<docName>.{snapshot,oplog}` (see net/relay_server.h). Each
// TestServer gets its OWN fresh, uniquely-named temp directory for this --
// critical for test isolation: without it, every test using a given
// docName (e.g. "doc-basic") would silently load whatever a PREVIOUS test
// run left on disk instead of starting from a truly empty room, and
// running net_tests would litter the working directory with stray files.
// Best-effort removed in the destructor.
class TestServer {
public:
    explicit TestServer(unsigned numThreads = 2) : server_(ctx_, makeTempDataDir()) {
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
        std::error_code ec;
        std::filesystem::remove_all(dataDir_, ec);
    }

    TestServer(const TestServer&) = delete;
    TestServer& operator=(const TestServer&) = delete;

    [[nodiscard]] std::uint16_t port() const {
        return port_;
    }

private:
    std::filesystem::path makeTempDataDir() {
        std::random_device rd;
        dataDir_ = std::filesystem::temp_directory_path() /
                   ("net_test_server_" + std::to_string(rd()) + "_" + std::to_string(rd()));
        std::filesystem::create_directories(dataDir_);
        return dataDir_;
    }

    std::filesystem::path dataDir_; // set by makeTempDataDir(), called from the ctor init list.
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
        setup();
    }

    // Phase 4: wraps an ALREADY-BUILT Document -- e.g. crdt::storage::load()
    // 's result -- instead of starting empty. This is what lets a test
    // exercise the phase's flagship acceptance scenario ("persist, restart
    // client object, resync") using the SAME net::Client-based peer type
    // loopback_test.cpp/partition_test.cpp already use for the non-
    // persisted convergence tests, standing in for CrdtText+NetworkBridge
    // minus the FTXUI dependency neither of those can be constructed
    // without (NetworkBridge's UiPoster is screen_.Post/PostEvent, which
    // only ever actually runs queued closures while a REAL
    // ftxui::ScreenInteractive is inside Loop() -- not something a
    // headless test can drive).
    explicit TestPeer(crdt::Document loadedDocument) : doc_(std::move(loadedDocument)), buf_(doc_) {
        setup();
    }

    TestPeer(const TestPeer&) = delete;
    TestPeer& operator=(const TestPeer&) = delete;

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

    // Phase 4 presence -- mirrors editor/network_bridge.cpp's wiring (see
    // the ctor): sendAwareness() forwards straight to the real
    // net::Client, and awareness()/colorIndex()/roomInfo() expose what's
    // accumulated so far after the caller drain()s.
    void sendAwareness(AwarenessState state) {
        client_->sendAwareness(std::move(state));
    }
    [[nodiscard]] const AwarenessTable& awareness() const {
        return awareness_;
    }
    [[nodiscard]] std::uint8_t colorIndex() const {
        return colorIndex_;
    }
    [[nodiscard]] const std::string& roomInfo() const {
        return roomInfo_;
    }

    // Phase 5 suggestions -- same mirroring principle: sendSuggestion()
    // forwards straight to the real net::Client, and suggestions() exposes
    // whatever's accumulated in a plain SuggestionTable after drain().
    void sendSuggestion(SuggestionMessage msg) {
        client_->sendSuggestion(std::move(msg));
    }
    // The relay excludes the sender from its own broadcast (same policy as
    // Awareness -- see net/awareness_relay_test.cpp's "the sender does not
    // see its own message reflected back"), so a peer resolving its OWN
    // suggestion (accept/reject) must apply the Resolved/Withdraw message to
    // ITS OWN table directly, the same way a local edit updates the local
    // Document immediately rather than waiting for a round trip -- this is
    // exactly what editor/network_bridge.cpp's accept_suggestion/
    // reject_suggestion must also do (call SuggestionTable::receive locally
    // in addition to net::Client::sendSuggestion), and what
    // agent::AgentRunner already does for its own Propose/Withdraw sends
    // (see agent/runner.cpp).
    void resolveSuggestionLocally(SuggestionMessage msg) {
        suggestions_.receive(msg);
    }
    [[nodiscard]] const SuggestionTable& suggestions() const {
        return suggestions_;
    }

private:
    // Shared by both constructors -- doc_/buf_ are already fully
    // constructed (via the member-init list) by the time this runs, so it
    // only needs to wire up the Client and its callbacks, identically
    // regardless of how doc_ came to hold whatever it holds.
    void setup() {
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
        // Phase 4: merge incoming awareness into a plain AwarenessTable --
        // the same real component editor/network_bridge.cpp uses, exercised
        // here over a real socket instead of unit-tested in isolation
        // (net/awareness_test.cpp already covers the table's own LWW/
        // timeout logic directly).
        callbacks.onAwareness = [this](const std::vector<AwarenessEntry>& entries) {
            awareness_.receive(entries, std::chrono::steady_clock::now());
        };
        callbacks.onWelcome = [this](std::uint8_t colorIndex, std::string roomInfo) {
            colorIndex_ = colorIndex;
            roomInfo_ = std::move(roomInfo);
        };
        // Phase 5: merge incoming Suggestion-protocol messages into a plain
        // SuggestionTable -- the same real component editor/ and agent/
        // both use, exercised here over a real socket (net/suggestion_test.cpp
        // already covers the table's own logic in isolation).
        callbacks.onSuggestion = [this](const SuggestionMessage& msg) {
            suggestions_.receive(msg);
        };
        client_ = std::make_unique<Client>(uiQueue_.poster(), doc_.agent(), std::move(callbacks));
    }

    crdt::Document doc_;
    crdt::OpBuffer buf_;
    ManualUiQueue uiQueue_;
    std::unique_ptr<Client> client_;
    std::string lastStateDetail_;
    AwarenessTable awareness_;
    std::uint8_t colorIndex_ = 0;
    std::string roomInfo_;
    SuggestionTable suggestions_;
};

} // namespace net::test
