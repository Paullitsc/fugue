#include "block_document.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace crdt {

BlockDocument::BlockDocument(AgentId agent) : agent_(agent) {}

// ---- pool / linked-list plumbing -----------------------------------------

Block& BlockDocument::allocBlock() {
    return blocks_.emplace_back();
}

void BlockDocument::indexInsert(Block* b) {
    AgentBlockIndex& vec = blockIndex_[b->id.agent];
    auto it =
        std::upper_bound(vec.begin(),
                         vec.end(),
                         b->id.seq,
                         [](std::uint64_t seq, const std::pair<std::uint64_t, Block*>& entry) {
                             return seq < entry.first;
                         });
    vec.insert(it, {b->id.seq, b});
}

std::pair<Block*, std::size_t> BlockDocument::findBlockAndOffset(const Id& id) const {
    auto it = blockIndex_.find(id.agent);
    if (it == blockIndex_.end()) {
        throw std::logic_error(
            "crdt::BlockDocument: referenced id not found (causal readiness violated)");
    }
    const AgentBlockIndex& vec = it->second;
    auto ub =
        std::upper_bound(vec.begin(),
                         vec.end(),
                         id.seq,
                         [](std::uint64_t seq, const std::pair<std::uint64_t, Block*>& entry) {
                             return seq < entry.first;
                         });
    if (ub == vec.begin()) {
        throw std::logic_error(
            "crdt::BlockDocument: referenced id not found (causal readiness violated)");
    }
    --ub;
    Block* block = ub->second;
    const std::uint64_t offset = id.seq - ub->first;
    if (offset >= block->length()) {
        throw std::logic_error(
            "crdt::BlockDocument: referenced id not found (causal readiness violated)");
    }
    return {block, static_cast<std::size_t>(offset)};
}

void BlockDocument::spliceBefore(Block* at, Block* nb) {
    Block* pred = at ? at->left : tail_;
    nb->left = pred;
    nb->right = at;
    if (pred)
        pred->right = nb;
    else
        head_ = nb;
    if (at)
        at->left = nb;
    else
        tail_ = nb;
    indexInsert(nb);
}

Block* BlockDocument::split(Block* block, std::size_t offset) {
    if (offset == 0)
        return block;
    if (offset >= block->length())
        return block->right;

    Block& right = allocBlock();
    right.content = block->content.substr(offset);
    right.id = Id{block->id.agent, block->id.seq + offset};
    right.originLeft = Id{block->id.agent, block->id.seq + offset - 1}; // last char of left half.
    right.originRight = block->originRight; // both halves share the original run's originRight.
    right.deleted = block->deleted;

    block->content.resize(offset);
    // block->originLeft/originRight untouched: the left half's first char is
    // unchanged by truncating the block's tail, so its insertion-time
    // context is still exactly what it was.

    right.left = block;
    right.right = block->right;
    block->right = &right;
    if (right.right)
        right.right->left = &right;
    else
        tail_ = &right; // block was the tail; the right half is now.

    indexInsert(&right);

    // Splitting doesn't change any visible-index count anywhere in the
    // document (no characters were added/removed, just re-chunked), so the
    // position hint -- wherever it currently points -- remains accurate.
    // Deliberately not touched here.

    return &right;
}

Block* BlockDocument::isolateRange(Block* block, std::size_t offset, std::size_t count) {
    if (offset > 0)
        block = split(block, offset);
    if (count < block->length())
        split(block, count);
    return block;
}

void BlockDocument::markRangeDeleted(AgentId agent, std::uint64_t startSeq, std::uint64_t len) {
    std::uint64_t seq = startSeq;
    std::uint64_t remaining = len;
    while (remaining > 0) {
        auto [block, offset] = findBlockAndOffset(Id{agent, seq});
        const std::uint64_t available = block->length() - offset;
        const std::uint64_t take = std::min<std::uint64_t>(available, remaining);
        Block* target = isolateRange(block, offset, static_cast<std::size_t>(take));
        target->deleted = true;
        seq += take;
        remaining -= take;
    }
}

// ---- visible-index <-> block/offset resolution ---------------------------

std::pair<Block*, std::size_t> BlockDocument::locateInsertBoundary(std::size_t index) const {
    Block* anchor = hint_.block;
    std::size_t anchorIdx = hint_.visibleIndexAtBlockStart;
    if (!anchor) {
        anchor = head_;
        anchorIdx = 0;
    }

    Block* boundary = nullptr; // set when landing exactly at a block boundary (offset 0).

    if (index >= anchorIdx) {
        std::size_t seen = anchorIdx;
        for (Block* b = anchor; b; b = b->right) {
            if (index == seen) {
                boundary = b;
                break;
            }
            const std::size_t visLen = b->deleted ? 0 : b->length();
            if (!b->deleted && index < seen + visLen)
                return {b, index - seen};
            seen += visLen;
        }
        if (!boundary) {
            if (index == seen)
                return {nullptr, 0}; // genuinely nothing left after `anchor` -- doc end.
            throw std::out_of_range("crdt::BlockDocument: index past end of document");
        }
    } else {
        std::size_t seen = anchorIdx;
        for (Block* b = anchor ? anchor->left : nullptr; b; b = b->left) {
            const std::size_t visLen = b->deleted ? 0 : b->length();
            const std::size_t seenAtStart = seen - visLen;
            if (index == seenAtStart) {
                boundary = b;
                break;
            }
            if (!b->deleted && index > seenAtStart && index < seen)
                return {b, index - seenAtStart};
            seen = seenAtStart;
        }
        if (!boundary)
            throw std::out_of_range("crdt::BlockDocument: index past end of document");
    }

    // Canonicalize to the EARLIEST block in document order that also starts
    // at visible index `index`. A run of consecutive tombstoned blocks all
    // share the same boundary (each contributes 0 visible chars), so
    // walking forward/backward from an arbitrary hint can land anywhere
    // inside such a run -- but Document::visibleIndexToItemPos always
    // returns the leftmost (first array index where index==seen), and
    // localInsert's originLeft/originRight capture must match that exactly
    // for the two backends to agree (this is *not* just a style choice:
    // different tombstones in the run are different ids, so picking the
    // wrong one produces a structurally different InsertOp). Any left
    // neighbor that is itself deleted necessarily starts at this same
    // boundary too (a tombstone's boundaryBefore == its own boundaryAfter),
    // so this walk is safe to keep extending until it hits a live block or
    // the document start.
    while (boundary->left && boundary->left->deleted)
        boundary = boundary->left;
    return {boundary, 0};
}

std::pair<Block*, std::size_t> BlockDocument::locateVisibleChar(std::size_t index) const {
    Block* anchor = hint_.block;
    std::size_t anchorIdx = hint_.visibleIndexAtBlockStart;
    if (!anchor) {
        anchor = head_;
        anchorIdx = 0;
    }

    if (index >= anchorIdx) {
        std::size_t seen = anchorIdx;
        for (Block* b = anchor; b; b = b->right) {
            const std::size_t visLen = b->deleted ? 0 : b->length();
            if (!b->deleted && index < seen + visLen)
                return {b, index - seen};
            seen += visLen;
        }
    } else {
        std::size_t seen = anchorIdx;
        for (Block* b = anchor ? anchor->left : nullptr; b; b = b->left) {
            const std::size_t visLen = b->deleted ? 0 : b->length();
            const std::size_t seenAtStart = seen - visLen;
            if (!b->deleted && index >= seenAtStart && index < seen)
                return {b, index - seenAtStart};
            seen = seenAtStart;
        }
    }
    throw std::out_of_range("crdt::BlockDocument: nothing to delete at index");
}

namespace {
constexpr std::ptrdiff_t kEndPos = std::numeric_limits<std::ptrdiff_t>::max();
}

std::ptrdiff_t BlockDocument::charPos(const std::optional<Id>& id) const {
    if (!id)
        return -1; // doc-start sentinel, matches Document::findItemPos(nullopt) == -1.
    std::ptrdiff_t pos = 0;
    for (Block* b = head_; b; b = b->right) {
        if (b->id.agent == id->agent && id->seq >= b->id.seq && id->seq < b->id.seq + b->length()) {
            return pos + static_cast<std::ptrdiff_t>(id->seq - b->id.seq);
        }
        pos += static_cast<std::ptrdiff_t>(b->length());
    }
    throw std::logic_error(
        "crdt::BlockDocument: referenced id not found (causal readiness violated)");
}

// ---- local edits -----------------------------------------------------

Op BlockDocument::localInsert(std::size_t index, std::string_view text) {
    if (text.empty())
        throw std::invalid_argument("crdt::BlockDocument::localInsert: empty text");

    auto [landAt, offset] = locateInsertBoundary(index);
    if (landAt && offset > 0) {
        // locateInsertBoundary only ever returns offset > 0 for a live block
        // with offset < length() -- see its header comment.
        landAt = split(landAt, offset);
    }

    Block* predBlock = landAt ? landAt->left : tail_;
    const Id freshId{agent_, nextExpectedSeq(stateVector_, agent_)};

    // originLeft/originRight for the returned Op, captured BEFORE any
    // mutation below (predBlock->lastId() must reflect the character
    // immediately preceding our fresh text, not whatever it becomes after
    // extension).
    const std::optional<Id> originLeft =
        predBlock ? std::optional<Id>{predBlock->lastId()} : std::nullopt;
    const std::optional<Id> originRight = landAt ? std::optional<Id>{landAt->id} : std::nullopt;

    const bool canExtend = predBlock && predBlock->id.agent == agent_ && !predBlock->deleted &&
                           predBlock->lastId().seq + 1 == freshId.seq;

    Block* touchedBlock;
    std::size_t touchedBlockStart;
    if (canExtend) {
        touchedBlockStart = index - predBlock->length();
        predBlock->content.append(text);
        touchedBlock = predBlock;
    } else {
        Block& nb = allocBlock();
        nb.content.assign(text);
        nb.id = freshId;
        nb.originLeft = originLeft;
        nb.originRight = originRight;
        nb.deleted = false;
        spliceBefore(landAt, &nb);
        touchedBlock = &nb;
        touchedBlockStart = index;
    }

    stateVector_[agent_] = freshId.seq + text.size() - 1;

    Op op{InsertOp{freshId, originLeft, originRight, std::string(text)}};
    opLog_.push_back(op);

    hint_ = {touchedBlock, touchedBlockStart};

    return op;
}

Op BlockDocument::localDelete(std::size_t index, std::size_t len) {
    if (len == 0)
        throw std::invalid_argument("crdt::BlockDocument::localDelete: len == 0");

    struct RawSegment {
        AgentId agent;
        std::uint64_t startSeq;
        std::size_t count;
    };
    std::vector<RawSegment> raw;

    auto [b, offset] = locateVisibleChar(index);
    std::size_t remaining = len;
    while (b && remaining > 0) {
        if (b->deleted) {
            b = b->right;
            offset = 0;
            continue;
        }
        const std::size_t available = b->length() - offset;
        const std::size_t take = std::min(available, remaining);
        raw.push_back({b->id.agent, b->id.seq + offset, take});
        remaining -= take;
        if (offset + take >= b->length()) {
            b = b->right;
            offset = 0;
        } else {
            offset += take; // remaining is now 0; loop exits.
        }
    }
    if (raw.empty())
        throw std::out_of_range("crdt::BlockDocument::localDelete: nothing to delete at index");

    // Group into maximal contiguous same-origin-agent runs -- see the
    // rationale on the header's localDelete() doc comment (same as
    // Document::localDelete): one DeleteOp can only id-address a run from a
    // single origin agent.
    std::optional<Op> firstOp;
    std::size_t i = 0;
    while (i < raw.size()) {
        std::size_t j = i + 1;
        std::uint64_t runLen = raw[i].count;
        while (j < raw.size() && raw[j].agent == raw[i].agent &&
               raw[j].startSeq == raw[i].startSeq + runLen) {
            runLen += raw[j].count;
            ++j;
        }

        DeleteOp delOp{
            .targetStart = Id{raw[i].agent, raw[i].startSeq},
            .len = runLen,
            .opId = Id{agent_, nextExpectedSeq(stateVector_, agent_)},
        };
        markRangeDeleted(delOp.targetStart.agent, delOp.targetStart.seq, delOp.len);
        stateVector_[agent_] = delOp.opId.seq;
        Op op{delOp};
        opLog_.push_back(op);
        if (!firstOp)
            firstOp = op;

        i = j;
    }

    // Refresh the hint from the id index (cheap: bounded by this agent's own
    // block count, not the whole document) rather than reusing whatever
    // hint_ held before this call -- markRangeDeleted just mutated the
    // document, so any pre-existing hint may now be stale.
    const RawSegment& last = raw.back();
    const Id lastDeletedId{last.agent, last.startSeq + last.count - 1};
    const auto [lastBlock, lastOffset] = findBlockAndOffset(lastDeletedId);
    (void)lastOffset;
    hint_ = {lastBlock->right, index};

    return firstOp.value();
}

// ---- remote application -------------------------------------------------

std::optional<Id> BlockDocument::insertMissingDep(const InsertOp& op) const {
    const std::uint64_t expected = nextExpectedSeq(stateVector_, op.id.agent);
    if (op.id.seq != expected)
        return Id{op.id.agent, expected};
    if (op.originLeft && !isCovered(stateVector_, *op.originLeft))
        return op.originLeft;
    if (op.originRight && !isCovered(stateVector_, *op.originRight))
        return op.originRight;
    return std::nullopt;
}

std::optional<Id> BlockDocument::deleteMissingDep(const DeleteOp& op) const {
    const std::uint64_t expected = nextExpectedSeq(stateVector_, op.opId.agent);
    if (op.opId.seq != expected)
        return Id{op.opId.agent, expected};
    const std::uint64_t haveUpTo = nextExpectedSeq(stateVector_, op.targetStart.agent);
    const std::uint64_t neededUpTo = op.targetStart.seq + op.len;
    if (haveUpTo < neededUpTo)
        return Id{op.targetStart.agent, haveUpTo};
    return std::nullopt;
}

void BlockDocument::applyInsertRemote(const InsertOp& op) {
    // Clean the origin-left boundary: make sure it's the LAST char of some
    // block (splitting if it's currently mid-block -- this happens when the
    // block it referenced at op-creation time was later extended by more of
    // the same agent's own local typing before this remote op was applied
    // here).
    Block* leftBlock = nullptr;
    if (op.originLeft) {
        auto [blk, off] = findBlockAndOffset(*op.originLeft);
        if (off + 1 != blk->length())
            split(blk, off + 1);
        leftBlock = blk; // same pointer either way -- split() truncates in place.
    }

    // Clean the origin-right boundary: make sure it's the FIRST char of some
    // block.
    Block* rightBlock = nullptr;
    if (op.originRight) {
        auto [blk, off] = findBlockAndOffset(*op.originRight);
        if (off != 0)
            blk = split(blk, off);
        rightBlock = blk;
    }

    // Block-granularity port of Document::integrateYataMod (see document.cpp
    // for the per-char original). A whole incoming multi-char InsertOp is
    // treated as one atomic candidate for placement: decomposing it and
    // integrating char-by-char (as Document does) always leaves the run
    // contiguous anyway, since after char 0 lands, every later candidate
    // still in range has oleft strictly left of char 0's new position and
    // is skipped -- so placing the whole run at the position char 0 alone
    // would resolve to is equivalent, and is what block storage requires.
    //
    // Position comparisons (oleft/oright vs our own left/right) are done via
    // charPos(), an O(document size) walk -- same complexity class as
    // Document::findItemPos's own O(n) linear scan. This scan is not a
    // Stage C performance target: it's only reached for genuinely
    // concurrent inserts (an origin that isn't simply "the current end of
    // the document"), which the automerge-perf trace replay (a single
    // author, no concurrency) never exercises. Correctness first, per
    // plans/phase-2-crdt.md.
    const std::ptrdiff_t left = charPos(op.originLeft);
    const std::ptrdiff_t right = op.originRight ? charPos(*op.originRight) : kEndPos;

    Block* scanStart = leftBlock ? leftBlock->right : head_;
    bool scanning = false;
    Block* dest = scanStart;
    Block* cur = scanStart;
    for (;;) {
        if (!scanning)
            dest = cur;
        if (cur == nullptr || cur == rightBlock)
            break;

        const std::ptrdiff_t oleft = charPos(cur->originLeft);
        const std::ptrdiff_t oright = cur->originRight ? charPos(*cur->originRight) : kEndPos;

        if (oleft < left) {
            break;
        }
        if (oleft == left) {
            if (oright < right) {
                scanning = true;
            } else if (oright == right) {
                if (op.id.agent < cur->id.agent) {
                    break;
                }
                scanning = false;
            } else {
                scanning = false;
            }
        }
        // else oleft > left: skip (concurrent candidate is a descendant of a
        // later sibling; not ours to reorder against) -- same as Document.

        cur = cur->right;
    }

    Block& nb = allocBlock();
    nb.content = op.content;
    nb.id = op.id;
    nb.originLeft = op.originLeft;
    nb.originRight = op.originRight;
    nb.deleted = false;
    spliceBefore(dest, &nb);

    stateVector_[op.id.agent] = op.id.seq + op.content.size() - 1;
}

ApplyResult BlockDocument::applyRemote(const Op& op) {
    return std::visit(
        [this, &op](const auto& concreteOp) -> ApplyResult {
            using T = std::decay_t<decltype(concreteOp)>;
            if constexpr (std::is_same_v<T, InsertOp>) {
                if (isCovered(stateVector_, concreteOp.id))
                    return Applied{};
                if (auto missing = insertMissingDep(concreteOp))
                    return Deferred{*missing};
                // A remote op can land anywhere in the document; we have no
                // cheap way to tell whether it invalidates the cached
                // position, so conservatively drop it. Correct always; costs
                // at most one walk-from-head on the next local lookup.
                hint_.block = nullptr;
                applyInsertRemote(concreteOp);
            } else {
                if (isCovered(stateVector_, concreteOp.opId))
                    return Applied{};
                if (auto missing = deleteMissingDep(concreteOp))
                    return Deferred{*missing};
                hint_.block = nullptr;
                markRangeDeleted(
                    concreteOp.targetStart.agent, concreteOp.targetStart.seq, concreteOp.len);
                stateVector_[concreteOp.opId.agent] = concreteOp.opId.seq;
            }
            opLog_.push_back(op);
            return Applied{};
        },
        op);
}

// ---- materialization / sync -------------------------------------------

std::string BlockDocument::text() const {
    std::string result;
    for (Block* b = head_; b; b = b->right) {
        if (!b->deleted)
            result += b->content;
    }
    return result;
}

StateVector BlockDocument::stateVector() const {
    return stateVector_;
}

std::vector<Op> BlockDocument::diffSince(const StateVector& sv) const {
    std::vector<Op> result;
    for (const Op& op : opLog_) {
        if (!isCovered(sv, opIdentity(op)))
            result.push_back(op);
    }
    return result;
}

} // namespace crdt
