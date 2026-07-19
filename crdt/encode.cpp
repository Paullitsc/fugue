#include "encode.h"

#include <utility>

namespace crdt {

std::string_view toString(DecodeError err) {
    switch (err) {
    case DecodeError::UnexpectedEof:
        return "unexpected end of input";
    case DecodeError::InvalidTag:
        return "invalid tag byte";
    case DecodeError::VarintOverflow:
        return "varint would overflow 64 bits";
    case DecodeError::TrailingBytes:
        return "trailing bytes after a complete value";
    }
    return "unknown decode error";
}

// ---- varints (unsigned LEB128) -------------------------------------------

void putVarint(std::vector<std::byte>& out, std::uint64_t value) {
    do {
        auto byte = static_cast<std::uint8_t>(value & 0x7FU);
        value >>= 7;
        if (value != 0)
            byte |= 0x80U;
        out.push_back(static_cast<std::byte>(byte));
    } while (value != 0);
}

std::expected<std::uint64_t, DecodeError> getVarint(std::span<const std::byte>& in) {
    std::uint64_t result = 0;
    // A 64-bit value needs at most 10 groups of 7 bits (70 > 64); the 10th
    // byte's payload may only use its lowest bit (bits 64..69 must be 0).
    for (int i = 0; i < 10; ++i) {
        if (in.empty())
            return std::unexpected(DecodeError::UnexpectedEof);
        const auto byte = static_cast<std::uint8_t>(in.front());
        in = in.subspan(1);

        const std::uint64_t payload = byte & 0x7FU;
        if (i == 9 && payload > 1)
            return std::unexpected(DecodeError::VarintOverflow);

        const int shift = i * 7;
        if (shift < 64)
            result |= payload << shift;

        if ((byte & 0x80U) == 0)
            return result;
    }
    return std::unexpected(DecodeError::VarintOverflow);
}

// ---- length-prefixed bytes ------------------------------------------------

void putBytes(std::vector<std::byte>& out, std::string_view bytes) {
    putVarint(out, bytes.size());
    const auto* data = reinterpret_cast<const std::byte*>(bytes.data());
    out.insert(out.end(), data, data + bytes.size());
}

std::expected<std::string, DecodeError> getBytes(std::span<const std::byte>& in) {
    auto len = getVarint(in);
    if (!len)
        return std::unexpected(len.error());

    // Malformed input claiming a length larger than the actual remaining
    // buffer must error, never over-read or allocate an unbounded amount.
    if (*len > in.size())
        return std::unexpected(DecodeError::UnexpectedEof);

    const auto n = static_cast<std::size_t>(*len);
    std::string result(reinterpret_cast<const char*>(in.data()), n);
    in = in.subspan(n);
    return result;
}

// ---- Id / optional<Id> -----------------------------------------------

void putId(std::vector<std::byte>& out, const Id& id) {
    putVarint(out, id.agent);
    putVarint(out, id.seq);
}

std::expected<Id, DecodeError> getId(std::span<const std::byte>& in) {
    auto agent = getVarint(in);
    if (!agent)
        return std::unexpected(agent.error());
    auto seq = getVarint(in);
    if (!seq)
        return std::unexpected(seq.error());
    return Id{*agent, *seq};
}

void putOptionalId(std::vector<std::byte>& out, const std::optional<Id>& id) {
    out.push_back(static_cast<std::byte>(id.has_value() ? 1 : 0));
    if (id)
        putId(out, *id);
}

std::expected<std::optional<Id>, DecodeError> getOptionalId(std::span<const std::byte>& in) {
    if (in.empty())
        return std::unexpected(DecodeError::UnexpectedEof);
    const auto tag = static_cast<std::uint8_t>(in.front());
    in = in.subspan(1);

    if (tag == 0)
        return std::optional<Id>{std::nullopt};
    if (tag != 1)
        return std::unexpected(DecodeError::InvalidTag);

    auto id = getId(in);
    if (!id)
        return std::unexpected(id.error());
    return std::optional<Id>{*id};
}

// ---- Op --------------------------------------------------------------

namespace {
constexpr std::uint8_t kInsertTag = 0;
constexpr std::uint8_t kDeleteTag = 1;
} // namespace

std::vector<std::byte> encodeOp(const Op& op) {
    std::vector<std::byte> out;
    std::visit(
        [&out](const auto& concrete) {
            using T = std::decay_t<decltype(concrete)>;
            if constexpr (std::is_same_v<T, InsertOp>) {
                out.push_back(static_cast<std::byte>(kInsertTag));
                putId(out, concrete.id);
                putOptionalId(out, concrete.originLeft);
                putOptionalId(out, concrete.originRight);
                putBytes(out, concrete.content);
            } else {
                out.push_back(static_cast<std::byte>(kDeleteTag));
                putId(out, concrete.targetStart);
                putVarint(out, concrete.len);
                putId(out, concrete.opId);
            }
        },
        op);
    return out;
}

std::expected<Op, DecodeError> decodeOp(std::span<const std::byte> bytes) {
    auto in = bytes;
    if (in.empty())
        return std::unexpected(DecodeError::UnexpectedEof);
    const auto tag = static_cast<std::uint8_t>(in.front());
    in = in.subspan(1);

    if (tag == kInsertTag) {
        auto id = getId(in);
        if (!id)
            return std::unexpected(id.error());
        auto originLeft = getOptionalId(in);
        if (!originLeft)
            return std::unexpected(originLeft.error());
        auto originRight = getOptionalId(in);
        if (!originRight)
            return std::unexpected(originRight.error());
        auto content = getBytes(in);
        if (!content)
            return std::unexpected(content.error());
        if (!in.empty())
            return std::unexpected(DecodeError::TrailingBytes);
        return Op{InsertOp{*id, *originLeft, *originRight, std::move(*content)}};
    }
    if (tag == kDeleteTag) {
        auto targetStart = getId(in);
        if (!targetStart)
            return std::unexpected(targetStart.error());
        auto len = getVarint(in);
        if (!len)
            return std::unexpected(len.error());
        auto opId = getId(in);
        if (!opId)
            return std::unexpected(opId.error());
        if (!in.empty())
            return std::unexpected(DecodeError::TrailingBytes);
        return Op{DeleteOp{*targetStart, *len, *opId}};
    }
    return std::unexpected(DecodeError::InvalidTag);
}

// ---- StateVector -------------------------------------------------------

std::vector<std::byte> encodeStateVector(const StateVector& sv) {
    std::vector<std::byte> out;
    putVarint(out, sv.size());
    for (const auto& [agent, seq] : sv) {
        putVarint(out, agent);
        putVarint(out, seq);
    }
    return out;
}

std::expected<StateVector, DecodeError> decodeStateVector(std::span<const std::byte> bytes) {
    auto in = bytes;
    auto count = getVarint(in);
    if (!count)
        return std::unexpected(count.error());

    // Each entry needs at least 2 bytes on the wire; reject an absurd count
    // up front rather than looping over a hostile huge value.
    if (*count > in.size())
        return std::unexpected(DecodeError::UnexpectedEof);

    StateVector sv;
    sv.reserve(static_cast<std::size_t>(*count));
    for (std::uint64_t i = 0; i < *count; ++i) {
        auto agent = getVarint(in);
        if (!agent)
            return std::unexpected(agent.error());
        auto seq = getVarint(in);
        if (!seq)
            return std::unexpected(seq.error());
        sv[*agent] = *seq;
    }
    if (!in.empty())
        return std::unexpected(DecodeError::TrailingBytes);
    return sv;
}

// ---- Snapshot ------------------------------------------------------------

std::vector<std::byte> encodeSnapshot(const Snapshot& snap) {
    std::vector<std::byte> out;
    putVarint(out, snap.agent);
    putVarint(out, snap.items.size());
    for (const Item& item : snap.items) {
        putBytes(out, item.content);
        putId(out, item.id);
        putOptionalId(out, item.originLeft);
        putOptionalId(out, item.originRight);
        out.push_back(static_cast<std::byte>(item.deleted ? 1 : 0));
    }
    const std::vector<std::byte> sv = encodeStateVector(snap.stateVector);
    out.insert(out.end(), sv.begin(), sv.end());
    return out;
}

std::expected<Snapshot, DecodeError> decodeSnapshot(std::span<const std::byte> bytes) {
    auto in = bytes;
    auto agent = getVarint(in);
    if (!agent)
        return std::unexpected(agent.error());
    auto count = getVarint(in);
    if (!count)
        return std::unexpected(count.error());

    // Each item needs at least a few bytes; reject a hostile huge count
    // rather than looping/allocating unbounded amounts.
    if (*count > in.size())
        return std::unexpected(DecodeError::UnexpectedEof);

    Snapshot snap;
    snap.agent = *agent;
    snap.items.reserve(static_cast<std::size_t>(*count));
    for (std::uint64_t i = 0; i < *count; ++i) {
        auto content = getBytes(in);
        if (!content)
            return std::unexpected(content.error());
        auto id = getId(in);
        if (!id)
            return std::unexpected(id.error());
        auto originLeft = getOptionalId(in);
        if (!originLeft)
            return std::unexpected(originLeft.error());
        auto originRight = getOptionalId(in);
        if (!originRight)
            return std::unexpected(originRight.error());
        if (in.empty())
            return std::unexpected(DecodeError::UnexpectedEof);
        const auto deletedByte = static_cast<std::uint8_t>(in.front());
        in = in.subspan(1);
        if (deletedByte > 1)
            return std::unexpected(DecodeError::InvalidTag);

        snap.items.push_back(Item{
            .content = std::move(*content),
            .id = *id,
            .originLeft = *originLeft,
            .originRight = *originRight,
            .deleted = deletedByte != 0,
        });
    }

    // decodeStateVector itself insists its input is exactly consumed (own
    // TrailingBytes check), so hand it whatever's left rather than trying
    // to pre-slice an exact-length span here -- it also happens to double
    // as this function's own trailing-bytes check.
    auto sv = decodeStateVector(in);
    if (!sv)
        return std::unexpected(sv.error());
    snap.stateVector = std::move(*sv);
    return snap;
}

} // namespace crdt
