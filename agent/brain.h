#pragma once

// The brain interface (plans/phase-5-ai-agent.md "Design (settled)"):
// `IBrain::propose(const DocView&)` returns a list of candidate edits given
// a read-only view of the current document. Two implementations exist --
// FakeBrain (fake_brain.h, deterministic, no network, the thing every
// automated test/demo uses) and LlmBrain (llm_brain.h, calls the Anthropic
// Messages API) -- both behind this one interface so agent/runner.h and
// every test are brain-agnostic: nothing outside this file and its two
// implementations needs to know which brain is in use.
//
// Pure data/interface only, no I/O here -- matches crdt/'s own "pure library"
// discipline even though agent/ as a whole is not pure (it does real
// networking via net::Client and, for LlmBrain, real HTTP).

#include "types.h" // crdt::Id, crdt::Item

#include <optional>
#include <string>
#include <vector>

namespace agent {

// A single candidate edit: replace the live text at [anchorStart, anchorEnd)
// with `replacement`. Deliberately the SAME shape as net::Propose's payload
// fields (minus suggestionId/agentClientId, which the runner mints/knows,
// not the brain) -- see net/suggestion.h for the exact anchor convention
// (each is the id of the character immediately to the right of that
// endpoint, or nullopt for END) and why `originalText` is captured here
// rather than re-derived later: the brain is the one place that actually
// read the text this proposal is based on.
struct Proposal {
    std::optional<crdt::Id> anchorStart;
    std::optional<crdt::Id> anchorEnd;
    std::string originalText; // live text in [anchorStart, anchorEnd) as read by the brain.
    std::string replacement;
    std::string rationale;

    friend bool operator==(const Proposal&, const Proposal&) = default;
};

// A read-only snapshot of (a window of) the document, handed to a brain each
// time the runner asks for proposals. `text` is materialized visible text
// (crdt::Document::text(), or a windowed substring of it -- see
// agent/runner.h's debounce/windowing policy); `items` is the CURRENT
// document's item list, needed to map a visible-index range found in `text`
// back to CRDT Ids via crdt::visibleIndexToAnchor (crdt/anchor.h) -- exactly
// the same pattern editor/network_bridge.cpp uses to turn a cursor's byte
// offset into a wire anchor. `items` is a non-owning pointer and must
// outlive the propose() call (the runner always calls propose() with a
// document it still holds the lock/ownership of, synchronously, so this is
// safe in practice -- never stored past one propose() call).
struct DocView {
    std::string text;
    const std::vector<crdt::Item>* items = nullptr;
};

class IBrain {
public:
    virtual ~IBrain() = default;

    // Returns zero or more candidate edits for the CURRENT document state.
    // Called by the runner on its debounce timer (~2s after edits settle --
    // see agent/runner.h), never per-keystroke. Implementations should be
    // side-effect-free with respect to the document (read-only) -- the
    // runner, not the brain, decides what to do with the result (send
    // Propose, withdraw stale ones, etc.).
    virtual std::vector<Proposal> propose(const DocView& view) = 0;
};

} // namespace agent
