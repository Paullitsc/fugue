#include "anchor.h"

#include <catch2/catch_test_macros.hpp>

using namespace crdt;

namespace {

Item liveItem(std::uint64_t agent, std::uint64_t seq, std::string content) {
    return Item{
        .content = std::move(content),
        .id = Id{agent, seq},
        .originLeft = std::nullopt,
        .originRight = std::nullopt,
        .deleted = false,
    };
}

Item tombstone(std::uint64_t agent, std::uint64_t seq, std::string content) {
    Item it = liveItem(agent, seq, std::move(content));
    it.deleted = true;
    return it;
}

} // namespace

TEST_CASE("resolveAnchorToVisibleIndex: END (nullopt) is the document length", "[anchor][crdt]") {
    std::vector<Item> items = {
        liveItem(1, 0, "a"),
        liveItem(1, 1, "b"),
        tombstone(1, 2, "c"),
        liveItem(1, 3, "d"),
    };
    CHECK(resolveAnchorToVisibleIndex(items, std::nullopt) == 3); // a, b, d are live.
}

TEST_CASE("resolveAnchorToVisibleIndex: END on an empty document is 0", "[anchor][crdt]") {
    std::vector<Item> items;
    CHECK(resolveAnchorToVisibleIndex(items, std::nullopt) == 0);
}

TEST_CASE("resolveAnchorToVisibleIndex: a live anchor resolves to its own position",
          "[anchor][crdt]") {
    std::vector<Item> items = {
        liveItem(1, 0, "a"),
        liveItem(1, 1, "b"),
        liveItem(1, 2, "c"),
    };
    CHECK(resolveAnchorToVisibleIndex(items, Id{1, 0}) == 0);
    CHECK(resolveAnchorToVisibleIndex(items, Id{1, 1}) == 1);
    CHECK(resolveAnchorToVisibleIndex(items, Id{1, 2}) == 2);
}

TEST_CASE("resolveAnchorToVisibleIndex: tombstoned anchor falls back to nearest live successor",
          "[anchor][crdt]") {
    // "ab[c]d" where c (the anchor) has been deleted -- the cursor should
    // resolve to the position where the LIVE 'd' now sits, i.e. still
    // index 2 (a, b precede it; c never counted).
    std::vector<Item> items = {
        liveItem(1, 0, "a"),
        liveItem(1, 1, "b"),
        tombstone(1, 2, "c"), // the anchor -- deleted.
        liveItem(1, 3, "d"),
    };
    CHECK(resolveAnchorToVisibleIndex(items, Id{1, 2}) == 2);
}

TEST_CASE("resolveAnchorToVisibleIndex: tombstoned anchor with nothing live after it is end-of-doc",
          "[anchor][crdt]") {
    std::vector<Item> items = {
        liveItem(1, 0, "a"),
        liveItem(1, 1, "b"),
        tombstone(1, 2, "c"), // the anchor -- deleted, and the LAST item.
    };
    CHECK(resolveAnchorToVisibleIndex(items, Id{1, 2}) == 2);
}

TEST_CASE("resolveAnchorToVisibleIndex: multiple consecutive tombstones after the anchor",
          "[anchor][crdt]") {
    std::vector<Item> items = {
        liveItem(1, 0, "a"),
        tombstone(1, 1, "b"), // anchor.
        tombstone(1, 2, "c"),
        tombstone(1, 3, "d"),
        liveItem(1, 4, "e"),
    };
    CHECK(resolveAnchorToVisibleIndex(items, Id{1, 1}) == 1);
}

TEST_CASE("resolveAnchorToVisibleIndex: unknown id (never seen) resolves to end of document",
          "[anchor][crdt]") {
    std::vector<Item> items = {
        liveItem(1, 0, "a"),
        liveItem(1, 1, "b"),
    };
    CHECK(resolveAnchorToVisibleIndex(items, Id{99, 0}) == 2);
}

TEST_CASE("visibleIndexToAnchor / resolveAnchorToVisibleIndex round-trip for every live position",
          "[anchor][crdt]") {
    std::vector<Item> items = {
        liveItem(1, 0, "a"),
        tombstone(1, 1, "b"),
        liveItem(1, 2, "c"),
        liveItem(1, 3, "d"),
        tombstone(1, 4, "e"),
    };
    // Live text is "acd" -- visible indices 0..3 (3 = END).
    for (std::size_t i = 0; i <= 3; ++i) {
        const std::optional<Id> anchor = visibleIndexToAnchor(items, i);
        CHECK(resolveAnchorToVisibleIndex(items, anchor) == i);
    }
}

TEST_CASE("visibleIndexToAnchor: index at or past the end is END (nullopt)", "[anchor][crdt]") {
    std::vector<Item> items = {liveItem(1, 0, "a")};
    CHECK(visibleIndexToAnchor(items, 1) == std::nullopt);
    CHECK(visibleIndexToAnchor(items, 100) == std::nullopt);
}

TEST_CASE("visibleIndexToAnchor: on an empty document, index 0 is END", "[anchor][crdt]") {
    std::vector<Item> items;
    CHECK(visibleIndexToAnchor(items, 0) == std::nullopt);
}

TEST_CASE("visibleIndexToAnchor skips tombstones when counting", "[anchor][crdt]") {
    std::vector<Item> items = {
        tombstone(1, 0, "x"),
        liveItem(1, 1, "a"),
        tombstone(1, 2, "y"),
        liveItem(1, 3, "b"),
    };
    CHECK(visibleIndexToAnchor(items, 0) == Id{1, 1});
    CHECK(visibleIndexToAnchor(items, 1) == Id{1, 3});
    CHECK(visibleIndexToAnchor(items, 2) == std::nullopt);
}
