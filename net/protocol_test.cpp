#include "protocol.h"

#include <catch2/catch_test_macros.hpp>

using namespace net;

namespace {

crdt::Op makeInsert() {
    return crdt::Op{crdt::InsertOp{
        .id = crdt::Id{1, 0},
        .originLeft = std::nullopt,
        .originRight = std::nullopt,
        .content = "hello",
    }};
}

crdt::Op makeDelete() {
    return crdt::Op{crdt::DeleteOp{
        .targetStart = crdt::Id{1, 0},
        .len = 3,
        .opId = crdt::Id{2, 5},
    }};
}

} // namespace

// ---- Control messages ----------------------------------------------------

TEST_CASE("Hello round-trips through encode/decode", "[protocol][control]") {
    Hello hello{
        .protocolVersion = kProtocolVersion,
        .docName = "my-doc",
        .clientName = "alice",
        .agentId = 0xDEADBEEFu,
    };
    const auto encoded = encodeControl(ControlMessage{hello});
    const auto decoded = decodeControl(encoded);
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<Hello>(*decoded));
    CHECK(std::get<Hello>(*decoded) == hello);
}

TEST_CASE("Welcome round-trips", "[protocol][control]") {
    Welcome w{.agentId = 42, .roomInfo = "3 members", .colorIndex = 5};
    const auto decoded = decodeControl(encodeControl(ControlMessage{w}));
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<Welcome>(*decoded));
    CHECK(std::get<Welcome>(*decoded) == w);
}

TEST_CASE("Reject round-trips", "[protocol][control]") {
    Reject r{.reason = "protocol version mismatch"};
    const auto decoded = decodeControl(encodeControl(ControlMessage{r}));
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<Reject>(*decoded));
    CHECK(std::get<Reject>(*decoded) == r);
}

TEST_CASE("decodeControl rejects an empty buffer", "[protocol][control]") {
    const auto decoded = decodeControl(std::span<const std::byte>{});
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == ProtocolError::UnexpectedEof);
}

TEST_CASE("decodeControl rejects an unknown sub-type tag", "[protocol][control]") {
    std::vector<std::byte> bytes{std::byte{99}};
    const auto decoded = decodeControl(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == ProtocolError::InvalidTag);
}

TEST_CASE("decodeControl rejects trailing bytes", "[protocol][control]") {
    auto bytes = encodeControl(ControlMessage{Reject{.reason = "x"}});
    bytes.push_back(std::byte{0xFF});
    const auto decoded = decodeControl(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == ProtocolError::TrailingBytes);
}

// ---- Sync messages ---------------------------------------------------

TEST_CASE("SyncStep1 round-trips an empty and non-empty state vector", "[protocol][sync]") {
    {
        SyncStep1 s1{.stateVector = {}};
        const auto decoded = decodeSync(encodeSync(SyncMessage{s1}));
        REQUIRE(decoded.has_value());
        REQUIRE(std::holds_alternative<SyncStep1>(*decoded));
        CHECK(std::get<SyncStep1>(*decoded) == s1);
    }
    {
        SyncStep1 s1{.stateVector = {{1, 5}, {2, 10}}};
        const auto decoded = decodeSync(encodeSync(SyncMessage{s1}));
        REQUIRE(decoded.has_value());
        REQUIRE(std::holds_alternative<SyncStep1>(*decoded));
        CHECK(std::get<SyncStep1>(*decoded) == s1);
    }
}

TEST_CASE("SyncStep2 round-trips a list of mixed ops", "[protocol][sync]") {
    SyncStep2 s2{.ops = {makeInsert(), makeDelete(), makeInsert()}};
    const auto decoded = decodeSync(encodeSync(SyncMessage{s2}));
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<SyncStep2>(*decoded));
    CHECK(std::get<SyncStep2>(*decoded) == s2);
}

TEST_CASE("SyncStep2 round-trips zero ops", "[protocol][sync]") {
    SyncStep2 s2{.ops = {}};
    const auto decoded = decodeSync(encodeSync(SyncMessage{s2}));
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<SyncStep2>(*decoded));
    CHECK(std::get<SyncStep2>(*decoded).ops.empty());
}

TEST_CASE("Update round-trips a single op", "[protocol][sync]") {
    Update u{.ops = {makeInsert()}};
    const auto decoded = decodeSync(encodeSync(SyncMessage{u}));
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<Update>(*decoded));
    CHECK(std::get<Update>(*decoded) == u);
}

TEST_CASE("decodeSync rejects an unknown sub-type tag", "[protocol][sync]") {
    std::vector<std::byte> bytes{std::byte{7}};
    const auto decoded = decodeSync(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == ProtocolError::InvalidTag);
}

TEST_CASE("decodeSync rejects a SyncStep2 claiming more ops than bytes remain",
          "[protocol][sync]") {
    std::vector<std::byte> bytes;
    bytes.push_back(static_cast<std::byte>(SyncType::SyncStep2));
    crdt::putVarint(bytes, 1000000); // absurd op count, far more than remaining bytes.
    const auto decoded = decodeSync(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == ProtocolError::UnexpectedEof);
}

// ---- Whole-frame dispatch -----------------------------------------------

TEST_CASE("decodeFrameContents dispatches Sync and Control correctly", "[protocol][frame]") {
    {
        const auto syncBody = encodeSync(SyncMessage{Update{.ops = {makeInsert()}}});
        std::vector<std::byte> bytes{static_cast<std::byte>(TopType::Sync)};
        bytes.insert(bytes.end(), syncBody.begin(), syncBody.end());
        const auto decoded = decodeFrameContents(bytes);
        REQUIRE(decoded.has_value());
        REQUIRE(std::holds_alternative<SyncMessage>(*decoded));
    }
    {
        const auto controlBody = encodeControl(ControlMessage{Welcome{.agentId = 1}});
        std::vector<std::byte> bytes{static_cast<std::byte>(TopType::Control)};
        bytes.insert(bytes.end(), controlBody.begin(), controlBody.end());
        const auto decoded = decodeFrameContents(bytes);
        REQUIRE(decoded.has_value());
        REQUIRE(std::holds_alternative<ControlMessage>(*decoded));
    }
}

TEST_CASE("decodeFrameContents dispatches Suggestion to a real SuggestionMessage",
          "[protocol][frame]") {
    const Withdraw withdraw{.suggestionId = 42, .agentClientId = 7};
    const auto body = encodeSuggestion(SuggestionMessage{withdraw});
    std::vector<std::byte> bytes{static_cast<std::byte>(TopType::Suggestion)};
    bytes.insert(bytes.end(), body.begin(), body.end());

    const auto decoded = decodeFrameContents(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<SuggestionMessage>(*decoded));
    const auto& msg = std::get<SuggestionMessage>(*decoded);
    REQUIRE(std::holds_alternative<Withdraw>(msg));
    CHECK(std::get<Withdraw>(msg) == withdraw);
}

TEST_CASE("decodeFrameContents dispatches Awareness to a real AwarenessMessage",
          "[protocol][frame]") {
    const AwarenessMessage msg{
        .entries = {AwarenessEntry{
            .clientId = 7,
            .clock = 1,
            .state = AwarenessState{.name = "alice",
                                    .colorIndex = 2,
                                    .cursor = {.anchor = std::nullopt, .head = std::nullopt}},
        }}};
    const auto body = encodeAwareness(msg);
    std::vector<std::byte> bytes{static_cast<std::byte>(TopType::Awareness)};
    bytes.insert(bytes.end(), body.begin(), body.end());

    const auto decoded = decodeFrameContents(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<AwarenessMessage>(*decoded));
    CHECK(std::get<AwarenessMessage>(*decoded) == msg);
}

TEST_CASE("decodeFrameContents surfaces a malformed Awareness body as a ProtocolError",
          "[protocol][frame]") {
    // A single 0xFF byte is a truncated varint (continuation bit set, no
    // following byte) -- must come back as a clean ProtocolError, not throw
    // or otherwise misbehave.
    std::vector<std::byte> bytes{static_cast<std::byte>(TopType::Awareness), std::byte{0xFF}};
    const auto decoded = decodeFrameContents(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == ProtocolError::UnexpectedEof);
}

TEST_CASE("decodeFrameContents rejects an empty buffer", "[protocol][frame]") {
    const auto decoded = decodeFrameContents(std::span<const std::byte>{});
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == ProtocolError::FrameEmpty);
}

TEST_CASE("decodeFrameContents rejects an out-of-range top type", "[protocol][frame]") {
    std::vector<std::byte> bytes{std::byte{200}};
    const auto decoded = decodeFrameContents(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == ProtocolError::InvalidTag);
}

TEST_CASE("encodeFrame prefixes a correct 4-byte little-endian length", "[protocol][frame]") {
    std::vector<std::byte> body{std::byte{1}, std::byte{2}, std::byte{3}};
    const auto frame = encodeFrame(TopType::Control, body);
    REQUIRE(frame.size() == 4 + 1 + body.size()); // length + topType + body
    // length = 1 (topType) + 3 (body) = 4, little-endian.
    CHECK(frame[0] == std::byte{4});
    CHECK(frame[1] == std::byte{0});
    CHECK(frame[2] == std::byte{0});
    CHECK(frame[3] == std::byte{0});
    CHECK(frame[4] == static_cast<std::byte>(TopType::Control));
}

TEST_CASE("encodeFrame then decodeFrameContents on the post-length bytes round-trips",
          "[protocol][frame]") {
    Hello hello{.docName = "d", .clientName = "c", .agentId = 7};
    const auto controlBody = encodeControl(ControlMessage{hello});
    const auto frame = encodeFrame(TopType::Control, controlBody);

    // Strip the 4-byte length prefix, exactly what framing.cpp's reader
    // hands to decodeFrameContents after doing the real socket read.
    std::span<const std::byte> afterLength{frame.data() + 4, frame.size() - 4};
    const auto decoded = decodeFrameContents(afterLength);
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<ControlMessage>(*decoded));
    REQUIRE(std::holds_alternative<Hello>(std::get<ControlMessage>(*decoded)));
    CHECK(std::get<Hello>(std::get<ControlMessage>(*decoded)) == hello);
}
