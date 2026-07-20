#include "anchor.h"
#include "document.h"
#include "fake_brain.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>

using namespace agent;

namespace {

DocView viewOf(const crdt::Document& doc) {
    return DocView{.text = doc.text(), .items = &doc.items()};
}

bool anyReplacementEquals(const std::vector<Proposal>& proposals, const std::string& replacement) {
    return std::any_of(proposals.begin(), proposals.end(), [&](const Proposal& p) {
        return p.replacement == replacement;
    });
}

const Proposal* findByReplacement(const std::vector<Proposal>& proposals,
                                  const std::string& replacement) {
    for (const Proposal& p : proposals) {
        if (p.replacement == replacement)
            return &p;
    }
    return nullptr;
}

} // namespace

TEST_CASE("FakeBrain: fixes a fixed-table typo with correctly resolved anchors",
          "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0, "I saw teh cat");

    FakeBrain brain;
    const std::vector<Proposal> proposals = brain.propose(viewOf(doc));

    const Proposal* p = findByReplacement(proposals, "the");
    REQUIRE(p != nullptr);
    CHECK(p->originalText == "teh");
    CHECK(!p->rationale.empty());

    // Anchors must resolve back to exactly where "teh" sits in the document.
    const std::size_t start = crdt::resolveAnchorToVisibleIndex(doc.items(), p->anchorStart);
    const std::size_t end = crdt::resolveAnchorToVisibleIndex(doc.items(), p->anchorEnd);
    CHECK(doc.text().substr(start, end - start) == "teh");
}

TEST_CASE("FakeBrain: 'adn' inside a larger identifier is not flagged", "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0,
                    "the badnews travels fast"); // "adn" appears inside "badnews", not standalone.
    FakeBrain brain;
    const auto proposals = brain.propose(viewOf(doc));
    CHECK(proposals.empty());
}

TEST_CASE("FakeBrain: an already-correct document produces no proposals (self-correcting)",
          "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0, "The cat sat on the mat.");
    FakeBrain brain;
    CHECK(brain.propose(viewOf(doc)).empty());
}

TEST_CASE("FakeBrain: collapses a doubled word", "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0, "I saw the the cat");
    FakeBrain brain;
    const auto proposals = brain.propose(viewOf(doc));

    const Proposal* p = findByReplacement(proposals, "the");
    REQUIRE(p != nullptr);
    CHECK(p->originalText == "the the");

    const std::size_t start = crdt::resolveAnchorToVisibleIndex(doc.items(), p->anchorStart);
    const std::size_t end = crdt::resolveAnchorToVisibleIndex(doc.items(), p->anchorEnd);
    CHECK(doc.text().substr(start, end - start) == "the the");
}

TEST_CASE("FakeBrain: does not flag two DIFFERENT adjacent words as doubled",
          "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0, "the cat sat");
    FakeBrain brain;
    const auto proposals = brain.propose(viewOf(doc));
    CHECK_FALSE(anyReplacementEquals(proposals, "the"));
    CHECK_FALSE(anyReplacementEquals(proposals, "cat"));
}

TEST_CASE("FakeBrain: flags a TODO line missing a colon with a pure insertion",
          "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0, "TODO fix this later");
    FakeBrain brain;
    const auto proposals = brain.propose(viewOf(doc));

    const Proposal* p = findByReplacement(proposals, ":");
    REQUIRE(p != nullptr);
    CHECK(p->originalText.empty());        // pure insertion -- nothing removed.
    CHECK(p->anchorStart == p->anchorEnd); // zero-width range.

    const std::size_t idx = crdt::resolveAnchorToVisibleIndex(doc.items(), p->anchorStart);
    CHECK(idx == 4); // right after "TODO".
}

TEST_CASE("FakeBrain: a TODO already followed by a colon is not re-flagged",
          "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0, "TODO: fix this later");
    FakeBrain brain;
    const auto proposals = brain.propose(viewOf(doc));
    CHECK_FALSE(anyReplacementEquals(proposals, ":"));
}

TEST_CASE("FakeBrain: completes a truncated Lorem ipsum placeholder", "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0, "Lorem ipsum is placeholder text.");
    FakeBrain brain;
    const auto proposals = brain.propose(viewOf(doc));

    const Proposal* p = findByReplacement(proposals, " dolor sit amet");
    REQUIRE(p != nullptr);
    CHECK(p->originalText.empty()); // pure insertion.
}

TEST_CASE("FakeBrain: an already-completed Lorem ipsum phrase is not re-proposed",
          "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0, "Lorem ipsum dolor sit amet, consectetur adipiscing elit.");
    FakeBrain brain;
    const auto proposals = brain.propose(viewOf(doc));
    CHECK_FALSE(anyReplacementEquals(proposals, " dolor sit amet"));
}

TEST_CASE("FakeBrain: propose() is a pure function of the current document -- repeated calls on "
          "an unchanged document return equal results",
          "[agent][fake_brain]") {
    crdt::Document doc(1);
    doc.localInsert(0, "TODO teh the thing");
    FakeBrain brain;
    const auto first = brain.propose(viewOf(doc));
    const auto second = brain.propose(viewOf(doc));
    REQUIRE(first.size() == second.size());
    for (std::size_t i = 0; i < first.size(); ++i)
        CHECK(first[i] == second[i]);
}

TEST_CASE("FakeBrain: an empty document produces no proposals", "[agent][fake_brain]") {
    crdt::Document doc(1);
    FakeBrain brain;
    CHECK(brain.propose(viewOf(doc)).empty());
}
