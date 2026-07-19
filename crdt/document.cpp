#include "document.h"

#include <algorithm>
#include <ranges>
#include <stdexcept>

namespace crdt {

Document::Document(AgentId agent, IntegrateAlgorithm algo) : agent_(agent), algo_(algo) {}

Document Document::fromSnapshot(AgentId agent,
                                std::vector<Item> items,
                                StateVector stateVector,
                                IntegrateAlgorithm algo) {
    Document doc(agent, algo);
    doc.items_ = std::move(items);
    doc.stateVector_ = std::move(stateVector);
    // doc.opLog_ stays empty -- see the doc comment on the declaration.
    return doc;
}

// ---- position lookups --------------------------------------------------

Document::Pos Document::findItemPos(const std::optional<Id>& id) const {
    if (!id)
        return -1;
    return findItemPosExact(*id);
}

Document::Pos Document::findItemPosExact(const Id& id) const {
    for (std::size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].id == id)
            return static_cast<Pos>(i);
    }
    // Callers only look up ids that causal-readiness checks already proved
    // are present (an origin, or a delete target). Reaching here means that
    // invariant was violated -- a bug, not malformed input (which is
    // rejected earlier, at applyRemote's readiness check / decode time).
    throw std::logic_error("crdt::Document: referenced id not found (causal readiness violated)");
}

std::size_t Document::visibleIndexToItemPos(std::size_t index) const {
    std::size_t seen = 0;
    for (std::size_t i = 0; i < items_.size(); ++i) {
        if (index == seen)
            return i;
        if (!items_[i].deleted)
            ++seen;
    }
    if (index == seen)
        return items_.size();
    throw std::out_of_range("crdt::Document: index past end of document");
}

// ---- integrate() variants ------------------------------------------------
//
// Ported faithfully from josephg/reference-crdts (crdts.ts). Do not improvise
// conflict resolution here -- see plans/phase-2-crdt.md.

void Document::integrateYataMod(Item newItem) {
    // integrateYjsMod: scan candidates between the origin-left and
    // origin-right positions; a concurrent candidate whose originLeft sorts
    // further left goes before us, further right goes after, and ties fall
    // through to originRight then an agent-id tiebreak.
    const Pos left = findItemPos(newItem.originLeft);
    const Pos right =
        newItem.originRight ? findItemPos(newItem.originRight) : static_cast<Pos>(items_.size());
    bool scanning = false;
    Pos destIdx = left + 1;

    Pos i = destIdx;
    for (;; ++i) {
        if (!scanning)
            destIdx = i;
        if (i == static_cast<Pos>(items_.size()))
            break;
        if (i == right)
            break; // No ambiguity / concurrency; insert here.

        const Item& other = items_[static_cast<std::size_t>(i)];
        const Pos oleft = findItemPos(other.originLeft);
        const Pos oright =
            other.originRight ? findItemPos(other.originRight) : static_cast<Pos>(items_.size());

        if (oleft < left) {
            break;
        }
        if (oleft == left) {
            if (oright < right) {
                scanning = true;
            } else if (oright == right) {
                if (newItem.id.agent < other.id.agent) {
                    break;
                }
                scanning = false;
            } else {
                scanning = false;
            }
        }
        // else oleft > left: skip (concurrent item is a descendant of a
        // later sibling; not ours to reorder against).
    }

    items_.insert(items_.begin() + destIdx, std::move(newItem));
}

void Document::integrateRga(Item newItem) {
    // integrateRGASmol, adapted: reference-crdts ties concurrent siblings
    // sharing the same parent by comparing a separate cross-replica Lamport
    // `seq` field on Item (approximating insertion recency), falling back to
    // agent id. Our Item/Op shapes are frozen by the Shared Contracts and
    // don't carry that extra field -- and we can't derive an equivalent
    // Lamport value from the per-agent `Id.seq` without breaking the
    // "highest contiguous seq" state-vector invariant those ids are load-
    // bearing for. So this variant ties siblings using the item's own
    // (agent, seq) id directly. That's still a valid, convergent RGA
    // ordering (any deterministic, op-derived total order over concurrent
    // siblings is): all replicas order any two ops identically regardless of
    // delivery order. What's lost relative to the reference is the "newer
    // concurrent insert sorts closer to the parent" recency property; ties
    // are broken by (seq, agent) instead. Documented as a design decision in
    // the phase-2 final report.
    const Pos parent = findItemPos(newItem.originLeft);
    Pos i = parent + 1;
    for (; i < static_cast<Pos>(items_.size()); ++i) {
        const Item& other = items_[static_cast<std::size_t>(i)];
        if (newItem.id.seq > other.id.seq)
            break;
        const Pos oparent = findItemPos(other.originLeft);
        if (oparent < parent || (oparent == parent && newItem.id.seq == other.id.seq &&
                                 newItem.id.agent < other.id.agent)) {
            break;
        }
    }
    items_.insert(items_.begin() + i, std::move(newItem));
}

void Document::integrateFugue(Item newItem) {
    // integrateFugue (arXiv:2305.00583): identical skeleton to integrateYjsMod,
    // but compares against each candidate's *right parent* (the item whose
    // originLeft chain the candidate hangs off of) instead of its raw
    // originRight, giving maximal non-interleaving.
    const Pos endIdx = static_cast<Pos>(items_.size());
    const Pos leftIdx = findItemPos(newItem.originLeft);
    bool scanning = false;
    Pos destIdx = leftIdx + 1;

    auto getRightParentIdx = [&](const Item& item) -> Pos {
        const Pos rightIdx = item.originRight ? findItemPos(item.originRight) : endIdx;
        if (rightIdx == endIdx)
            return endIdx;
        const Item& right = items_[static_cast<std::size_t>(rightIdx)];
        return right.originLeft == item.originLeft ? rightIdx : endIdx;
    };

    const Pos rightPIdx = getRightParentIdx(newItem);

    Pos i = destIdx;
    for (;; ++i) {
        if (!scanning)
            destIdx = i;
        if (i == endIdx)
            break;

        const Item& other = items_[static_cast<std::size_t>(i)];
        if (newItem.originRight && other.id == *newItem.originRight)
            break;

        const Pos oleftIdx = findItemPos(other.originLeft);
        const Pos orightPIdx = getRightParentIdx(other);

        if (oleftIdx < leftIdx ||
            (oleftIdx == leftIdx && orightPIdx == rightPIdx && newItem.id.agent < other.id.agent)) {
            break;
        }
        if (oleftIdx == leftIdx)
            scanning = orightPIdx < rightPIdx;
    }

    items_.insert(items_.begin() + destIdx, std::move(newItem));
}

void Document::integrate(Item item) {
    switch (algo_) {
    case IntegrateAlgorithm::YataMod:
        integrateYataMod(std::move(item));
        return;
    case IntegrateAlgorithm::Rga:
        integrateRga(std::move(item));
        return;
    case IntegrateAlgorithm::Fugue:
        integrateFugue(std::move(item));
        return;
    }
    throw std::logic_error("crdt::Document: unknown IntegrateAlgorithm");
}

// ---- local edits -----------------------------------------------------

void Document::applyInsertLocal(const InsertOp& op) {
    for (std::size_t k = 0; k < op.content.size(); ++k) {
        Id id{op.id.agent, op.id.seq + k};
        std::optional<Id> oLeft =
            (k == 0) ? op.originLeft : std::optional<Id>{Id{op.id.agent, op.id.seq + k - 1}};
        std::optional<Id> oRight = op.originRight; // constant across the whole run.
        integrate(Item{
            .content = std::string(1, op.content[k]),
            .id = id,
            .originLeft = oLeft,
            .originRight = oRight,
            .deleted = false,
        });
    }
    stateVector_[op.id.agent] = op.id.seq + op.content.size() - 1;
}

void Document::applyDeleteLocal(const DeleteOp& op) {
    for (std::uint64_t k = 0; k < op.len; ++k) {
        Id targetId{op.targetStart.agent, op.targetStart.seq + k};
        items_[static_cast<std::size_t>(findItemPosExact(targetId))].deleted = true;
    }
    stateVector_[op.opId.agent] = op.opId.seq;
}

Op Document::localInsert(std::size_t index, std::string_view text) {
    if (text.empty())
        throw std::invalid_argument("crdt::Document::localInsert: empty text");

    const std::size_t pos = visibleIndexToItemPos(index);
    const std::optional<Id> originLeft =
        pos > 0 ? std::optional<Id>{items_[pos - 1].id} : std::nullopt;
    const std::optional<Id> originRight =
        pos < items_.size() ? std::optional<Id>{items_[pos].id} : std::nullopt;

    InsertOp op{
        .id = Id{agent_, nextExpectedSeq(stateVector_, agent_)},
        .originLeft = originLeft,
        .originRight = originRight,
        .content = std::string(text),
    };

    applyInsertLocal(op);
    Op result{op};
    opLog_.push_back(result);
    return result;
}

Op Document::localDelete(std::size_t index, std::size_t len) {
    if (len == 0)
        throw std::invalid_argument("crdt::Document::localDelete: len == 0");

    const std::size_t startPos = visibleIndexToItemPos(index);

    // Collect up to `len` visible item positions starting at startPos.
    std::vector<std::size_t> visiblePositions;
    visiblePositions.reserve(len);
    for (std::size_t i = startPos; i < items_.size() && visiblePositions.size() < len; ++i) {
        if (!items_[i].deleted)
            visiblePositions.push_back(i);
    }
    if (visiblePositions.empty()) {
        throw std::out_of_range("crdt::Document::localDelete: nothing to delete at index");
    }

    // Group into maximal contiguous same-origin-agent runs -- see the
    // rationale on the header's localDelete() doc comment: one DeleteOp can
    // only id-address a run from a single origin agent.
    std::optional<Op> firstOp;
    std::size_t runStart = 0;
    while (runStart < visiblePositions.size()) {
        std::size_t runEnd = runStart + 1;
        while (runEnd < visiblePositions.size()) {
            const Item& prev = items_[visiblePositions[runEnd - 1]];
            const Item& cur = items_[visiblePositions[runEnd]];
            if (cur.id.agent == prev.id.agent && cur.id.seq == prev.id.seq + 1) {
                ++runEnd;
            } else {
                break;
            }
        }

        const Item& first = items_[visiblePositions[runStart]];
        DeleteOp delOp{
            .targetStart = first.id,
            .len = runEnd - runStart,
            .opId = Id{agent_, nextExpectedSeq(stateVector_, agent_)},
        };
        applyDeleteLocal(delOp);
        Op op{delOp};
        opLog_.push_back(op);
        if (!firstOp)
            firstOp = op;

        runStart = runEnd;
    }

    // firstOp is always set: visiblePositions was already proven non-empty
    // above, so the while loop runs at least once. .value() (rather than
    // *firstOp) makes that invariant load-bearing instead of silently
    // relying on it -- a violation throws instead of reading an empty
    // optional.
    return firstOp.value();
}

// ---- remote application -------------------------------------------------

std::optional<Id> Document::insertMissingDep(const InsertOp& op) const {
    const std::uint64_t expected = nextExpectedSeq(stateVector_, op.id.agent);
    if (op.id.seq != expected) {
        // op.id.seq > expected: we're missing an earlier op of this agent's
        // own; report exactly the next one we need. (op.id.seq < expected,
        // i.e. already covered, is handled by the caller before this.)
        return Id{op.id.agent, expected};
    }
    if (op.originLeft && !isCovered(stateVector_, *op.originLeft))
        return op.originLeft;
    if (op.originRight && !isCovered(stateVector_, *op.originRight))
        return op.originRight;
    return std::nullopt;
}

std::optional<Id> Document::deleteMissingDep(const DeleteOp& op) const {
    const std::uint64_t expected = nextExpectedSeq(stateVector_, op.opId.agent);
    if (op.opId.seq != expected) {
        return Id{op.opId.agent, expected};
    }
    const std::uint64_t haveUpTo = nextExpectedSeq(stateVector_, op.targetStart.agent);
    const std::uint64_t neededUpTo = op.targetStart.seq + op.len; // exclusive
    if (haveUpTo < neededUpTo) {
        return Id{op.targetStart.agent, haveUpTo}; // first missing char of the target run.
    }
    return std::nullopt;
}

ApplyResult Document::applyRemote(const Op& op) {
    return std::visit(
        [this, &op](const auto& concreteOp) -> ApplyResult {
            using T = std::decay_t<decltype(concreteOp)>;
            if constexpr (std::is_same_v<T, InsertOp>) {
                if (isCovered(stateVector_, concreteOp.id))
                    return Applied{};
                if (auto missing = insertMissingDep(concreteOp))
                    return Deferred{*missing};
                applyInsertLocal(concreteOp);
            } else {
                if (isCovered(stateVector_, concreteOp.opId))
                    return Applied{};
                if (auto missing = deleteMissingDep(concreteOp))
                    return Deferred{*missing};
                applyDeleteLocal(concreteOp);
            }
            opLog_.push_back(op);
            return Applied{};
        },
        op);
}

// ---- materialization / sync -------------------------------------------

std::string Document::text() const {
    std::string result;
    result.reserve(items_.size());
    for (const Item& item :
         items_ | std::views::filter([](const Item& it) { return !it.deleted; })) {
        result += item.content;
    }
    return result;
}

StateVector Document::stateVector() const {
    return stateVector_;
}

std::vector<Op> Document::diffSince(const StateVector& sv) const {
    std::vector<Op> result;
    for (const Op& op : opLog_) {
        if (!isCovered(sv, opIdentity(op)))
            result.push_back(op);
    }
    return result;
}

} // namespace crdt
