#pragma once

#include "types.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crdt {

// Which integrate() conflict-resolution rule the document uses for
// concurrent inserts at the same position. All three are ported faithfully
// from josephg/reference-crdts (crdts.ts): YataMod is `integrateYjsMod`,
// Rga is `integrateRGASmol`, Fugue is `integrateFugue`. See document.cpp for
// the one deliberate deviation (RGA's tie-break key) forced by our frozen
// Id/Item/Op shapes, documented at the integrateRga() definition.
enum class IntegrateAlgorithm : std::uint8_t {
    YataMod, // default: non-interleaving under concurrent same-position inserts.
    Rga,     // classic RGA-style single-parent scan + right-shift rule.
    Fugue,   // Fugue tie-break (arXiv:2305.00583) for maximal non-interleaving.
};

struct Applied {
    friend bool operator==(const Applied&, const Applied&) = default;
};
struct Deferred {
    Id missingDep;
    friend bool operator==(const Deferred&, const Deferred&) = default;
};
using ApplyResult = std::variant<Applied, Deferred>;

// A pure, from-scratch YATA-style sequence CRDT. No I/O, no threading, no
// dependency outside the standard library -- see plans/phase-2-crdt.md.
class Document {
public:
    explicit Document(AgentId agent, IntegrateAlgorithm algo = IntegrateAlgorithm::YataMod);

    // Reconstructs a Document directly from a full-document snapshot
    // (crdt/storage.h's persistence layer) -- restores `items_`/
    // `stateVector_` VERBATIM rather than replaying anything through
    // integrate(): a snapshot's item order IS the correct, already-resolved
    // document order (integrate()'s concurrent-insertion conflict
    // resolution only matters at the moment two replicas race to insert
    // near the same position; a snapshot was taken by exactly one replica
    // after any such race had already resolved, so replaying it would be
    // both redundant and wrong -- it could re-run YATA scans against origin
    // ids that aren't in `items_` yet mid-restore).
    //
    // `opLog_` starts EMPTY, deliberately -- this is the "empty log right
    // after a base snapshot" state any peer starts from; the persisted
    // complement to a snapshot is the separate, append-only .oplog file
    // (crdt/storage.h), which the caller replays on top via applyRemote()
    // AFTER this factory returns, exactly like any other batch of ops
    // arriving from a peer. One consequence, documented here because it's
    // easy to miss: diffSince() against a state vector OLDER than the
    // snapshot's own coverage can only return what's been re-applied since
    // (i.e. the oplog tail replayed after this call) -- history folded into
    // the snapshot itself is not individually replayable. In practice this
    // is a non-issue for the supported "offline edit -> restart -> resync
    // with a peer this replica has synced with before" flow (that peer
    // already has the pre-snapshot history from having synced with us
    // earlier), but a brand-new peer with an empty state vector connecting
    // for the first time AFTER this replica has already compacted its
    // on-disk log would not receive the fully history through this
    // Document alone. See crdt/storage.h and docs/WIRE_FORMAT.md for the
    // full discussion.
    [[nodiscard]] static Document
    fromSnapshot(AgentId agent,
                 std::vector<Item> items,
                 StateVector stateVector,
                 IntegrateAlgorithm algo = IntegrateAlgorithm::YataMod);

    // Inserts `text` (1+ chars) at visible index `index` (tombstone-skipping
    // -- index counts only non-deleted characters). Returns the InsertOp to
    // broadcast; every character in `text` shares this one op (contiguous
    // ids), decomposed internally into per-character Items (Stage A storage
    // is strictly one Item per character).
    Op localInsert(std::size_t index, std::string_view text);

    // Deletes up to `len` visible characters starting at visible index
    // `index`. A single DeleteOp can only id-address a contiguous run of
    // characters from ONE origin agent (targetStart.agent), so if the
    // requested visible range spans characters from more than one origin
    // agent, this call still deletes (and logs) every run in the range --
    // it just returns only the Op for the first run. Every DeleteOp actually
    // applied, including any beyond the first, is recorded in the op log and
    // reachable via diffSince(), so delta-sync callers never lose data; they
    // just can't rely solely on the directly-returned Op for multi-origin
    // ranges. See document.cpp for the full rationale (this is a documented
    // design decision, not a silent contract change -- the Id/Item/Op/
    // Document shapes are unchanged).
    Op localDelete(std::size_t index, std::size_t len);

    // Applies a remote op. Idempotent (already-applied ops are a no-op) and
    // commutative given causal deps are met; if a dependency (an origin, or
    // an earlier op from the same author) is missing, returns
    // Deferred{missingDep} and does NOT partially apply.
    ApplyResult applyRemote(const Op& op);

    // Materializes the visible text (tombstones skipped).
    [[nodiscard]] std::string text() const;

    [[nodiscard]] StateVector stateVector() const;

    // Ops in this document's log that `sv` doesn't yet cover, in causal
    // (log) order -- safe to apply on a peer one at a time via applyRemote.
    [[nodiscard]] std::vector<Op> diffSince(const StateVector& sv) const;

    // Read-only view of the item list in document order (tombstones
    // included). Exposed for Phase 4's presence layer -- awareness cursor
    // anchors are resolved against this (crdt/anchor.h's
    // resolveAnchorToVisibleIndex/visibleIndexToAnchor are pure free
    // functions over exactly this shape, kept out of Document itself so
    // they're independently unit-testable) -- and for crdt/storage.h's
    // snapshot writer. Callers must not assume the returned reference
    // stays valid across any subsequent non-const call on this Document.
    [[nodiscard]] const std::vector<Item>& items() const {
        return items_;
    }

    [[nodiscard]] AgentId agent() const {
        return agent_;
    }
    [[nodiscard]] IntegrateAlgorithm algorithm() const {
        return algo_;
    }

    // Exposed for the naive-vs-block differential oracle & debugging.
    [[nodiscard]] std::size_t itemCount() const {
        return items_.size();
    }

private:
    using Pos = std::ptrdiff_t;

    [[nodiscard]] Pos findItemPos(const std::optional<Id>& id) const;
    [[nodiscard]] Pos findItemPosExact(const Id& id) const;
    [[nodiscard]] std::size_t visibleIndexToItemPos(std::size_t index) const;

    void integrateYataMod(Item item);
    void integrateRga(Item item);
    void integrateFugue(Item item);
    void integrate(Item item);

    // Readiness checks shared by applyRemote(); nullopt means ready.
    [[nodiscard]] std::optional<Id> insertMissingDep(const InsertOp& op) const;
    [[nodiscard]] std::optional<Id> deleteMissingDep(const DeleteOp& op) const;

    void applyInsertLocal(const InsertOp& op); // decomposes into per-char integrate() calls.
    void applyDeleteLocal(const DeleteOp& op);

    AgentId agent_;
    IntegrateAlgorithm algo_;

    std::vector<Item> items_; // document order, tombstones included.
    StateVector stateVector_;
    std::vector<Op> opLog_; // append-only, causal order.
};

} // namespace crdt
