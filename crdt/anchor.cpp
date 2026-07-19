#include "anchor.h"

namespace crdt {

std::size_t resolveAnchorToVisibleIndex(const std::vector<Item>& items,
                                        const std::optional<Id>& anchor) {
    std::size_t visibleBefore = 0;
    if (!anchor) {
        // END: every live character in the document precedes "the end," so
        // the running visible count once the whole list is scanned IS the
        // answer -- fall through to the loop below without an early return
        // and let it walk to completion.
        for (const Item& it : items) {
            if (!it.deleted)
                ++visibleBefore;
        }
        return visibleBefore;
    }

    for (const Item& it : items) {
        if (it.id == *anchor) {
            // Whether `it` itself is live or tombstoned, `visibleBefore` is
            // already exactly right: it's the count of live characters
            // strictly before this position, which is also the visible
            // index of the nearest live successor (deleted items never
            // advance the count), or the end of the document if nothing
            // live follows.
            return visibleBefore;
        }
        if (!it.deleted)
            ++visibleBefore;
    }

    // Unknown id -- this replica has never seen it (e.g. a remote cursor
    // referencing an insert that hasn't arrived yet). Resolve to the end of
    // the document: `visibleBefore` has, by now, counted every live
    // character in `items`.
    return visibleBefore;
}

std::optional<Id> visibleIndexToAnchor(const std::vector<Item>& items, std::size_t index) {
    std::size_t seen = 0;
    for (const Item& it : items) {
        if (it.deleted)
            continue;
        if (seen == index)
            return it.id;
        ++seen;
    }
    return std::nullopt; // index is at or past the end of the document -- END.
}

} // namespace crdt
