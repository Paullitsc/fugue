#pragma once

// TextBuffer implementation backed by crdt::Document (+ crdt::OpBuffer for
// applying remote ops) -- the seam Phase 1 built for exactly this swap
// (see text_buffer.h). See plans/phase-3-network.md section 3.4.

#include "document.h"
#include "op_buffer.h"
#include "text_buffer.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace editor {

// The net visible-text change a remote edit produced, in the SAME
// (pos, removedLen, insertedLen) shape cursor_adjust.h consumes:
// `before[pos:pos+removedLen]` became `after[pos:pos+insertedLen]`.
struct RemoteEditDelta {
    std::size_t pos = 0;
    std::size_t removedLen = 0;
    std::size_t insertedLen = 0;
};

class CrdtText : public TextBuffer {
public:
    explicit CrdtText(crdt::AgentId agent, std::string_view initial = {});

    // Phase 4: wraps an ALREADY-BUILT Document (e.g. from
    // crdt::storage::load()) instead of starting empty -- the
    // local-first-persistence load path. Ownership moves in; opLog_'s
    // "empty right after a snapshot restore" state (see
    // Document::fromSnapshot's doc comment) means drainLocalOps() starts
    // empty too, exactly as if this were a freshly-constructed CrdtText
    // that simply already had content.
    explicit CrdtText(crdt::Document loadedDocument);

    void insert(size_t pos, std::string_view text) override;
    void erase(size_t pos, size_t len) override;
    size_t size() const override;
    std::string str() const override;
    size_t line_count() const override;
    std::string line(size_t line) const override;

    // Applies a remote op via the internal OpBuffer (causal buffering is
    // OpBuffer's job -- see crdt/op_buffer.h -- this just feeds it and
    // reports what visibly changed).
    //
    // Returns nullopt if the op is still causally blocked (stashed --
    // nothing in the visible text changed). Otherwise returns the net
    // (pos, removedLen, insertedLen) delta between the text before and
    // after this call, computed via a common-prefix/common-suffix diff of
    // the whole document -- O(document size), which is fine at live-
    // typing scale (this is the same naive-Document cost class Phase 3
    // deliberately accepted; see the project's Phase 3 design notes).
    //
    // Approximation, documented here rather than hidden: OpBuffer::apply()
    // can transitively drain MORE than just the op passed in, if it
    // unblocks a backlog of previously-stashed ops in the same call. In
    // that case this still returns exactly one (pos, removedLen,
    // insertedLen) triple describing the COMBINED effect of everything
    // that applied, which is exact when (as in live, in-order delivery)
    // only one op actually lands per call, and a safe, non-corrupting
    // approximation in the rarer multi-drain case (e.g. right after a
    // reconnect unblocks a backlog): the cursor-adjustment math it feeds
    // (see cursor_adjust.h) always clamps into a valid range either way,
    // it just may not perfectly track which of several unrelated edits
    // the cursor "should" have followed. Building fully precise per-op
    // granularity here would require either a position-tracking hook
    // inside crdt::OpBuffer/Document (frozen, Phase 2 code -- not to be
    // modified) or reimplementing causal buffering in editor/ instead of
    // reusing OpBuffer (explicitly discouraged by the project plan).
    std::optional<RemoteEditDelta> applyRemote(const crdt::Op& op);

    // Ops produced by local edits (insert/erase calls above) since the
    // last call to this, in the order they were produced. The networked
    // integration layer calls this after every EditorState mutation and
    // sends each returned op out. Uses diffSince() rather than trusting
    // insert/erase's own single returned Op, so a localDelete() spanning
    // multiple origin agents (see document.h) is still fully captured.
    [[nodiscard]] std::vector<crdt::Op> drainLocalOps();

    [[nodiscard]] crdt::Document& document() {
        return doc_;
    }
    [[nodiscard]] const crdt::Document& document() const {
        return doc_;
    }

private:
    void recordOpsSince(const crdt::StateVector& before);

    crdt::Document doc_;
    crdt::OpBuffer buf_;
    std::vector<crdt::Op> pendingLocalOps_;
};

} // namespace editor
