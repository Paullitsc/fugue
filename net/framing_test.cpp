// Coroutine-level framing tests over REAL sockets: proves readFrame()
// correctly reassembles a frame delivered across multiple partial
// writes/reads (TCP is a byte stream, not a message stream -- "one read =
// one frame" is never a safe assumption), and that malformed length
// prefixes / truncated streams produce a clean error or a clean EOF
// exception rather than hanging or corrupting later reads.
//
// Coroutine-lambda note: every co_spawn() below passes the LAMBDA ITSELF
// (never an immediately-invoked `[&]{...}()`) as the functor overload
// `co_spawn(ex, F&&, token)`. Invoking a reference-capturing lambda
// immediately to produce the awaitable, i.e. `[&]() -> awaitable<void>
// {...}()`, is a real bug: the compiler-generated coroutine frame holds an
// implicit pointer back to the closure object (the same way a member
// coroutine holds `this`), and that closure is a temporary destroyed at
// the end of the full expression -- any later resumption then dereferences
// a dangling pointer. ASan's stack-use-after-scope caught exactly this
// during development (see plans/phase-3-network.md Definition-of-Done
// notes / the final report). Passing the un-invoked lambda instead lets
// co_spawn take ownership of the closure for as long as the coroutine
// actually needs it.

#include "framing.h"

#include <asio/co_spawn.hpp>
#include <asio/connect.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <thread>

using asio::awaitable;
using asio::co_spawn;
using asio::use_awaitable;
using asio::ip::tcp;

namespace {

// A connected loopback socket pair, for tests that want to drive both
// ends directly without a RelayServer/Client in between.
struct SocketPair {
    asio::io_context ctx;
    tcp::socket a{ctx};
    tcp::socket b{ctx};

    SocketPair() {
        tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
        const auto port = acceptor.local_endpoint().port();
        bool accepted = false, connected = false;
        co_spawn(
            ctx,
            [&]() -> awaitable<void> {
                a = co_await acceptor.async_accept(use_awaitable);
                accepted = true;
            },
            asio::detached);
        co_spawn(
            ctx,
            [&]() -> awaitable<void> {
                tcp::resolver resolver(ctx);
                auto endpoints = co_await resolver.async_resolve("127.0.0.1", std::to_string(port),
                                                                   use_awaitable);
                co_await asio::async_connect(b, endpoints, use_awaitable);
                connected = true;
            },
            asio::detached);
        while (!accepted || !connected)
            ctx.poll();

        // io_context::poll() leaves the context in a "stopped" state once
        // it drains its ready-handler queue to empty (same as run()) --
        // any work posted/spawned afterward is silently never processed
        // until restart() is called. The real Client/RelayServer never hit
        // this in production (they run io_context::run() continuously on
        // a dedicated thread with a work guard, so the queue never fully
        // drains mid-session), but this synchronous poll()-loop test
        // harness drains it right here, so every test body gets a freshly
        // restarted context to spawn its own work on.
        ctx.restart();
    }
};

} // namespace

TEST_CASE("readFrame reassembles a frame delivered across many partial writes",
          "[net][framing]") {
    SocketPair sp;

    const auto controlBody =
        net::encodeControl(net::ControlMessage{net::Hello{.docName = "d", .clientName = "c", .agentId = 7}});
    const std::vector<std::byte> frame = net::encodeFrame(net::TopType::Control, controlBody);
    REQUIRE(frame.size() > 8); // make sure we actually have enough bytes to dribble out.

    std::optional<std::expected<net::FrameBody, net::ProtocolError>> result;
    co_spawn(
        sp.ctx,
        [&]() -> awaitable<void> {
            result = co_await net::readFrame(sp.a);
        },
        asio::detached);

    // Write the frame ONE BYTE AT A TIME on the other end, running the
    // io_context between each byte -- if readFrame() assumed a single
    // async_read_some() call would ever deliver a whole frame, this would
    // either hang (never seeing a complete frame) or misparse.
    co_spawn(
        sp.ctx,
        [&]() -> awaitable<void> {
            for (std::byte byte : frame) {
                co_await asio::async_write(sp.b, asio::buffer(&byte, 1), use_awaitable);
            }
        },
        asio::detached);

    for (int i = 0; i < 100000 && !result.has_value(); ++i)
        sp.ctx.poll();

    REQUIRE(result.has_value());
    REQUIRE(result->has_value());
    REQUIRE(std::holds_alternative<net::ControlMessage>(**result));
    REQUIRE(std::holds_alternative<net::Hello>(std::get<net::ControlMessage>(**result)));
    CHECK(std::get<net::Hello>(std::get<net::ControlMessage>(**result)).docName == "d");
}

TEST_CASE("readFrame rejects a length prefix beyond kMaxFrameSize without hanging",
          "[net][framing]") {
    SocketPair sp;

    std::optional<std::expected<net::FrameBody, net::ProtocolError>> result;
    co_spawn(
        sp.ctx,
        [&]() -> awaitable<void> {
            result = co_await net::readFrame(sp.a);
        },
        asio::detached);

    // A hostile 4-byte length prefix claiming ~4 GiB, followed by nothing
    // else -- readFrame must reject this from the length alone, WITHOUT
    // trying to read anywhere near that many bytes (which would hang
    // forever waiting for bytes that will never arrive).
    std::array<std::byte, 4> hostileLen{std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF},
                                         std::byte{0xFF}};
    co_spawn(
        sp.ctx,
        [&]() -> awaitable<void> {
            co_await asio::async_write(sp.b, asio::buffer(hostileLen), use_awaitable);
        },
        asio::detached);

    for (int i = 0; i < 100000 && !result.has_value(); ++i)
        sp.ctx.poll();

    REQUIRE(result.has_value());
    REQUIRE_FALSE(result->has_value());
    CHECK(result->error() == net::ProtocolError::FrameTooLarge);
}

TEST_CASE("readFrame throws (not hangs) when the peer closes mid-frame", "[net][framing]") {
    SocketPair sp;

    bool threw = false;
    co_spawn(
        sp.ctx,
        [&]() -> awaitable<void> {
            try {
                co_await net::readFrame(sp.a);
            } catch (const std::exception&) {
                threw = true;
            }
        },
        asio::detached);

    // Write a valid length prefix promising 100 bytes, then only send 3
    // and close -- a truncated stream mid-frame.
    co_spawn(
        sp.ctx,
        [&]() -> awaitable<void> {
            std::array<std::byte, 4> len{std::byte{100}, std::byte{0}, std::byte{0}, std::byte{0}};
            co_await asio::async_write(sp.b, asio::buffer(len), use_awaitable);
            std::array<std::byte, 3> partial{std::byte{1}, std::byte{2}, std::byte{3}};
            co_await asio::async_write(sp.b, asio::buffer(partial), use_awaitable);
            std::error_code ec;
            sp.b.close(ec);
        },
        asio::detached);

    for (int i = 0; i < 100000 && !threw; ++i)
        sp.ctx.poll();

    CHECK(threw);
}

TEST_CASE("encodeFrame/decodeFrameContents malformed-body cases never crash", "[net][framing]") {
    // A grab-bag of hand-crafted malformed bodies, exercised through the
    // exact same decode path readFrame() uses -- complements
    // net/fuzz_frame.cpp's randomized coverage with a few
    // deliberately-chosen edge cases as a fast, deterministic regression.
    const std::vector<std::vector<std::byte>> malformed = {
        {},                                                       // empty.
        {std::byte{0xFF}},                                        // bad top type.
        {static_cast<std::byte>(net::TopType::Control)},           // control body with no sub-tag.
        {static_cast<std::byte>(net::TopType::Sync), std::byte{9}}, // bad sync sub-type.
    };
    for (const auto& body : malformed) {
        const auto decoded = net::decodeFrameContents(body);
        // Every case above is malformed and expected to fail cleanly with
        // a std::expected error -- the real assertion is that this line
        // is even reached (no crash/UB on any of them).
        CHECK_FALSE(decoded.has_value());
    }
}
