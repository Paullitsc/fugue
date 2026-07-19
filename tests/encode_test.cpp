#include "encode.h"

#include <catch2/catch_test_macros.hpp>

using namespace crdt;

namespace {

std::span<const std::byte> asSpan(const std::vector<std::byte>& v) {
    return {v.data(), v.size()};
}

} // namespace

TEST_CASE("varint round-trip across representative values", "[encode]") {
    std::vector<std::uint64_t> values = {
        0,
        1,
        2,
        127,
        128,
        129,
        255,
        256,
        16383,
        16384,
        1ULL << 32,
        ~0ULL,
        ~0ULL - 1,
        0x7FFFFFFFFFFFFFFFULL,
    };
    for (auto v : values) {
        std::vector<std::byte> buf;
        putVarint(buf, v);
        std::span<const std::byte> in = asSpan(buf);
        auto decoded = getVarint(in);
        REQUIRE(decoded.has_value());
        REQUIRE(*decoded == v);
        REQUIRE(in.empty()); // fully consumed.
    }
}

TEST_CASE("varint decode errors on truncated input", "[encode]") {
    std::vector<std::byte> buf;
    putVarint(buf, 1ULL << 40); // multi-byte varint.
    buf.pop_back();             // truncate the last (terminating) byte.
    std::span<const std::byte> in = asSpan(buf);
    auto decoded = getVarint(in);
    REQUIRE_FALSE(decoded.has_value());
    REQUIRE(decoded.error() == DecodeError::UnexpectedEof);
}

TEST_CASE("varint decode errors on an overlong / overflowing encoding", "[encode]") {
    // 10 continuation bytes with a nonzero high payload on the 10th: must
    // report overflow, not silently wrap or read OOB.
    std::vector<std::byte> buf(10, std::byte{0xFF});
    std::span<const std::byte> in = asSpan(buf);
    auto decoded = getVarint(in);
    REQUIRE_FALSE(decoded.has_value());
    REQUIRE(decoded.error() == DecodeError::VarintOverflow);
}

TEST_CASE("bytes round-trip, including empty strings", "[encode]") {
    for (std::string_view s :
         {std::string_view{""}, std::string_view{"a"}, std::string_view{"hello world"}}) {
        std::vector<std::byte> buf;
        putBytes(buf, s);
        std::span<const std::byte> in = asSpan(buf);
        auto decoded = getBytes(in);
        REQUIRE(decoded.has_value());
        REQUIRE(*decoded == s);
        REQUIRE(in.empty());
    }
}

TEST_CASE("bytes decode errors when the claimed length exceeds the buffer", "[encode]") {
    std::vector<std::byte> buf;
    putVarint(buf, 1000);          // claim 1000 bytes follow.
    buf.push_back(std::byte{'x'}); // but only supply 1.
    std::span<const std::byte> in = asSpan(buf);
    auto decoded = getBytes(in);
    REQUIRE_FALSE(decoded.has_value());
    REQUIRE(decoded.error() == DecodeError::UnexpectedEof);
}

TEST_CASE("InsertOp round-trips", "[encode]") {
    Op op = InsertOp{
        .id = Id{7, 3},
        .originLeft = Id{1, 0},
        .originRight = std::nullopt,
        .content = "hello",
    };
    auto bytes = encodeOp(op);
    auto decoded = decodeOp(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(*decoded == op);
}

TEST_CASE("InsertOp with both origins null round-trips", "[encode]") {
    Op op = InsertOp{
        .id = Id{0, 0}, .originLeft = std::nullopt, .originRight = std::nullopt, .content = "x"};
    auto bytes = encodeOp(op);
    auto decoded = decodeOp(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(*decoded == op);
}

TEST_CASE("DeleteOp round-trips", "[encode]") {
    Op op = DeleteOp{.targetStart = Id{2, 5}, .len = 3, .opId = Id{9, 100}};
    auto bytes = encodeOp(op);
    auto decoded = decodeOp(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(*decoded == op);
}

TEST_CASE("decodeOp rejects an empty buffer", "[encode]") {
    auto decoded = decodeOp(std::span<const std::byte>{});
    REQUIRE_FALSE(decoded.has_value());
    REQUIRE(decoded.error() == DecodeError::UnexpectedEof);
}

TEST_CASE("decodeOp rejects an invalid tag byte", "[encode]") {
    std::vector<std::byte> buf{std::byte{42}};
    auto decoded = decodeOp(buf);
    REQUIRE_FALSE(decoded.has_value());
    REQUIRE(decoded.error() == DecodeError::InvalidTag);
}

TEST_CASE("decodeOp rejects trailing garbage after a complete op", "[encode]") {
    Op op = DeleteOp{.targetStart = Id{2, 5}, .len = 3, .opId = Id{9, 100}};
    auto bytes = encodeOp(op);
    bytes.push_back(std::byte{0xAB});
    auto decoded = decodeOp(bytes);
    REQUIRE_FALSE(decoded.has_value());
    REQUIRE(decoded.error() == DecodeError::TrailingBytes);
}

TEST_CASE("decodeOp never throws on arbitrary truncations of a valid encoding", "[encode]") {
    Op op = InsertOp{
        .id = Id{7, 3}, .originLeft = Id{1, 0}, .originRight = Id{4, 9}, .content = "hello world"};
    auto full = encodeOp(op);
    for (std::size_t len = 0; len < full.size(); ++len) {
        std::vector<std::byte> truncated(full.begin(),
                                         full.begin() + static_cast<std::ptrdiff_t>(len));
        auto decoded = decodeOp(truncated); // must not throw / crash / UB, whatever the result.
        // Truncations either fail to decode, or (rarely, e.g. a shorter valid
        // varint prefix) decode to *something* -- both are acceptable; the
        // only failure mode we forbid is a crash, which Catch2/ASan would
        // catch by this point.
        (void)decoded;
    }
}

TEST_CASE("StateVector round-trips, including empty", "[encode]") {
    StateVector sv;
    {
        auto bytes = encodeStateVector(sv);
        auto decoded = decodeStateVector(bytes);
        REQUIRE(decoded.has_value());
        REQUIRE(decoded->empty());
    }

    sv[1] = 10;
    sv[42] = 0;
    sv[1000000] = 999;
    auto bytes = encodeStateVector(sv);
    auto decoded = decodeStateVector(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(*decoded == sv);
}

TEST_CASE("decodeStateVector rejects a hostile huge count", "[encode]") {
    std::vector<std::byte> buf;
    putVarint(buf, ~0ULL); // claims ~2^64 entries.
    auto decoded = decodeStateVector(buf);
    REQUIRE_FALSE(decoded.has_value());
    REQUIRE(decoded.error() == DecodeError::UnexpectedEof);
}

TEST_CASE("Snapshot round-trips a small document", "[encode]") {
    Snapshot snap;
    snap.agent = 5;
    snap.items = {
        Item{.content = "a",
             .id = Id{5, 0},
             .originLeft = std::nullopt,
             .originRight = std::nullopt,
             .deleted = false},
        Item{.content = "b",
             .id = Id{5, 1},
             .originLeft = Id{5, 0},
             .originRight = std::nullopt,
             .deleted = true},
    };
    // Deliberately includes an entry (agent 9) that authored no Item in
    // `items` at all -- e.g. a replica that only ever deleted someone
    // else's characters -- exactly the case that makes `stateVector` non-
    // derivable from `items` alone (see the field's doc comment in
    // encode.h).
    snap.stateVector = {{5, 1}, {9, 3}};
    auto bytes = encodeSnapshot(snap);
    auto decoded = decodeSnapshot(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(*decoded == snap);
}

TEST_CASE("Snapshot round-trips an empty state vector", "[encode]") {
    Snapshot snap;
    snap.agent = 1;
    auto bytes = encodeSnapshot(snap);
    auto decoded = decodeSnapshot(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(*decoded == snap);
    REQUIRE(decoded->stateVector.empty());
}

TEST_CASE("decodeSnapshot rejects a hostile huge item count", "[encode]") {
    std::vector<std::byte> buf;
    putVarint(buf, 3);     // agent
    putVarint(buf, ~0ULL); // claims ~2^64 items.
    auto decoded = decodeSnapshot(buf);
    REQUIRE_FALSE(decoded.has_value());
    REQUIRE(decoded.error() == DecodeError::UnexpectedEof);
}
