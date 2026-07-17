#pragma once

// Stage C -- block/run-length compression (plans/phase-2-crdt.md). BlockDocument
// presents the exact same public API shape as Document (crdt/document.h) --
// localInsert/localDelete/applyRemote/text/stateVector/diffSince, identical
// signatures and semantics -- but stores contiguous runs of characters as
// single Block nodes (crdt/block.h) instead of one Item per character.
//
// Document stays in-tree, unmodified, as the differential-test oracle (see
// tests/crdt_properties.cpp) and as the "before" benchmark configuration.
//
// Scope: only the default YataMod conflict-resolution rule is implemented
// here (see plans/phase-2-crdt.md, Stage C: "primarily target YataMod...
// porting RGA/Fugue to blocks is a nice-to-have, not required") -- so, unlike
// Document, there is no IntegrateAlgorithm switch.

#include "block.h"
#include "document.h" // reuses Applied/Deferred/ApplyResult
#include "types.h"

#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crdt {

class BlockDocument {
public:
    explicit BlockDocument(AgentId agent);

    // Inserts `text` (1+ chars) at visible index `index` (tombstone-skipping).
    // Returns the InsertOp to broadcast. Internally: extends the block this
    // same agent most recently created in place when the new text is
    // contiguous with it (same agent, seq immediately follows, position
    // immediately adjacent, same deleted state) -- this is the actual
    // compression mechanism for ordinary sequential typing. Otherwise
    // allocates a new Block. Either way the returned Op looks exactly like
    // what Document::localInsert would have returned for the same keystroke.
    Op localInsert(std::size_t index, std::string_view text);

    // Deletes up to `len` visible characters starting at visible index
    // `index`. Same multi-origin-run caveat as Document::localDelete: a
    // single DeleteOp can only id-address a contiguous run from one origin
    // agent, so a call spanning multiple origin agents/blocks still deletes
    // (and logs) every run in range, returning only the first Op -- see
    // document.h's fuller rationale, unchanged here.
    Op localDelete(std::size_t index, std::size_t len);

    // Idempotent + commutative given causal deps are met; Deferred (no
    // partial apply) if a dependency is missing. Same contract as
    // Document::applyRemote.
    ApplyResult applyRemote(const Op& op);

    [[nodiscard]] std::string text() const;
    [[nodiscard]] StateVector stateVector() const;
    [[nodiscard]] std::vector<Op> diffSince(const StateVector& sv) const;

    [[nodiscard]] AgentId agent() const {
        return agent_;
    }

    // Exposed for the naive-vs-block differential oracle & debugging: number
    // of Block nodes currently stored (tombstones included). Expected to be
    // much smaller than the naive Document::itemCount() for typing-heavy
    // workloads -- that gap is the whole point of Stage C.
    [[nodiscard]] std::size_t blockCount() const {
        return blocks_.size();
    }

private:
    // ---- storage -----------------------------------------------------
    //
    // blocks_ is an owning pool (std::list gives pointer-stable nodes --
    // required, since Block* is stashed in blockIndex_, in sibling
    // left/right pointers, and in hint_ -- and we never erase from it:
    // tombstoned blocks stay forever, same as Document's tombstoned Items).
    // Document order is NOT the pool's iteration order; it's the singly-
    // rooted doubly linked list threaded through Block::left/right, entered
    // via head_.
    std::list<Block> blocks_;
    Block* head_ = nullptr;
    Block* tail_ = nullptr;

    // id -> block lookup: agent -> (startSeq, Block*) sorted by startSeq.
    // Every seq an agent has ever authored maps to exactly one block (split
    // partitions a run, never removes coverage), so this is a complete,
    // gapless index over each agent's history. Binary search by seq finds
    // the block whose [startSeq, startSeq+length) range contains a target
    // id. NOTE: for a document with huge numbers of far-apart concurrent
    // edits this degrades to O(log blocks) lookup + O(blocks) shift on
    // insert -- a partial-sum / order-statistics tree is the further
    // scale-up path; not needed at this project's scale.
    using AgentBlockIndex = std::vector<std::pair<std::uint64_t, Block*>>;
    std::unordered_map<AgentId, AgentBlockIndex> blockIndex_;

    // Visible-index -> block position hint, checked first before falling
    // back to a walk from head_ (typing is spatially local; hint hits
    // dominate for the common case). Always either {nullptr, 0} (unknown,
    // forces a walk from head_) or an EXACTLY accurate snapshot of the
    // document as of the last time it was set -- see block_document.cpp's
    // locateInsertBoundary/locateVisibleChar for the walk, and localInsert/
    // localDelete/applyRemote for how it's kept accurate: local edits always
    // overwrite it with a freshly-computed value; any remote mutation
    // conservatively clears it (a remote op can land anywhere, so we can't
    // cheaply tell whether it invalidates the cached position -- clearing is
    // always safe, just costs one walk-from-head on the next lookup).
    struct PositionHint {
        Block* block = nullptr;
        std::size_t visibleIndexAtBlockStart = 0;
    };
    PositionHint hint_;

    AgentId agent_;
    StateVector stateVector_;
    std::vector<Op> opLog_; // append-only, causal order -- same role as Document's.

    // ---- pool / linked-list plumbing ----------------------------------

    Block& allocBlock();
    void indexInsert(Block* b); // inserts (b->id.seq, b) into blockIndex_[b->id.agent], sorted.
    [[nodiscard]] std::pair<Block*, std::size_t> findBlockAndOffset(const Id& id) const;

    // Splices `nb` into the document-order list immediately before `at`
    // (nullptr means "at the end"). Updates head_/tail_/left/right and the
    // id index. `nb` must not already be linked.
    void spliceBefore(Block* at, Block* nb);

    // Splits `block` in place at character offset `offset`:
    //   offset == 0            -> no-op, returns `block` itself.
    //   offset == block->length() -> no-op, returns `block->right`.
    //   0 < offset < length()  -> real split. `block` is truncated in place
    //     to its first `offset` chars (keeps its id/address/originLeft --
    //     only its content and current-neighbor `right` pointer change); a
    //     new Block is allocated for the remainder with id = block's id +
    //     offset, originLeft = id of the last char of the left half,
    //     originRight = inherited unchanged from `block` (both halves were
    //     part of the same original run, so they share the same "who was to
    //     the right of the whole run at insertion time" fact), and the same
    //     deleted flag as `block` had before the split. Current-neighbor
    //     pointers are rewired both ways, INCLUDING whatever used to sit to
    //     the right of the whole original block: its `left` pointer gets
    //     repointed at the new right half, not left dangling at the (now
    //     shorter) original object. Returns the new right half.
    Block* split(Block* block, std::size_t offset);

    // Splits `block` (if needed) so that exactly [offset, offset+count) of
    // its ORIGINAL range becomes its own, standalone Block, and returns it.
    [[nodiscard]] Block* isolateRange(Block* block, std::size_t offset, std::size_t count);

    // Marks [startSeq, startSeq+len) of `agent`'s characters deleted,
    // splitting to boundaries as needed. Shared by localDelete and remote
    // DeleteOp application.
    void markRangeDeleted(AgentId agent, std::uint64_t startSeq, std::uint64_t len);

    // ---- visible-index <-> block/offset resolution ---------------------

    // Insert-boundary form: returns {block, offset} meaning "insert
    // immediately before the `offset`-th character of `block`"
    // (0 <= offset <= block->length(); block == nullptr means "at the very
    // end of the document"). Landing exactly on a boundary always
    // normalizes to offset == 0 of the block that starts there (never
    // offset == length() of the preceding one), so callers only ever split
    // when 0 < offset < block->length().
    [[nodiscard]] std::pair<Block*, std::size_t> locateInsertBoundary(std::size_t index) const;

    // Visible-character form: returns {block, offset} for the LIVE character
    // currently at visible index `index` (block is never a tombstone;
    // 0 <= offset < block->length()). Throws std::out_of_range if `index` is
    // not a valid visible position.
    [[nodiscard]] std::pair<Block*, std::size_t> locateVisibleChar(std::size_t index) const;

    // Totally-ordered character-position comparator used by the
    // block-granularity YATA scan in applyInsertRemote -- the block
    // analogue of Document::findItemPos/Pos. std::nullopt maps to -1 (doc
    // start), matching Document's convention. O(document size): a full walk
    // from head_, same complexity class as Document's own O(n) findItemPos
    // (this is not a Stage C performance target -- see applyInsertRemote's
    // comment).
    [[nodiscard]] std::ptrdiff_t charPos(const std::optional<Id>& id) const;

    // ---- remote application ---------------------------------------------

    [[nodiscard]] std::optional<Id> insertMissingDep(const InsertOp& op) const;
    [[nodiscard]] std::optional<Id> deleteMissingDep(const DeleteOp& op) const;

    // The block-granularity port of Document::integrateYataMod. See the .cpp
    // for the full walkthrough: cleans the op's origin references to exact
    // block boundaries (splitting if an origin id is currently mid-block),
    // then runs the YATA scan over candidate blocks between them.
    void applyInsertRemote(const InsertOp& op);
};

} // namespace crdt
