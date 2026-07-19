#pragma once

// Awareness cursor anchor resolution (plans/phase-4-presence-persistence.md
// 4.2 / plans/OVERVIEW.md's Awareness schema section). A remote cursor is
// broadcast as an Id (which character it sits just before, in document
// order) rather than a byte offset -- offsets shift under concurrent remote
// edits, ids don't. `nullopt` is the wire schema's `END` sentinel: "no
// character to my right," i.e. the very end of the document.
//
// Two pure, free functions (not a Document method) so they're testable in
// total isolation with plain `std::vector<Item>` fixtures, the same "one
// small, pure, unit-tested function" pattern editor/cursor_adjust.h uses --
// and so any future sequence representation (e.g. a block-compressed one)
// could reuse them by handing over an expanded per-character Item view.
// Kept in crdt/ (not editor/) because it operates purely on Item/Id data
// with zero TUI/net/I-O dependency, matching this library's "pure, no I/O"
// rule -- see document.h's `items()` accessor, the one place a caller gets
// the `std::vector<Item>&` these functions consume.

#include "types.h"

#include <cstddef>
#include <optional>
#include <vector>

namespace crdt {

// Resolves an anchor (the id of the character immediately to the RIGHT of a
// cursor position, or nullopt for END) to a visible character index, i.e.
// the same "index counts only non-deleted characters" convention
// Document::localInsert/localDelete use. If `anchor` names a character that
// is currently tombstoned, falls forward to the nearest LIVE character
// after it in document order (the cursor "rides forward" with whatever
// text replaced the deleted region); if nothing live follows, resolves to
// the end of the document. An anchor id this replica has never seen at all
// (e.g. a peer's cursor referencing an insert that hasn't arrived here yet)
// also resolves to the end of the document -- the least-surprising
// fallback; presence data must always render SOMETHING sane, never crash.
//
// O(items.size()) -- call fresh at render time from the document's CURRENT
// item list, never cache the result: a remote edit landing between two
// renders can move where any given id resolves to (see the phase's own
// "cursor jitter" pitfall).
[[nodiscard]] std::size_t resolveAnchorToVisibleIndex(const std::vector<Item>& items,
                                                      const std::optional<Id>& anchor);

// The inverse: the anchor a LOCAL cursor sitting at visible index `index`
// should broadcast -- the id of the live character currently AT that
// visible position (nullopt/END if `index` is at or past the end of the
// document). Used by the client to turn its own EditorState::cursor() byte
// offset into the wire form before sending an awareness update.
[[nodiscard]] std::optional<Id> visibleIndexToAnchor(const std::vector<Item>& items,
                                                     std::size_t index);

} // namespace crdt
