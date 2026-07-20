#include "protocol.h"

#include <utility>

namespace net {

namespace {

ProtocolError fromDecodeErrorImpl(crdt::DecodeError err) {
    switch (err) {
    case crdt::DecodeError::UnexpectedEof:
        return ProtocolError::UnexpectedEof;
    case crdt::DecodeError::InvalidTag:
        return ProtocolError::InvalidTag;
    case crdt::DecodeError::VarintOverflow:
        return ProtocolError::VarintOverflow;
    case crdt::DecodeError::TrailingBytes:
        return ProtocolError::TrailingBytes;
    }
    return ProtocolError::InvalidTag;
}

// A single op, length-prefixed so a run of them can be told apart inside
// one buffer (crdt::encodeOp's own TrailingBytes check requires decoding
// against an exact-length slice).
void putOp(std::vector<std::byte>& out, const crdt::Op& op) {
    const std::vector<std::byte> encoded = crdt::encodeOp(op);
    crdt::putVarint(out, encoded.size());
    out.insert(out.end(), encoded.begin(), encoded.end());
}

std::expected<crdt::Op, ProtocolError> getOp(std::span<const std::byte>& in) {
    auto len = crdt::getVarint(in);
    if (!len)
        return std::unexpected(fromDecodeErrorImpl(len.error()));
    if (*len > in.size())
        return std::unexpected(ProtocolError::UnexpectedEof);
    const auto n = static_cast<std::size_t>(*len);
    const std::span<const std::byte> opBytes = in.subspan(0, n);
    in = in.subspan(n);
    auto op = crdt::decodeOp(opBytes);
    if (!op)
        return std::unexpected(fromDecodeErrorImpl(op.error()));
    return std::move(*op);
}

void putOpList(std::vector<std::byte>& out, const std::vector<crdt::Op>& ops) {
    crdt::putVarint(out, ops.size());
    for (const crdt::Op& op : ops)
        putOp(out, op);
}

std::expected<std::vector<crdt::Op>, ProtocolError> getOpList(std::span<const std::byte>& in) {
    auto count = crdt::getVarint(in);
    if (!count)
        return std::unexpected(fromDecodeErrorImpl(count.error()));
    // Each op needs at least a couple bytes on the wire; reject an absurd
    // count up front instead of looping over a hostile huge value.
    if (*count > in.size())
        return std::unexpected(ProtocolError::UnexpectedEof);

    std::vector<crdt::Op> ops;
    ops.reserve(static_cast<std::size_t>(*count));
    for (std::uint64_t i = 0; i < *count; ++i) {
        auto op = getOp(in);
        if (!op)
            return std::unexpected(op.error());
        ops.push_back(std::move(*op));
    }
    return ops;
}

} // namespace

std::string_view toString(ProtocolError err) {
    switch (err) {
    case ProtocolError::UnexpectedEof:
        return "unexpected end of input";
    case ProtocolError::InvalidTag:
        return "invalid tag byte";
    case ProtocolError::VarintOverflow:
        return "varint would overflow 64 bits";
    case ProtocolError::TrailingBytes:
        return "trailing bytes after a complete message";
    case ProtocolError::FrameTooLarge:
        return "frame length exceeds kMaxFrameSize";
    case ProtocolError::FrameEmpty:
        return "frame has no topType byte";
    }
    return "unknown protocol error";
}

ProtocolError fromDecodeError(crdt::DecodeError err) {
    return fromDecodeErrorImpl(err);
}

// ---- Control ------------------------------------------------------------

std::vector<std::byte> encodeControl(const ControlMessage& msg) {
    std::vector<std::byte> out;
    std::visit(
        [&out](const auto& concrete) {
            using T = std::decay_t<decltype(concrete)>;
            if constexpr (std::is_same_v<T, Hello>) {
                out.push_back(static_cast<std::byte>(ControlType::Hello));
                crdt::putVarint(out, concrete.protocolVersion);
                crdt::putBytes(out, concrete.docName);
                crdt::putBytes(out, concrete.clientName);
                crdt::putVarint(out, concrete.agentId);
            } else if constexpr (std::is_same_v<T, Welcome>) {
                out.push_back(static_cast<std::byte>(ControlType::Welcome));
                crdt::putVarint(out, concrete.agentId);
                crdt::putBytes(out, concrete.roomInfo);
                out.push_back(static_cast<std::byte>(concrete.colorIndex));
            } else {
                static_assert(std::is_same_v<T, Reject>);
                out.push_back(static_cast<std::byte>(ControlType::Reject));
                crdt::putBytes(out, concrete.reason);
            }
        },
        msg);
    return out;
}

std::expected<ControlMessage, ProtocolError> decodeControl(std::span<const std::byte> controlBody) {
    auto in = controlBody;
    if (in.empty())
        return std::unexpected(ProtocolError::UnexpectedEof);
    const auto tag = static_cast<std::uint8_t>(in.front());
    in = in.subspan(1);

    if (tag == static_cast<std::uint8_t>(ControlType::Hello)) {
        auto version = crdt::getVarint(in);
        if (!version)
            return std::unexpected(fromDecodeErrorImpl(version.error()));
        auto docName = crdt::getBytes(in);
        if (!docName)
            return std::unexpected(fromDecodeErrorImpl(docName.error()));
        auto clientName = crdt::getBytes(in);
        if (!clientName)
            return std::unexpected(fromDecodeErrorImpl(clientName.error()));
        auto agentId = crdt::getVarint(in);
        if (!agentId)
            return std::unexpected(fromDecodeErrorImpl(agentId.error()));
        if (!in.empty())
            return std::unexpected(ProtocolError::TrailingBytes);
        return ControlMessage{Hello{
            .protocolVersion = static_cast<std::uint32_t>(*version),
            .docName = std::move(*docName),
            .clientName = std::move(*clientName),
            .agentId = *agentId,
        }};
    }
    if (tag == static_cast<std::uint8_t>(ControlType::Welcome)) {
        auto agentId = crdt::getVarint(in);
        if (!agentId)
            return std::unexpected(fromDecodeErrorImpl(agentId.error()));
        auto roomInfo = crdt::getBytes(in);
        if (!roomInfo)
            return std::unexpected(fromDecodeErrorImpl(roomInfo.error()));
        if (in.empty())
            return std::unexpected(ProtocolError::UnexpectedEof);
        const auto colorIndex = static_cast<std::uint8_t>(in.front());
        in = in.subspan(1);
        if (!in.empty())
            return std::unexpected(ProtocolError::TrailingBytes);
        return ControlMessage{Welcome{
            .agentId = *agentId, .roomInfo = std::move(*roomInfo), .colorIndex = colorIndex}};
    }
    if (tag == static_cast<std::uint8_t>(ControlType::Reject)) {
        auto reason = crdt::getBytes(in);
        if (!reason)
            return std::unexpected(fromDecodeErrorImpl(reason.error()));
        if (!in.empty())
            return std::unexpected(ProtocolError::TrailingBytes);
        return ControlMessage{Reject{.reason = std::move(*reason)}};
    }
    return std::unexpected(ProtocolError::InvalidTag);
}

// ---- Sync -----------------------------------------------------------------

std::vector<std::byte> encodeSync(const SyncMessage& msg) {
    std::vector<std::byte> out;
    std::visit(
        [&out](const auto& concrete) {
            using T = std::decay_t<decltype(concrete)>;
            if constexpr (std::is_same_v<T, SyncStep1>) {
                out.push_back(static_cast<std::byte>(SyncType::SyncStep1));
                const std::vector<std::byte> sv = crdt::encodeStateVector(concrete.stateVector);
                out.insert(out.end(), sv.begin(), sv.end());
            } else if constexpr (std::is_same_v<T, SyncStep2>) {
                out.push_back(static_cast<std::byte>(SyncType::SyncStep2));
                putOpList(out, concrete.ops);
            } else {
                static_assert(std::is_same_v<T, Update>);
                out.push_back(static_cast<std::byte>(SyncType::Update));
                putOpList(out, concrete.ops);
            }
        },
        msg);
    return out;
}

std::expected<SyncMessage, ProtocolError> decodeSync(std::span<const std::byte> syncBody) {
    auto in = syncBody;
    if (in.empty())
        return std::unexpected(ProtocolError::UnexpectedEof);
    const auto tag = static_cast<std::uint8_t>(in.front());
    in = in.subspan(1);

    if (tag == static_cast<std::uint8_t>(SyncType::SyncStep1)) {
        auto sv = crdt::decodeStateVector(in);
        if (!sv)
            return std::unexpected(fromDecodeErrorImpl(sv.error()));
        return SyncMessage{SyncStep1{.stateVector = std::move(*sv)}};
    }
    if (tag == static_cast<std::uint8_t>(SyncType::SyncStep2)) {
        auto ops = getOpList(in);
        if (!ops)
            return std::unexpected(ops.error());
        if (!in.empty())
            return std::unexpected(ProtocolError::TrailingBytes);
        return SyncMessage{SyncStep2{.ops = std::move(*ops)}};
    }
    if (tag == static_cast<std::uint8_t>(SyncType::Update)) {
        auto ops = getOpList(in);
        if (!ops)
            return std::unexpected(ops.error());
        if (!in.empty())
            return std::unexpected(ProtocolError::TrailingBytes);
        return SyncMessage{Update{.ops = std::move(*ops)}};
    }
    return std::unexpected(ProtocolError::InvalidTag);
}

// ---- Frame dispatch ---------------------------------------------------

std::expected<FrameBody, ProtocolError> decodeFrameContents(std::span<const std::byte> bytes) {
    if (bytes.empty())
        return std::unexpected(ProtocolError::FrameEmpty);

    const auto rawType = static_cast<std::uint8_t>(bytes.front());
    const std::span<const std::byte> body = bytes.subspan(1);

    switch (rawType) {
    case static_cast<std::uint8_t>(TopType::Sync): {
        auto msg = decodeSync(body);
        if (!msg)
            return std::unexpected(msg.error());
        return FrameBody{std::move(*msg)};
    }
    case static_cast<std::uint8_t>(TopType::Control): {
        auto msg = decodeControl(body);
        if (!msg)
            return std::unexpected(msg.error());
        return FrameBody{std::move(*msg)};
    }
    case static_cast<std::uint8_t>(TopType::Awareness): {
        auto msg = decodeAwareness(body);
        if (!msg)
            return std::unexpected(fromDecodeErrorImpl(msg.error()));
        return FrameBody{std::move(*msg)};
    }
    case static_cast<std::uint8_t>(TopType::Suggestion): {
        auto msg = decodeSuggestion(body);
        if (!msg)
            return std::unexpected(fromDecodeErrorImpl(msg.error()));
        return FrameBody{std::move(*msg)};
    }
    default:
        return std::unexpected(ProtocolError::InvalidTag);
    }
}

std::vector<std::byte> encodeFrame(TopType type, std::span<const std::byte> topBody) {
    std::vector<std::byte> out;
    const std::uint64_t length = 1 + topBody.size(); // topType byte + body.
    out.reserve(4 + length);

    // Fixed 4-byte little-endian length, per the wire spec -- distinct from
    // the LEB128 varint convention used everywhere inside message bodies.
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<std::byte>((length >> (8 * i)) & 0xFFu));

    out.push_back(static_cast<std::byte>(type));
    out.insert(out.end(), topBody.begin(), topBody.end());
    return out;
}

} // namespace net
