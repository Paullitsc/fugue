#include "op_buffer.h"

#include <utility>

namespace crdt {

bool OpBuffer::apply(const Op& op) {
    ApplyResult result = doc_->applyRemote(op);
    if (const auto* deferred = std::get_if<Deferred>(&result)) {
        waiting_[deferred->missingDep].push_back(op);
        ++pendingCount_;
        return false;
    }

    // Applied (possibly an idempotent no-op replay). Any previously-stashed
    // op waiting specifically on this op's own identity can now be retried.
    drain(opIdentity(op));
    return true;
}

void OpBuffer::drain(const Id& landed) {
    auto it = waiting_.find(landed);
    if (it == waiting_.end())
        return;

    std::vector<Op> ready = std::move(it->second);
    waiting_.erase(it);
    pendingCount_ -= ready.size();

    for (const Op& op : ready) {
        apply(op); // Recursively applies + cascades further drains.
    }
}

} // namespace crdt
