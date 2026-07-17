#include "types.h"

namespace crdt {

std::uint64_t nextExpectedSeq(const StateVector& sv, AgentId agent) {
    auto it = sv.find(agent);
    return it == sv.end() ? 0 : it->second + 1;
}

bool isCovered(const StateVector& sv, const Id& id) {
    auto it = sv.find(id.agent);
    return it != sv.end() && it->second >= id.seq;
}

Id opIdentity(const Op& op) {
    return std::visit(
        [](const auto& concrete) -> Id {
            using T = std::decay_t<decltype(concrete)>;
            if constexpr (std::is_same_v<T, InsertOp>) {
                return concrete.id;
            } else {
                return concrete.opId;
            }
        },
        op);
}

} // namespace crdt
