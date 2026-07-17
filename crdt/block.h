#pragma once

// Stage C -- block/run-length compression (plans/phase-2-crdt.md). A Block is
// a run of contiguously-authored characters: char k of a block whose first
// character has id (a, s) has id (a, s+k). See crdt/block_document.h for the
// Document-shaped type built on top of this storage.

#include "types.h"

#include <cstddef>
#include <optional>
#include <string>

namespace crdt {

// A run of characters, the block-compressed analogue of Item. Two flavors of
// neighbor live on a Block, per the Yjs model:
//   - originLeft/originRight: the neighbors of this block's FIRST character
//     AT INSERTION TIME (frozen forever, same rule as Stage A's per-char
//     Item -- never updated after creation, including across split()).
//   - left/right: the CURRENT document-order neighbors (a plain doubly
//     linked list), updated on every insert/split.
// Storage is a std::list<Block> pool inside BlockDocument, which gives
// pointer-stable nodes (needed since Block* is stashed in the id index, in
// sibling left/right pointers, and in the position hint) -- see
// block_document.h for the pool and traversal helpers.
struct Block {
    std::string content;           // run of 1+ characters.
    Id id;                         // id of the first character in `content`.
    std::optional<Id> originLeft;  // left neighbor of the first char AT INSERTION TIME.
    std::optional<Id> originRight; // right neighbor of the first char AT INSERTION TIME.
    bool deleted = false;          // whole-block tombstone (delete always splits to boundaries
                                    // first -- see BlockDocument -- so this is never partial).

    Block* left = nullptr;  // current document-order predecessor (nullptr = doc start).
    Block* right = nullptr; // current document-order successor (nullptr = doc end).

    [[nodiscard]] std::size_t length() const {
        return content.size();
    }

    // Id of the last character in this block.
    [[nodiscard]] Id lastId() const {
        return Id{id.agent, id.seq + length() - 1};
    }
};

} // namespace crdt
