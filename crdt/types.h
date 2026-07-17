#pragma once

// Core CRDT value types. Per plans/OVERVIEW.md "Shared Contracts" -- this
// shape is frozen; see crdt/document.h for the Document API built on top.
//
// crdt/ is a pure library: no TUI, network, or OS I/O dependency anywhere in
// this module.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>

namespace crdt {

using AgentId = std::uint64_t;

// A stable identifier for a single character: the (replica, per-replica
// Lamport-style clock) pair that created it. Ids are assigned once and never
// change; operations reference specific characters by id regardless of
// where those characters currently live in the document. A replica's clock
// is a single shared counter across both inserts and deletes it authors (see
// Document), so ids from one agent are always contiguous seq 0, 1, 2, ...
struct Id {
    AgentId agent{};
    std::uint64_t seq{};

    friend bool operator==(const Id&, const Id&) = default;

    // Not a causal ordering -- just a deterministic total order, used as a
    // tie-break (e.g. agent-id comparisons inside integrate()) and so Id can
    // live in ordered/hashed containers.
    friend auto operator<=>(const Id&, const Id&) = default;
};

// A single character in the sequence (naive, per-character stage; Stage C
// upgrades `content` to a run of characters -- see block.h).
struct Item {
    std::string content;           // 1 char naive; a run after block compression.
    Id id;                         // id of the first character in `content`.
    std::optional<Id> originLeft;  // left neighbor AT INSERTION TIME (nullopt = doc start).
    std::optional<Id> originRight; // right neighbor AT INSERTION TIME (nullopt = doc end).
    bool deleted = false;          // tombstone.

    friend bool operator==(const Item&, const Item&) = default;
};

// agent -> highest contiguous seq seen from that agent (inserts and deletes
// share one per-agent clock, so this covers both). No entry for an agent
// means nothing has been seen from it yet (equivalent to "highest seq ==
// -1" / next expected seq == 0).
using StateVector = std::unordered_map<AgentId, std::uint64_t>;

// Next seq this document expects to see from `agent`, given `sv`.
[[nodiscard]] std::uint64_t nextExpectedSeq(const StateVector& sv, AgentId agent);

// Whether `id` is already covered (already applied/known) according to `sv`.
[[nodiscard]] bool isCovered(const StateVector& sv, const Id& id);

// ---- Ops -------------------------------------------------------------

struct InsertOp {
    Id id; // id of the first character.
    std::optional<Id> originLeft;
    std::optional<Id> originRight;
    std::string content; // run of 1+ characters starting at `id`.

    friend bool operator==(const InsertOp&, const InsertOp&) = default;
};

// Deletes `len` characters, id-addressed: char k of the run is
// (targetStart.agent, targetStart.seq + k). targetStart may belong to any
// agent (whoever authored those characters) -- it need not be the deleting
// replica. `opId` is the *deleting* replica's own fresh id, consumed from
// its own clock, so deletes advance the state vector too (a replica's clock
// advances on every op it authors, insert or delete).
struct DeleteOp {
    Id targetStart;
    std::uint64_t len{};
    Id opId;

    friend bool operator==(const DeleteOp&, const DeleteOp&) = default;
};

using Op = std::variant<InsertOp, DeleteOp>;

// The id that "counts" for state-vector / idempotency purposes: op.id for
// an insert, op.opId for a delete.
[[nodiscard]] Id opIdentity(const Op& op);

} // namespace crdt

template <> struct std::hash<crdt::Id> {
    std::size_t operator()(const crdt::Id& id) const noexcept {
        std::size_t h1 = std::hash<crdt::AgentId>{}(id.agent);
        std::size_t h2 = std::hash<std::uint64_t>{}(id.seq);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};
