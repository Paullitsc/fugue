#include "awareness.h"

#include <catch2/catch_test_macros.hpp>
#include <chrono>

using namespace net;
using namespace std::chrono_literals;

namespace {

AwarenessEntry makeEntry(ClientId id, std::uint64_t clock, std::string name) {
    return AwarenessEntry{
        .clientId = id,
        .clock = clock,
        .state =
            AwarenessState{
                .name = std::move(name),
                .colorIndex = 3,
                .cursor = {.anchor = crdt::Id{id, 0}, .head = crdt::Id{id, 0}},
            },
    };
}

// std::span (AwarenessTable::receive's parameter type) has no
// initializer_list constructor in this standard, so route test call sites
// through a std::vector -- which DOES support `{...}` brace-init and
// converts implicitly to the span the real method takes.
bool recv(AwarenessTable& table,
          std::vector<AwarenessEntry> entries,
          std::chrono::steady_clock::time_point now) {
    return table.receive(entries, now);
}

} // namespace

// ---- Wire encode/decode ---------------------------------------------------

TEST_CASE("AwarenessMessage round-trips a live entry", "[awareness][encode]") {
    AwarenessMessage msg{.entries = {makeEntry(11, 5, "alice")}};
    const auto decoded = decodeAwareness(encodeAwareness(msg));
    REQUIRE(decoded.has_value());
    CHECK(*decoded == msg);
}

TEST_CASE("AwarenessMessage round-trips an offline (state=null) entry", "[awareness][encode]") {
    AwarenessMessage msg{
        .entries = {AwarenessEntry{.clientId = 11, .clock = 9, .state = std::nullopt}}};
    const auto decoded = decodeAwareness(encodeAwareness(msg));
    REQUIRE(decoded.has_value());
    CHECK(*decoded == msg);
    CHECK_FALSE(decoded->entries.front().state.has_value());
}

TEST_CASE("AwarenessMessage round-trips multiple entries and END cursors", "[awareness][encode]") {
    AwarenessMessage msg{
        .entries = {
            makeEntry(1, 1, "a"),
            AwarenessEntry{.clientId = 2,
                           .clock = 1,
                           .state =
                               AwarenessState{
                                   .name = "b",
                                   .colorIndex = 0,
                                   .cursor = {.anchor = std::nullopt, .head = std::nullopt},
                               }},
            AwarenessEntry{.clientId = 3, .clock = 1, .state = std::nullopt},
        }};
    const auto decoded = decodeAwareness(encodeAwareness(msg));
    REQUIRE(decoded.has_value());
    CHECK(*decoded == msg);
}

TEST_CASE("AwarenessMessage round-trips zero entries", "[awareness][encode]") {
    AwarenessMessage msg{};
    const auto decoded = decodeAwareness(encodeAwareness(msg));
    REQUIRE(decoded.has_value());
    CHECK(decoded->entries.empty());
}

TEST_CASE("decodeAwareness rejects a hostile huge entry count", "[awareness][encode]") {
    std::vector<std::byte> bytes;
    crdt::putVarint(bytes, ~0ULL);
    const auto decoded = decodeAwareness(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == crdt::DecodeError::UnexpectedEof);
}

TEST_CASE("decodeAwareness rejects trailing garbage after a complete message",
          "[awareness][encode]") {
    auto bytes = encodeAwareness(AwarenessMessage{.entries = {makeEntry(1, 1, "a")}});
    bytes.push_back(std::byte{0xAB});
    const auto decoded = decodeAwareness(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == crdt::DecodeError::TrailingBytes);
}

TEST_CASE("decodeAwareness rejects an invalid state-presence tag", "[awareness][encode]") {
    std::vector<std::byte> bytes;
    crdt::putVarint(bytes, 1);     // one entry.
    crdt::putVarint(bytes, 1);     // clientId.
    crdt::putVarint(bytes, 1);     // clock.
    bytes.push_back(std::byte{7}); // invalid tag -- must be 0 or 1.
    const auto decoded = decodeAwareness(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == crdt::DecodeError::InvalidTag);
}

TEST_CASE("decodeAwareness never crashes on arbitrary truncations of a valid encoding",
          "[awareness][encode][fuzz]") {
    // Same discipline as tests/encode_test.cpp's decodeOp truncation sweep
    // and net/fuzz_frame.cpp's libFuzzer target -- the standalone libFuzzer
    // harness (net/fuzz_frame.cpp) covers this decoder too, since it's now
    // reachable through decodeFrameContents, but this deterministic sweep
    // is cheap insurance under plain `ctest` too, no clang/sanitizer build
    // required to run it.
    AwarenessMessage msg{
        .entries = {makeEntry(7, 3, "alice"),
                    AwarenessEntry{.clientId = 8, .clock = 1, .state = std::nullopt}}};
    const auto full = encodeAwareness(msg);
    for (std::size_t len = 0; len < full.size(); ++len) {
        std::vector<std::byte> truncated(full.begin(),
                                         full.begin() + static_cast<std::ptrdiff_t>(len));
        auto decoded = decodeAwareness(truncated); // must not throw/crash, whatever the result.
        (void)decoded;
    }
}

// ---- AwarenessTable: LWW / timeout / null-removal --------------------------

TEST_CASE("AwarenessTable: a newer clock replaces the entry", "[awareness][table]") {
    AwarenessTable table;
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(recv(table, {makeEntry(1, 1, "alice")}, t0));
    REQUIRE(table.liveEntries().contains(1));
    CHECK(table.liveEntries().at(1).state->name == "alice");

    CHECK(recv(table, {makeEntry(1, 2, "alice-moved")}, t0));
    CHECK(table.liveEntries().at(1).state->name == "alice-moved");
    CHECK(table.size() == 1);
}

TEST_CASE("AwarenessTable: a stale (older or equal) clock is ignored", "[awareness][table]") {
    AwarenessTable table;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(recv(table, {makeEntry(1, 5, "alice")}, t0));

    // Strictly older clock: dropped.
    CHECK_FALSE(recv(table, {makeEntry(1, 3, "should-be-ignored")}, t0));
    CHECK(table.liveEntries().at(1).state->name == "alice");

    // Equal clock (a duplicate/replayed frame): also dropped, not treated
    // as "newer."
    CHECK_FALSE(recv(table, {makeEntry(1, 5, "also-ignored")}, t0));
    CHECK(table.liveEntries().at(1).state->name == "alice");
}

TEST_CASE("AwarenessTable: state=null (clock newer) removes the entry", "[awareness][table]") {
    AwarenessTable table;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(recv(table, {makeEntry(1, 1, "alice")}, t0));
    REQUIRE(table.liveEntries().contains(1));

    const AwarenessEntry offline{.clientId = 1, .clock = 2, .state = std::nullopt};
    CHECK(recv(table, {offline}, t0));
    CHECK_FALSE(table.liveEntries().contains(1));
    CHECK(table.size() == 0);
}

TEST_CASE("AwarenessTable: a stale null (older clock) does not remove a live entry",
          "[awareness][table]") {
    AwarenessTable table;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(recv(table, {makeEntry(1, 5, "alice")}, t0));

    const AwarenessEntry staleOffline{.clientId = 1, .clock = 2, .state = std::nullopt};
    CHECK_FALSE(recv(table, {staleOffline}, t0));
    CHECK(table.liveEntries().contains(1));
}

TEST_CASE("AwarenessTable: independent clients don't interfere", "[awareness][table]") {
    AwarenessTable table;
    const auto t0 = std::chrono::steady_clock::now();
    recv(table, {makeEntry(1, 1, "alice"), makeEntry(2, 1, "bob")}, t0);
    CHECK(table.size() == 2);

    const AwarenessEntry aliceOffline{.clientId = 1, .clock = 2, .state = std::nullopt};
    recv(table, {aliceOffline}, t0);
    CHECK(table.size() == 1);
    CHECK(table.liveEntries().contains(2));
    CHECK_FALSE(table.liveEntries().contains(1));
}

TEST_CASE("AwarenessTable: sweepExpired drops entries idle past the timeout",
          "[awareness][table]") {
    AwarenessTable table;
    const auto t0 = std::chrono::steady_clock::now();
    recv(table, {makeEntry(1, 1, "alice")}, t0);

    // Just under the timeout: still alive.
    CHECK_FALSE(table.sweepExpired(t0 + kAwarenessTimeout - 1s));
    CHECK(table.liveEntries().contains(1));

    // Past the timeout: swept.
    CHECK(table.sweepExpired(t0 + kAwarenessTimeout + 1s));
    CHECK_FALSE(table.liveEntries().contains(1));
    CHECK(table.size() == 0);
}

TEST_CASE("AwarenessTable: a heartbeat resend before the timeout keeps the entry alive",
          "[awareness][table]") {
    AwarenessTable table;
    const auto t0 = std::chrono::steady_clock::now();
    recv(table, {makeEntry(1, 1, "alice")}, t0);

    // A heartbeat (same content, newer clock) partway through the timeout
    // window refreshes the idle timer.
    const auto t1 = t0 + kAwarenessTimeout - 1s;
    recv(table, {makeEntry(1, 2, "alice")}, t1);

    // Now well past the ORIGINAL timeout deadline, but well within the
    // timeout of the heartbeat -- must still be alive.
    CHECK_FALSE(table.sweepExpired(t0 + kAwarenessTimeout + 5s));
    CHECK(table.liveEntries().contains(1));
}

TEST_CASE("AwarenessTable: receive() returns false when nothing actually changed",
          "[awareness][table]") {
    AwarenessTable table;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(recv(table, {makeEntry(1, 1, "alice")}, t0));
    // Re-receiving the exact same (clientId, clock) pair a second time
    // isn't "newer" (clock must be STRICTLY greater), so it's dropped --
    // covered already above, but also assert the "identical content, newer
    // clock" case is still reported as changed=true (clock genuinely
    // advanced, even if the visible content is byte-identical) since
    // that's what keeps the idle timer honest.
    CHECK(recv(table, {makeEntry(1, 2, "alice")}, t0));
}
