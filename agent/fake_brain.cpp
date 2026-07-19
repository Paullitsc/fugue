#include "fake_brain.h"

#include "anchor.h"

#include <array>
#include <cctype>
#include <optional>
#include <string_view>
#include <utility>

namespace agent {

namespace {

struct TypoRule {
    std::string_view wrong;
    std::string_view right;
};

// A small, fixed table -- deliberately not exhaustive; the point is
// deterministic, reproducible demo/test behavior, not a real spellchecker.
constexpr std::array<TypoRule, 6> kTypoTable = {{
    {"teh", "the"},
    {"adn", "and"},
    {"recieve", "receive"},
    {"seperate", "separate"},
    {"definately", "definitely"},
    {"occured", "occurred"},
}};

bool isWordChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

// True iff `text[pos, pos+needle.size())` is `needle` AND is not adjacent to
// a word character on either side -- a whole-word match, so e.g. the rule
// "adn"->"and" does not fire inside "sandbox".
bool isWholeWordMatchAt(const std::string& text, std::size_t pos, std::string_view needle) {
    if (pos + needle.size() > text.size())
        return false;
    if (text.compare(pos, needle.size(), needle) != 0)
        return false;
    if (pos > 0 && isWordChar(text[pos - 1]))
        return false;
    const std::size_t after = pos + needle.size();
    if (after < text.size() && isWordChar(text[after]))
        return false;
    return true;
}

// All non-overlapping whole-word occurrences of `needle` in `text`, as
// [start, end) byte ranges in scan order.
std::vector<std::pair<std::size_t, std::size_t>> findWholeWordOccurrences(const std::string& text,
                                                                          std::string_view needle) {
    std::vector<std::pair<std::size_t, std::size_t>> hits;
    if (needle.empty())
        return hits;
    std::size_t pos = 0;
    while (pos + needle.size() <= text.size()) {
        const auto found = text.find(needle, pos);
        if (found == std::string::npos)
            break;
        if (isWholeWordMatchAt(text, found, needle)) {
            hits.emplace_back(found, found + needle.size());
            pos = found + needle.size();
        } else {
            pos = found + 1;
        }
    }
    return hits;
}

// Turns a [start, end) byte-offset range in `view.text` into a Proposal,
// resolving anchors via crdt::visibleIndexToAnchor (crdt/anchor.h) against
// `view.items` -- the same Id<->index mapping editor/network_bridge.cpp uses
// for cursor anchors. `view.text` is assumed to be exactly
// crdt::Document::text() (never a windowed substring for FakeBrain -- see
// brain.h's DocView doc comment), so byte offset == visible index directly.
Proposal makeProposal(const DocView& view,
                      std::size_t start,
                      std::size_t end,
                      std::string replacement,
                      std::string rationale) {
    return Proposal{
        .anchorStart = crdt::visibleIndexToAnchor(*view.items, start),
        .anchorEnd = crdt::visibleIndexToAnchor(*view.items, end),
        .originalText = view.text.substr(start, end - start),
        .replacement = std::move(replacement),
        .rationale = std::move(rationale),
    };
}

void proposeTypoFixes(const DocView& view, std::vector<Proposal>& out) {
    for (const TypoRule& rule : kTypoTable) {
        for (const auto& [start, end] : findWholeWordOccurrences(view.text, rule.wrong)) {
            out.push_back(makeProposal(view,
                                       start,
                                       end,
                                       std::string(rule.right),
                                       "Fix common typo: \"" + std::string(rule.wrong) +
                                           "\" -> \"" + std::string(rule.right) + "\""));
        }
    }
}

// Detects two identical whole words separated by nothing but whitespace
// (e.g. "the the cat" -- flags the second "the") and proposes collapsing
// them to one occurrence.
void proposeDoubledWords(const DocView& view, std::vector<Proposal>& out) {
    const std::string& text = view.text;
    std::size_t i = 0;
    std::optional<std::pair<std::size_t, std::size_t>> prevWord;
    while (i < text.size()) {
        if (!isWordChar(text[i])) {
            ++i;
            continue;
        }
        const std::size_t wordStart = i;
        while (i < text.size() && isWordChar(text[i]))
            ++i;
        const std::size_t wordEnd = i;

        if (prevWord) {
            const std::size_t gapStart = prevWord->second;
            const std::size_t gapEnd = wordStart;
            bool onlyWhitespace = gapEnd > gapStart; // must be at least one separating char.
            for (std::size_t g = gapStart; onlyWhitespace && g < gapEnd; ++g)
                onlyWhitespace = std::isspace(static_cast<unsigned char>(text[g])) != 0;

            const std::string_view prevText(text.data() + prevWord->first,
                                            prevWord->second - prevWord->first);
            const std::string_view curText(text.data() + wordStart, wordEnd - wordStart);
            if (onlyWhitespace && prevText == curText) {
                out.push_back(makeProposal(view,
                                           prevWord->first,
                                           wordEnd,
                                           std::string(curText),
                                           "Doubled word: \"" + std::string(curText) + " " +
                                               std::string(curText) + "\" -> \"" +
                                               std::string(curText) + "\""));
                // Don't chain into a triple-match off the collapsed word --
                // start fresh from the word just examined.
                prevWord.reset();
                continue;
            }
        }
        prevWord = {wordStart, wordEnd};
    }
}

// Flags a "TODO" not already followed by a colon by proposing one be
// inserted right after it -- a pure insertion (anchorStart == anchorEnd),
// same shape a "flag this line" suggestion naturally takes.
void proposeTodoFlags(const DocView& view, std::vector<Proposal>& out) {
    for (const auto& [start, end] : findWholeWordOccurrences(view.text, "TODO")) {
        if (end < view.text.size() && view.text[end] == ':')
            continue; // already flagged.
        out.push_back(
            makeProposal(view, end, end, ":", "Flag: TODO items should describe the pending work"));
    }
}

// Completes a truncated "Lorem ipsum" placeholder with the rest of the
// classic phrase, unless it's already there.
void proposeLoremIpsumCompletion(const DocView& view, std::vector<Proposal>& out) {
    static constexpr std::string_view kLorem = "Lorem ipsum";
    static constexpr std::string_view kRest = " dolor sit amet";
    const auto pos = view.text.find(kLorem);
    if (pos == std::string::npos)
        return;
    const std::size_t after = pos + kLorem.size();
    if (view.text.compare(after, kRest.size(), kRest) == 0)
        return; // already completed.
    out.push_back(makeProposal(
        view, after, after, std::string(kRest), "Complete the famous placeholder phrase"));
}

} // namespace

std::vector<Proposal> FakeBrain::propose(const DocView& view) {
    std::vector<Proposal> out;
    if (!view.items)
        return out;

    proposeTypoFixes(view, out);
    proposeDoubledWords(view, out);
    proposeTodoFlags(view, out);
    proposeLoremIpsumCompletion(view, out);
    return out;
}

} // namespace agent
