#pragma once

// Wire-level message types and their pure (no I/O) encode/decode functions.
// This header intentionally has zero dependency on asio -- the coroutine
// socket plumbing lives in net/framing.h, built on top of this. Keeping the
// split means the parsing logic here is directly fuzzable without dragging
// in a networking stack (see net/fuzz_frame.cpp).
//
// docs/WIRE_FORMAT.md is the authoritative reference for every layout below
// -- keep the two in sync if either changes.

#include "awareness.h"
#include "encode.h"
#include "types.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace net {

// ---- Frame-level constants -------------------------------------------

// Frame on the wire: [u32 LE length][u8 topType][body]. `length` counts the
// topType byte plus body (i.e. everything after the 4-byte length prefix).
enum class TopType : std::uint8_t {
    Sync = 0,
    Awareness = 1, // Phase 4 presence -- see net/awareness.h; body is an AwarenessMessage.
    Control = 2,
    Suggestion = 3, // reserved for Phase 5 -- unimplemented, see RawReserved.
};

// A generous but bounded guard against a hostile/garbage 4-byte length
// claiming more than we're willing to buffer for a single frame. 64 MiB
// comfortably covers a whole-document SyncStep2 at demo/portfolio scale
// (the naive per-char encoding is far from compact) while still rejecting
// a corrupt or adversarial length immediately, before attempting to read
// that many bytes.
inline constexpr std::uint32_t kMaxFrameSize = 64u * 1024u * 1024u;

inline constexpr std::uint32_t kProtocolVersion = 1;

enum class ProtocolError : std::uint8_t {
    UnexpectedEof,
    InvalidTag,
    VarintOverflow,
    TrailingBytes,
    FrameTooLarge,
    FrameEmpty, // a frame must contain at least the topType byte.
};

[[nodiscard]] std::string_view toString(ProtocolError err);

// Maps crdt::encode.h's decode errors onto our superset (used internally by
// every decoder in this file; exposed because net/framing.cpp needs it too).
[[nodiscard]] ProtocolError fromDecodeError(crdt::DecodeError err);

// ---- Control sub-messages (topType = Control) --------------------------

enum class ControlType : std::uint8_t { Hello = 0, Welcome = 1, Reject = 2 };

// Client -> server, the first message on every (re)connection.
//
// `agentId` is chosen by the CLIENT, not assigned by the server -- see
// docs/WIRE_FORMAT.md "Agent id assignment" for the full rationale. In
// short: crdt::Document's agent id is fixed at construction and must exist
// before any network I/O happens (so the editor can start in fully offline
// mode with no server reachable), so the client generates a random 64-bit
// id up front and the server's job is collision *detection*, not
// assignment.
struct Hello {
    std::uint32_t protocolVersion = kProtocolVersion;
    std::string docName;
    std::string clientName;
    crdt::AgentId agentId = 0;

    friend bool operator==(const Hello&, const Hello&) = default;
};

// Server -> client, accepting the join.
struct Welcome {
    crdt::AgentId agentId = 0; // echoes Hello::agentId back.
    std::string roomInfo;      // free-form, e.g. "2 members".
    // Phase 4: the presence color this client should use for its own
    // cursor -- assigned by the server, round-robin over an 8-color
    // palette (colorIndex % 8; editor/palette.h owns the actual color
    // values, kept out of net/ since color is a rendering concern) by
    // position in RelayServer::Room::members at join time. See
    // docs/WIRE_FORMAT.md.
    std::uint8_t colorIndex = 0;

    friend bool operator==(const Welcome&, const Welcome&) = default;
};

// Server -> client, refusing the join (protocol version mismatch, agent-id
// collision, ...). The server closes the connection immediately after
// sending this.
struct Reject {
    std::string reason;

    friend bool operator==(const Reject&, const Reject&) = default;
};

using ControlMessage = std::variant<Hello, Welcome, Reject>;

[[nodiscard]] std::vector<std::byte> encodeControl(const ControlMessage& msg);
[[nodiscard]] std::expected<ControlMessage, ProtocolError>
decodeControl(std::span<const std::byte> controlBody);

// ---- Sync sub-messages (topType = Sync) --------------------------------

enum class SyncType : std::uint8_t { SyncStep1 = 0, SyncStep2 = 1, Update = 2 };

struct SyncStep1 {
    crdt::StateVector stateVector;

    friend bool operator==(const SyncStep1&, const SyncStep1&) = default;
};

struct SyncStep2 {
    std::vector<crdt::Op> ops; // ops the *recipient* is missing, causal order.

    friend bool operator==(const SyncStep2&, const SyncStep2&) = default;
};

struct Update {
    std::vector<crdt::Op> ops; // usually one; the wire form supports batching.

    friend bool operator==(const Update&, const Update&) = default;
};

using SyncMessage = std::variant<SyncStep1, SyncStep2, Update>;

[[nodiscard]] std::vector<std::byte> encodeSync(const SyncMessage& msg);
[[nodiscard]] std::expected<SyncMessage, ProtocolError>
decodeSync(std::span<const std::byte> syncBody);

// ---- Whole-frame body dispatch (pure; shared by the coroutine reader and
// the fuzzer) -------------------------------------------------------------

// Suggestion bodies are intentionally left as raw, unparsed bytes -- Phase 5
// will give them a real message shape. The type byte is reserved but
// inert: we accept and ignore frames of this type rather than rejecting
// them, so a future peer that starts sending them doesn't immediately get
// disconnected by an older build. (Phase 4 gave Awareness a real shape --
// see net/awareness.h's AwarenessMessage, its own alternative in FrameBody
// below -- so it no longer falls into this bucket.)
struct RawReserved {
    TopType type{};
    std::vector<std::byte> body;

    friend bool operator==(const RawReserved&, const RawReserved&) = default;
};

using FrameBody = std::variant<SyncMessage, ControlMessage, AwarenessMessage, RawReserved>;

// Parses everything AFTER the 4-byte length prefix, i.e. `bytes[0]` is the
// topType byte. This is the fuzz entry point (net/fuzz_frame.cpp) and the
// function net/framing.cpp's coroutine reader calls once it has read a
// complete length-delimited frame off the socket.
[[nodiscard]] std::expected<FrameBody, ProtocolError>
decodeFrameContents(std::span<const std::byte> bytes);

// Assembles a complete frame (4-byte LE length prefix included) ready for
// one write. `topBody` is everything the sub-encoders above produce
// (already includes their own sub-type byte).
[[nodiscard]] std::vector<std::byte> encodeFrame(TopType type, std::span<const std::byte> topBody);

} // namespace net
