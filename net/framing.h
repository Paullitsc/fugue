#pragma once

// Coroutine frame reader/writer over a raw asio TCP socket, built on top of
// net/protocol.h's pure encode/decode. This is the only place in net/ that
// touches the wire byte-for-byte with real socket I/O.

#include "protocol.h"

#include <asio/awaitable.hpp>
#include <asio/ip/tcp.hpp>
#include <expected>
#include <span>

namespace net {

// Reads exactly one complete length-delimited frame off `socket` and
// decodes it. Loops internally on asio::async_read for the exact byte
// counts required (a 4-byte length prefix, then that many body bytes) --
// TCP is a byte stream, not a message stream, so "one read = one frame" is
// never a safe assumption; async_read (as opposed to async_read_some)
// already loops until the requested buffer is full or an error occurs.
//
// Throws std::system_error (via asio::use_awaitable's convention) on
// socket-level failure -- EOF, reset, etc. Callers should wrap the read
// loop in try/catch and treat any exception as "connection closed."
//
// Returns std::unexpected(ProtocolError) when the BYTES arrived fine but
// were malformed (bad length, bad tag, truncated message body, trailing
// garbage, ...) -- a protocol violation distinct from a socket error, but
// callers should treat it the same way: drop the connection. On
// ProtocolError::FrameTooLarge in particular, the oversized body is
// deliberately NOT read off the socket (we refuse to allocate/buffer an
// attacker-controlled amount) -- the stream is left desynchronized, so the
// caller MUST close the connection rather than attempt to read another
// frame.
asio::awaitable<std::expected<FrameBody, ProtocolError>> readFrame(asio::ip::tcp::socket& socket);

// Encodes `type`/`topBody` into one frame and writes it in a single
// asio::async_write call. Throws std::system_error on socket failure.
asio::awaitable<void>
writeFrame(asio::ip::tcp::socket& socket, TopType type, std::span<const std::byte> topBody);

} // namespace net
