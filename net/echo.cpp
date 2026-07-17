#include "echo.h"

#include <asio.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/use_awaitable.hpp>
#include <cstdio>
#include <cstring>
#include <string>

using asio::awaitable;
using asio::co_spawn;
using asio::detached;
using asio::use_awaitable;
using asio::ip::tcp;

namespace net {

namespace {

awaitable<void> echo_session(tcp::socket socket) {
    try {
        char data[1024];
        for (;;) {
            std::size_t n = co_await socket.async_read_some(asio::buffer(data), use_awaitable);
            co_await async_write(socket, asio::buffer(data, n), use_awaitable);
        }
    } catch (const std::exception&) {
        // Peer closed the connection — normal shutdown path for this demo.
    }
}

awaitable<void> accept_loop(tcp::acceptor acceptor) {
    for (;;) {
        tcp::socket socket = co_await acceptor.async_accept(use_awaitable);
        co_spawn(acceptor.get_executor(), echo_session(std::move(socket)), detached);
    }
}

awaitable<bool> client_session(asio::io_context& ctx, std::string host, uint16_t port) {
    tcp::socket socket(ctx);
    tcp::resolver resolver(ctx);
    auto endpoints = co_await resolver.async_resolve(host, std::to_string(port), use_awaitable);
    co_await asio::async_connect(socket, endpoints, use_awaitable);

    constexpr char kPing[] = "ping";
    co_await async_write(socket, asio::buffer(kPing, sizeof(kPing) - 1), use_awaitable);

    char reply[16] = {};
    std::size_t n = co_await socket.async_read_some(asio::buffer(reply), use_awaitable);
    co_return n == sizeof(kPing) - 1 && std::memcmp(reply, kPing, n) == 0;
}

} // namespace

bool self_test() {
    asio::io_context ctx;

    tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 0));
    uint16_t port = acceptor.local_endpoint().port();
    co_spawn(ctx, accept_loop(std::move(acceptor)), detached);

    bool ok = false;
    co_spawn(
        ctx, client_session(ctx, "127.0.0.1", port), [&](std::exception_ptr eptr, bool result) {
            if (!eptr)
                ok = result;
            ctx.stop();
        });

    ctx.run();
    return ok;
}

void run_server(uint16_t port) {
    asio::io_context ctx;
    tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), port));
    std::printf("echo server listening on port %u\n", port);
    co_spawn(ctx, accept_loop(std::move(acceptor)), detached);
    ctx.run();
}

bool run_client(const char* host, uint16_t port) {
    asio::io_context ctx;
    bool ok = false;
    co_spawn(ctx, client_session(ctx, host, port), [&](std::exception_ptr eptr, bool result) {
        if (eptr) {
            try {
                std::rethrow_exception(eptr);
            } catch (const std::exception& e) {
                std::fprintf(stderr, "client error: %s\n", e.what());
            }
            ok = false;
        } else {
            ok = result;
        }
        ctx.stop();
    });
    ctx.run();
    std::printf(ok ? "ok: server echoed \"ping\"\n" : "fail: unexpected reply\n");
    return ok;
}

} // namespace net
