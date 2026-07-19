#pragma once

// Binary encode/decode for Op, StateVector, and full-document snapshots.
// Wire conventions (plans/OVERVIEW.md): unsigned LEB128 varints; strings and
// blobs are varint-length-prefixed. The decode side must never crash or hit
// UB on malformed input -- every decoder returns std::expected and is a
// libFuzzer target (tests/fuzz_decode.cpp).

#include "types.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace crdt {

enum class DecodeError : std::uint8_t {
    UnexpectedEof,
    InvalidTag,
    VarintOverflow,
    TrailingBytes,
};

[[nodiscard]] std::string_view toString(DecodeError err);

// ---- Low-level primitives (exposed for reuse by net/ and for fuzzing) ----

void putVarint(std::vector<std::byte>& out, std::uint64_t value);

// On success, advances `in` past the consumed bytes.
[[nodiscard]] std::expected<std::uint64_t, DecodeError> getVarint(std::span<const std::byte>& in);

void putBytes(std::vector<std::byte>& out, std::string_view bytes); // length-prefixed
[[nodiscard]] std::expected<std::string, DecodeError> getBytes(std::span<const std::byte>& in);

void putId(std::vector<std::byte>& out, const Id& id);
[[nodiscard]] std::expected<Id, DecodeError> getId(std::span<const std::byte>& in);

void putOptionalId(std::vector<std::byte>& out, const std::optional<Id>& id);
[[nodiscard]] std::expected<std::optional<Id>, DecodeError>
getOptionalId(std::span<const std::byte>& in);

// ---- Op / StateVector / snapshot ----------------------------------------

[[nodiscard]] std::vector<std::byte> encodeOp(const Op& op);
[[nodiscard]] std::expected<Op, DecodeError> decodeOp(std::span<const std::byte> bytes);

[[nodiscard]] std::vector<std::byte> encodeStateVector(const StateVector& sv);
[[nodiscard]] std::expected<StateVector, DecodeError>
decodeStateVector(std::span<const std::byte> bytes);

// Full-document snapshot: agent id + the item list + the state vector,
// verbatim. This is a from-scratch load/save format (feeds Phase 4
// persistence, see crdt/storage.h) and a convenient round-trip/fuzz target
// -- it is not a substitute for diffSince()-based delta sync.
//
// `stateVector` is NOT derivable from `items` alone and so must be stored
// explicitly: a DeleteOp consumes a seq from the DELETING replica's own
// clock (DeleteOp::opId) without creating any new Item bearing that id --
// if agent A deletes a character agent B originally inserted, A's clock
// advances but no Item in `items` records that fact. Recomputing a state
// vector purely from the max seq seen per agent across `items`' own ids
// would therefore silently UNDER-report exactly the agents who have ever
// deleted someone else's (or their own already-superseded) characters,
// corrupting causal-readiness checks (isCovered/nextExpectedSeq) after a
// restore. Persisting the real StateVector alongside the item list is the
// fix.
struct Snapshot {
    AgentId agent{};
    std::vector<Item> items;
    StateVector stateVector;

    friend bool operator==(const Snapshot&, const Snapshot&) = default;
};

[[nodiscard]] std::vector<std::byte> encodeSnapshot(const Snapshot& snap);
[[nodiscard]] std::expected<Snapshot, DecodeError> decodeSnapshot(std::span<const std::byte> bytes);

} // namespace crdt
