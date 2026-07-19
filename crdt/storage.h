#pragma once

// Local-first persistence: thin file-I/O layer built ON TOP of crdt/'s pure
// encoders (encode.h), isolated in its own translation unit specifically so
// document.h/encode.h/types.h/block.h/op_buffer.h stay free of any
// filesystem dependency -- crdt/storage.{h,cpp} is the ONE place in crdt/
// allowed to touch <fstream>/<filesystem>. See
// plans/phase-4-presence-persistence.md 4.3.
//
// On-disk format, two files sharing one base path (documented in full in
// docs/WIRE_FORMAT.md):
//   <basePath>.snapshot -- one crdt::encodeSnapshot(Snapshot) blob, the
//     WHOLE file (agent id + item list incl. tombstones + state vector).
//   <basePath>.oplog -- append-only: repeated
//     [varint(byteLen)][byteLen bytes of crdt::encodeOp(op)], every op
//     applied (local or remote) since the last time .snapshot was written.
//
// Durability trade-off (see the phase's pitfalls list): writes are
// BUFFERED and only hit disk when the caller calls Writer::flush() --
// nothing here fsyncs or even opens a file on every local edit. Callers
// (editor/, net/relay_server.cpp) are expected to flush on save/quit and on
// a periodic timer (a few seconds), not per keystroke; the window of
// unwritten edits between flushes is the acknowledged cost of that policy.
//
// Compaction: once the on-disk .oplog exceeds ~4x the .snapshot's size,
// flush() writes a FRESH snapshot (capturing the Document's current full
// state) atomically (temp file + rename, so a reader/crash never observes
// a half-written snapshot) and then empties the .oplog. Writing the new
// snapshot BEFORE truncating the oplog means a crash between the two steps
// leaves a valid (if not-yet-minimal) on-disk state: the new snapshot is
// complete on its own, and replaying the still-present old oplog tail on
// top of it is a safe no-op for every entry (Document::applyRemote is
// idempotent -- an already-covered op returns Applied{} without
// re-touching state), never double-applies anything.
//
// Known limitation (documented, not silently swept under the rug -- see
// Document::fromSnapshot's own doc comment for the root cause): after
// load(), this replica's diffSince() can only answer a peer for history
// back to the LAST on-disk snapshot; a brand-new peer with a state vector
// older than that snapshot connecting for the first time after compaction
// has already happened will not receive the fully history through this
// mechanism alone. This does not affect the supported "offline edit ->
// restart -> reconnect to a peer this replica has synced with before"
// flow (that peer already has the pre-snapshot history from the earlier
// sync), which is what plans/phase-4-presence-persistence.md's acceptance
// criteria exercises.

#include "document.h"
#include "types.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace crdt::storage {

struct LoadResult {
    Document document;
    std::size_t opsReplayed = 0;
    // Non-fatal problems encountered while loading (missing/corrupt
    // snapshot, a truncated/corrupt tail in the oplog, an oplog entry whose
    // causal deps weren't met by what came before it, ...) -- surfaced so
    // the caller can show a status message. load() NEVER throws and never
    // refuses to produce a usable (if possibly incomplete) Document; the
    // worst case is an empty one with a warning explaining why.
    std::vector<std::string> warnings;
};

// Loads `<basePath>.snapshot` + `<basePath>.oplog`, in that order, into a
// Document that will use `agent` for any NEW local edits made THIS
// session. Neither file existing is not an error -- a normal empty
// Document(agent) is returned (this is what "new document" looks like on
// disk: nothing yet). A corrupt/undecodable snapshot is treated as if it
// were absent (an empty base to replay the oplog on top of, best-effort)
// rather than aborting. A truncated/corrupt TAIL of the oplog (e.g. a torn
// write from a crash mid-append) stops replay at the first byte offset
// that doesn't parse and keeps everything successfully parsed before it --
// "keep what parses, warn, continue," never "refuse to open."
//
// `agent` is used UNCONDITIONALLY for the returned Document's future-edit
// identity -- the snapshot's own stored `Snapshot::agent` field (whichever
// replica happened to WRITE the snapshot) is deliberately NOT used to
// override it, even when a snapshot is present. This matters more than it
// might look: this project generates a fresh random agent id every
// process launch (see docs/WIRE_FORMAT.md's "Agent id assignment"), so if
// `load()` instead resurrected the id baked into an old snapshot, two
// independent processes loading the SAME on-disk snapshot (e.g. two
// `editor --offline` instances opened on the same doc from different
// terminals, never touching a server, so there is no collision-detecting
// third party in the loop) would both resume as the identical agent id
// and mint colliding (agent, seq) pairs the moment either one edits --
// exactly the risk client-chosen ids are supposed to make "astronomically
// unlikely," undermined by construction if resuming ever reused an old
// id. Every character already recorded in the snapshot keeps its OWN
// original authorship via each Item's own `id.agent` regardless of this
// choice -- nothing about history is lost, only "which id do MY future
// edits use" is decided by the caller, fresh, every time.
[[nodiscard]] LoadResult load(const std::filesystem::path& basePath, AgentId agent);

// Buffered incremental writer bound to one Document for its lifetime.
// Owns no timers/threads itself -- WHEN to flush() (on save/quit, and on
// some periodic interval) is caller policy (editor/, net/relay_server.cpp),
// kept out of this file so crdt/ stays free of any threading/timer
// dependency too, not just filesystem.
class Writer {
public:
    // `document` must outlive this Writer; compact() reads its current
    // state (items()/stateVector()) to build the fresh snapshot.
    Writer(std::filesystem::path basePath, const Document& document);

    // Buffers `ops` for the next flush() call -- no I/O here at all; cheap
    // enough to call after every local or remote op lands.
    void append(const std::vector<Op>& ops);
    void append(const Op& op);

    // Appends whatever's buffered to `<basePath>.oplog` (opened in append
    // mode) and clears the buffer. Then compacts (see compact()) if the
    // resulting oplog file now exceeds `kCompactionRatio` times the
    // snapshot file's size (0 counts as "no snapshot yet," which also
    // triggers compaction once the oplog itself is non-trivial, so a
    // long-lived document that's never been compacted still eventually
    // gets its first snapshot rather than growing the oplog forever).
    void flush();

    // Unconditionally writes a fresh snapshot from the Document's CURRENT
    // state (atomically: temp file + rename) and empties the oplog file.
    // flush() calls this internally once the size threshold is crossed;
    // also callable directly (e.g. on a clean quit, to leave a minimal
    // on-disk footprint rather than waiting for the next threshold cross).
    // Flushes any buffered-but-not-yet-appended ops first, so nothing
    // pending is lost by compacting.
    void compact();

private:
    // Appends `pending_` to `<basePath>.oplog` and clears it; a no-op if
    // `pending_` is already empty. Shared by flush() and compact() so
    // neither has to call the other (avoiding any mutual-recursion
    // subtlety between "flush may compact" and "compact flushes first").
    void writePendingToOplog();

    std::filesystem::path basePath_;
    const Document* document_;
    std::vector<Op> pending_;
};

// The oplog-file size / snapshot-file size ratio that triggers compaction
// in Writer::flush(). Exposed (not just a .cpp-local constant) so tests can
// exercise the threshold deterministically without guessing at real file
// sizes.
inline constexpr std::uintmax_t kCompactionRatio = 4;

} // namespace crdt::storage
