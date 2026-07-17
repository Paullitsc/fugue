#pragma once

#include "document.h"
#include "types.h"

#include <cstddef>
#include <unordered_map>
#include <vector>

namespace crdt {

// Wraps a Document and stashes ops whose causal deps aren't met yet,
// draining them (transitively) once the deps land. This is where
// causality/reordering-tolerance lives -- net/ (Phase 3) and the property
// tests build on this rather than each reimplementing buffering.
class OpBuffer {
public:
    explicit OpBuffer(Document& doc) : doc_(&doc) {}

    // Applies `op` if ready; otherwise stashes it keyed by the missing dep.
    // Returns true if `op` itself applied immediately (a stashed op that
    // later gets drained returns its own true from the recursive apply()
    // call that drains it, not from this call).
    bool apply(const Op& op);

    [[nodiscard]] std::size_t pendingCount() const {
        return pendingCount_;
    }

    [[nodiscard]] Document& document() {
        return *doc_;
    }
    [[nodiscard]] const Document& document() const {
        return *doc_;
    }

private:
    void drain(const Id& landed);

    Document* doc_;
    std::unordered_map<Id, std::vector<Op>> waiting_; // missingDep -> ops blocked on it.
    std::size_t pendingCount_ = 0;
};

} // namespace crdt
