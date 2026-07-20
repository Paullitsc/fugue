#include "suggestion.h"

#include <catch2/catch_test_macros.hpp>

using namespace net;

namespace {

crdt::Item
makeItem(crdt::AgentId agent, std::uint64_t seq, std::string content, bool deleted = false) {
    return crdt::Item{
        .content = std::move(content),
        .id = crdt::Id{agent, seq},
        .originLeft = std::nullopt,
        .originRight = std::nullopt,
        .deleted = deleted,
    };
}

Propose makePropose(SuggestionId id, std::string replacement = "the") {
    return Propose{
        .suggestionId = id,
        .agentClientId = 999,
        .anchorStart = crdt::Id{1, 0},
        .anchorEnd = crdt::Id{1, 3},
        .originalText = "teh",
        .replacement = std::move(replacement),
        .rationale = "typo fix",
    };
}

} // namespace

// ---- Wire encode/decode ---------------------------------------------------

TEST_CASE("Propose round-trips with both anchors present", "[suggestion][encode]") {
    const Propose p = makePropose(42);
    const auto decoded = decodeSuggestion(encodeSuggestion(SuggestionMessage{p}));
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<Propose>(*decoded));
    CHECK(std::get<Propose>(*decoded) == p);
}

TEST_CASE("Propose round-trips with END anchors (nullopt)", "[suggestion][encode]") {
    Propose p = makePropose(7);
    p.anchorStart = std::nullopt;
    p.anchorEnd = std::nullopt;
    p.originalText = "";
    p.replacement = " appended";
    const auto decoded = decodeSuggestion(encodeSuggestion(SuggestionMessage{p}));
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<Propose>(*decoded));
    CHECK(std::get<Propose>(*decoded) == p);
}

TEST_CASE("Withdraw round-trips", "[suggestion][encode]") {
    const Withdraw w{.suggestionId = 5, .agentClientId = 100};
    const auto decoded = decodeSuggestion(encodeSuggestion(SuggestionMessage{w}));
    REQUIRE(decoded.has_value());
    REQUIRE(std::holds_alternative<Withdraw>(*decoded));
    CHECK(std::get<Withdraw>(*decoded) == w);
}

TEST_CASE("Resolved round-trips both outcomes", "[suggestion][encode]") {
    {
        const Resolved r{.suggestionId = 1, .outcome = ResolvedOutcome::Accepted};
        const auto decoded = decodeSuggestion(encodeSuggestion(SuggestionMessage{r}));
        REQUIRE(decoded.has_value());
        REQUIRE(std::holds_alternative<Resolved>(*decoded));
        CHECK(std::get<Resolved>(*decoded) == r);
    }
    {
        const Resolved r{.suggestionId = 2, .outcome = ResolvedOutcome::Rejected};
        const auto decoded = decodeSuggestion(encodeSuggestion(SuggestionMessage{r}));
        REQUIRE(decoded.has_value());
        REQUIRE(std::holds_alternative<Resolved>(*decoded));
        CHECK(std::get<Resolved>(*decoded) == r);
    }
}

TEST_CASE("decodeSuggestion rejects an empty buffer", "[suggestion][encode]") {
    const auto decoded = decodeSuggestion(std::span<const std::byte>{});
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == crdt::DecodeError::UnexpectedEof);
}

TEST_CASE("decodeSuggestion rejects an unknown sub-type tag", "[suggestion][encode]") {
    std::vector<std::byte> bytes{std::byte{99}};
    const auto decoded = decodeSuggestion(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == crdt::DecodeError::InvalidTag);
}

TEST_CASE("decodeSuggestion rejects trailing bytes after a complete Withdraw",
          "[suggestion][encode]") {
    auto bytes =
        encodeSuggestion(SuggestionMessage{Withdraw{.suggestionId = 1, .agentClientId = 2}});
    bytes.push_back(std::byte{0xFF});
    const auto decoded = decodeSuggestion(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == crdt::DecodeError::TrailingBytes);
}

TEST_CASE("decodeSuggestion rejects an invalid Resolved outcome tag", "[suggestion][encode]") {
    std::vector<std::byte> bytes;
    bytes.push_back(static_cast<std::byte>(SuggestionType::Resolved));
    crdt::putVarint(bytes, 1);     // suggestionId.
    bytes.push_back(std::byte{7}); // invalid outcome -- must be 0 or 1.
    const auto decoded = decodeSuggestion(bytes);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error() == crdt::DecodeError::InvalidTag);
}

TEST_CASE("decodeSuggestion never crashes on arbitrary truncations of a valid Propose encoding",
          "[suggestion][encode][fuzz]") {
    // Same discipline as net/awareness_test.cpp's truncation sweep -- cheap
    // insurance under plain `ctest`, complementing the standalone libFuzzer
    // target (net/fuzz_frame.cpp) which also now exercises decodeSuggestion.
    const Propose p = makePropose(123);
    const auto full = encodeSuggestion(SuggestionMessage{p});
    for (std::size_t len = 0; len < full.size(); ++len) {
        std::vector<std::byte> truncated(full.begin(),
                                         full.begin() + static_cast<std::ptrdiff_t>(len));
        auto decoded = decodeSuggestion(truncated); // must not throw/crash, whatever the result.
        (void)decoded;
    }
}

// ---- SuggestionTable -------------------------------------------------------

TEST_CASE("SuggestionTable: Propose adds an active entry", "[suggestion][table]") {
    SuggestionTable table;
    const Propose p = makePropose(1);
    CHECK(table.receive(SuggestionMessage{p}));
    REQUIRE(table.active().contains(1));
    CHECK(table.active().at(1) == p);
    CHECK(table.order() == std::vector<SuggestionId>{1});
}

TEST_CASE("SuggestionTable: Withdraw removes the entry", "[suggestion][table]") {
    SuggestionTable table;
    table.receive(SuggestionMessage{makePropose(1)});
    CHECK(table.receive(SuggestionMessage{Withdraw{.suggestionId = 1, .agentClientId = 999}}));
    CHECK_FALSE(table.active().contains(1));
    CHECK(table.order().empty());
}

TEST_CASE("SuggestionTable: Resolved removes the entry", "[suggestion][table]") {
    SuggestionTable table;
    table.receive(SuggestionMessage{makePropose(1)});
    CHECK(table.receive(
        SuggestionMessage{Resolved{.suggestionId = 1, .outcome = ResolvedOutcome::Accepted}}));
    CHECK_FALSE(table.active().contains(1));
}

TEST_CASE("SuggestionTable: Withdraw/Resolved for an unknown id is a harmless no-op",
          "[suggestion][table]") {
    SuggestionTable table;
    CHECK_FALSE(
        table.receive(SuggestionMessage{Withdraw{.suggestionId = 999, .agentClientId = 1}}));
    CHECK(table.size() == 0);
}

TEST_CASE("SuggestionTable: order() reflects first-seen insertion order", "[suggestion][table]") {
    SuggestionTable table;
    table.receive(SuggestionMessage{makePropose(3)});
    table.receive(SuggestionMessage{makePropose(1)});
    table.receive(SuggestionMessage{makePropose(2)});
    CHECK(table.order() == std::vector<SuggestionId>{3, 1, 2});

    // Removing the middle one and re-adding a fresh id appends at the end,
    // not back where the removed one was.
    table.receive(SuggestionMessage{Withdraw{.suggestionId = 1, .agentClientId = 1}});
    table.receive(SuggestionMessage{makePropose(4)});
    CHECK(table.order() == std::vector<SuggestionId>{3, 2, 4});
}

TEST_CASE("SuggestionTable: re-Proposing an already-active id updates content without duplicating "
          "order",
          "[suggestion][table]") {
    SuggestionTable table;
    table.receive(SuggestionMessage{makePropose(1, "the")});
    table.receive(SuggestionMessage{makePropose(1, "THE")});
    CHECK(table.order() == std::vector<SuggestionId>{1});
    CHECK(table.active().at(1).replacement == "THE");
}

// ---- checkSuggestionStale ---------------------------------------------------

TEST_CASE("checkSuggestionStale: unchanged text is not stale", "[suggestion][stale]") {
    // Document "teh cat" as 7 single-char items from agent 1, ids 0..6.
    std::vector<crdt::Item> items;
    const std::string text = "teh cat";
    for (std::size_t i = 0; i < text.size(); ++i)
        items.push_back(makeItem(1, i, std::string(1, text[i])));

    // anchorStart = id of 't' (index 0), anchorEnd = id of ' ' (index 3) --
    // i.e. the range [0,3) = "teh".
    const auto check = checkSuggestionStale(items, crdt::Id{1, 0}, crdt::Id{1, 3}, "teh");
    CHECK_FALSE(check.stale);
    CHECK(check.range.startIndex == 0);
    CHECK(check.range.endIndex == 3);
}

TEST_CASE("checkSuggestionStale: a concurrent edit inside the range makes it stale",
          "[suggestion][stale]") {
    std::vector<crdt::Item> items;
    const std::string text = "teh cat";
    for (std::size_t i = 0; i < text.size(); ++i)
        items.push_back(makeItem(1, i, std::string(1, text[i])));

    // Simulate a concurrent edit: someone deleted the 'e' (index 1) since
    // the suggestion was proposed against "teh".
    items[1].deleted = true;

    const auto check = checkSuggestionStale(items, crdt::Id{1, 0}, crdt::Id{1, 3}, "teh");
    CHECK(check.stale); // live text in the resolved range is now "th " != "teh".
}

TEST_CASE("checkSuggestionStale: a fully-deleted range is stale, not silently accepted",
          "[suggestion][stale]") {
    std::vector<crdt::Item> items;
    const std::string text = "teh cat";
    for (std::size_t i = 0; i < text.size(); ++i)
        items.push_back(makeItem(1, i, std::string(1, text[i]), /*deleted=*/i < 3));

    const auto check = checkSuggestionStale(items, crdt::Id{1, 0}, crdt::Id{1, 3}, "teh");
    CHECK(check.stale); // the whole "teh" run is gone; whatever now falls in range isn't it.
}

TEST_CASE("checkSuggestionStale: a pure insertion (start == end) is never stale from unrelated "
          "edits",
          "[suggestion][stale]") {
    std::vector<crdt::Item> items;
    const std::string text = "TODO fix this";
    for (std::size_t i = 0; i < text.size(); ++i)
        items.push_back(makeItem(1, i, std::string(1, text[i])));

    // Insertion point right after "TODO" (index 4), originalText == "" since
    // nothing is being replaced.
    const auto check = checkSuggestionStale(items, crdt::Id{1, 4}, crdt::Id{1, 4}, "");
    CHECK_FALSE(check.stale);
    CHECK(check.range.startIndex == 4);
    CHECK(check.range.endIndex == 4);
}

TEST_CASE("checkSuggestionStale: END anchors (nullopt) resolve to end-of-document",
          "[suggestion][stale]") {
    std::vector<crdt::Item> items;
    const std::string text = "hello";
    for (std::size_t i = 0; i < text.size(); ++i)
        items.push_back(makeItem(1, i, std::string(1, text[i])));

    const auto check = checkSuggestionStale(items, std::nullopt, std::nullopt, "");
    CHECK_FALSE(check.stale);
    CHECK(check.range.startIndex == text.size());
    CHECK(check.range.endIndex == text.size());
}

TEST_CASE("checkSuggestionStale: an anchor this replica has never seen resolves harmlessly and "
          "is caught by the text mismatch, not a crash",
          "[suggestion][stale]") {
    std::vector<crdt::Item> items;
    const std::string text = "hello";
    for (std::size_t i = 0; i < text.size(); ++i)
        items.push_back(makeItem(1, i, std::string(1, text[i])));

    // agent 99's id was never integrated into this replica at all.
    const auto check = checkSuggestionStale(items, crdt::Id{99, 0}, crdt::Id{99, 3}, "xyz");
    CHECK(check.stale); // falls forward to END for both -> empty range != "xyz".
}
