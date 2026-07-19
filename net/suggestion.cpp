#include "suggestion.h"

#include <utility>

namespace net {

namespace {

void putProposeBody(std::vector<std::byte>& out, const Propose& p) {
    crdt::putVarint(out, p.suggestionId);
    crdt::putVarint(out, p.agentClientId);
    crdt::putOptionalId(out, p.anchorStart);
    crdt::putOptionalId(out, p.anchorEnd);
    crdt::putBytes(out, p.originalText);
    crdt::putBytes(out, p.replacement);
    crdt::putBytes(out, p.rationale);
}

std::expected<Propose, crdt::DecodeError> getProposeBody(std::span<const std::byte>& in) {
    auto suggestionId = crdt::getVarint(in);
    if (!suggestionId)
        return std::unexpected(suggestionId.error());
    auto agentClientId = crdt::getVarint(in);
    if (!agentClientId)
        return std::unexpected(agentClientId.error());
    auto anchorStart = crdt::getOptionalId(in);
    if (!anchorStart)
        return std::unexpected(anchorStart.error());
    auto anchorEnd = crdt::getOptionalId(in);
    if (!anchorEnd)
        return std::unexpected(anchorEnd.error());
    auto originalText = crdt::getBytes(in);
    if (!originalText)
        return std::unexpected(originalText.error());
    auto replacement = crdt::getBytes(in);
    if (!replacement)
        return std::unexpected(replacement.error());
    auto rationale = crdt::getBytes(in);
    if (!rationale)
        return std::unexpected(rationale.error());
    return Propose{
        .suggestionId = *suggestionId,
        .agentClientId = *agentClientId,
        .anchorStart = *anchorStart,
        .anchorEnd = *anchorEnd,
        .originalText = std::move(*originalText),
        .replacement = std::move(*replacement),
        .rationale = std::move(*rationale),
    };
}

void putWithdrawBody(std::vector<std::byte>& out, const Withdraw& w) {
    crdt::putVarint(out, w.suggestionId);
    crdt::putVarint(out, w.agentClientId);
}

std::expected<Withdraw, crdt::DecodeError> getWithdrawBody(std::span<const std::byte>& in) {
    auto suggestionId = crdt::getVarint(in);
    if (!suggestionId)
        return std::unexpected(suggestionId.error());
    auto agentClientId = crdt::getVarint(in);
    if (!agentClientId)
        return std::unexpected(agentClientId.error());
    return Withdraw{.suggestionId = *suggestionId, .agentClientId = *agentClientId};
}

constexpr std::uint8_t kOutcomeAccepted = static_cast<std::uint8_t>(ResolvedOutcome::Accepted);
constexpr std::uint8_t kOutcomeRejected = static_cast<std::uint8_t>(ResolvedOutcome::Rejected);

void putResolvedBody(std::vector<std::byte>& out, const Resolved& r) {
    crdt::putVarint(out, r.suggestionId);
    out.push_back(static_cast<std::byte>(r.outcome));
}

std::expected<Resolved, crdt::DecodeError> getResolvedBody(std::span<const std::byte>& in) {
    auto suggestionId = crdt::getVarint(in);
    if (!suggestionId)
        return std::unexpected(suggestionId.error());
    if (in.empty())
        return std::unexpected(crdt::DecodeError::UnexpectedEof);
    const auto tag = static_cast<std::uint8_t>(in.front());
    in = in.subspan(1);
    if (tag != kOutcomeAccepted && tag != kOutcomeRejected)
        return std::unexpected(crdt::DecodeError::InvalidTag);
    return Resolved{.suggestionId = *suggestionId, .outcome = static_cast<ResolvedOutcome>(tag)};
}

} // namespace

std::vector<std::byte> encodeSuggestion(const SuggestionMessage& msg) {
    std::vector<std::byte> out;
    std::visit(
        [&out](const auto& concrete) {
            using T = std::decay_t<decltype(concrete)>;
            if constexpr (std::is_same_v<T, Propose>) {
                out.push_back(static_cast<std::byte>(SuggestionType::Propose));
                putProposeBody(out, concrete);
            } else if constexpr (std::is_same_v<T, Withdraw>) {
                out.push_back(static_cast<std::byte>(SuggestionType::Withdraw));
                putWithdrawBody(out, concrete);
            } else {
                static_assert(std::is_same_v<T, Resolved>);
                out.push_back(static_cast<std::byte>(SuggestionType::Resolved));
                putResolvedBody(out, concrete);
            }
        },
        msg);
    return out;
}

std::expected<SuggestionMessage, crdt::DecodeError>
decodeSuggestion(std::span<const std::byte> body) {
    auto in = body;
    if (in.empty())
        return std::unexpected(crdt::DecodeError::UnexpectedEof);
    const auto tag = static_cast<std::uint8_t>(in.front());
    in = in.subspan(1);

    if (tag == static_cast<std::uint8_t>(SuggestionType::Propose)) {
        auto p = getProposeBody(in);
        if (!p)
            return std::unexpected(p.error());
        if (!in.empty())
            return std::unexpected(crdt::DecodeError::TrailingBytes);
        return SuggestionMessage{std::move(*p)};
    }
    if (tag == static_cast<std::uint8_t>(SuggestionType::Withdraw)) {
        auto w = getWithdrawBody(in);
        if (!w)
            return std::unexpected(w.error());
        if (!in.empty())
            return std::unexpected(crdt::DecodeError::TrailingBytes);
        return SuggestionMessage{*w};
    }
    if (tag == static_cast<std::uint8_t>(SuggestionType::Resolved)) {
        auto r = getResolvedBody(in);
        if (!r)
            return std::unexpected(r.error());
        if (!in.empty())
            return std::unexpected(crdt::DecodeError::TrailingBytes);
        return SuggestionMessage{*r};
    }
    return std::unexpected(crdt::DecodeError::InvalidTag);
}

bool SuggestionTable::receive(const SuggestionMessage& msg) {
    if (const auto* propose = std::get_if<Propose>(&msg)) {
        const bool isNew = !active_.contains(propose->suggestionId);
        active_[propose->suggestionId] = *propose;
        if (isNew)
            order_.push_back(propose->suggestionId);
        return true; // a Propose always changes something: either a new entry or updated content.
    }
    SuggestionId id = 0;
    if (const auto* withdraw = std::get_if<Withdraw>(&msg)) {
        id = withdraw->suggestionId;
    } else {
        id = std::get<Resolved>(msg).suggestionId;
    }
    const auto it = active_.find(id);
    if (it == active_.end())
        return false; // nothing to remove -- unknown or already-removed id.
    active_.erase(it);
    std::erase(order_, id);
    return true;
}

StaleCheck checkSuggestionStale(const std::vector<crdt::Item>& items,
                                const std::optional<crdt::Id>& anchorStart,
                                const std::optional<crdt::Id>& anchorEnd,
                                const std::string& expectedOriginalText) {
    std::size_t start = crdt::resolveAnchorToVisibleIndex(items, anchorStart);
    std::size_t end = crdt::resolveAnchorToVisibleIndex(items, anchorEnd);
    if (start > end)
        std::swap(start, end);

    // Materialize the CURRENT live text spanning [start, end) in a single
    // pass over items (tombstones skipped), without ever building the whole
    // document's text() first -- cheaper than Document::text().substr(...)
    // for a small range inside a large document, and avoids needing a
    // crdt::Document reference at all (see the header's boundary note: this
    // function only needs the item list).
    std::string current;
    std::size_t visibleIdx = 0;
    for (const crdt::Item& item : items) {
        if (visibleIdx >= end)
            break;
        if (item.deleted)
            continue;
        for (char c : item.content) {
            if (visibleIdx >= end)
                break;
            if (visibleIdx >= start)
                current.push_back(c);
            ++visibleIdx;
        }
    }

    return StaleCheck{
        .stale = (current != expectedOriginalText),
        .range = SuggestionRange{.startIndex = start, .endIndex = end},
    };
}

} // namespace net
