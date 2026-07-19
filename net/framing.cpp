#include "framing.h"

#include <array>
#include <asio/read.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <cstdint>
#include <vector>

using asio::ip::tcp;

namespace net {

asio::awaitable<std::expected<FrameBody, ProtocolError>> readFrame(tcp::socket& socket) {
    std::array<std::byte, 4> lenBytes{};
    co_await asio::async_read(socket, asio::buffer(lenBytes), asio::use_awaitable);

    std::uint32_t length = 0;
    for (int i = 0; i < 4; ++i) {
        length |=
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(lenBytes[static_cast<size_t>(i)]))
            << (8 * i);
    }

    if (length == 0) {
        co_return std::unexpected(ProtocolError::FrameEmpty);
    }
    if (length > kMaxFrameSize) {
        // Do NOT attempt to read `length` bytes -- that's the whole point
        // of the guard. The stream is now desynchronized; the caller must
        // close the connection rather than try to read another frame.
        co_return std::unexpected(ProtocolError::FrameTooLarge);
    }

    std::vector<std::byte> body(length);
    co_await asio::async_read(socket, asio::buffer(body), asio::use_awaitable);

    co_return decodeFrameContents(body);
}

asio::awaitable<void>
writeFrame(tcp::socket& socket, TopType type, std::span<const std::byte> topBody) {
    const std::vector<std::byte> frame = encodeFrame(type, topBody);
    co_await asio::async_write(socket, asio::buffer(frame), asio::use_awaitable);
}

} // namespace net
