#pragma once

// AI-agent suggestion protocol: topType = Suggestion (3) frame contents, plus
// the pure client-side tracking table and the accept-time staleness check
// both agent/ and editor/ build on. See plans/phase-5-ai-agent.md and
// docs/WIRE_FORMAT.md for the wire layout this implements.
//
// This is DELIBERATELY EPHEMERAL, exactly like net/awareness.h's presence
// state: a Propose/Withdraw/Resolved message is never persisted to disk and
// is not crdt::Document/CRDT state -- see that file's own header comment for
// the general "why not a CRDT" reasoning, which applies here too (a
// suggestion has no history to merge, only a current lifecycle state:
// proposed -> withdrawn-or-resolved). Relayed by the server exactly like
// Awareness (broadcast to room members, never touching Room::doc/buf -- see
// net/relay_server.h's broadcastSuggestionOnStrand).
//
// Unlike awareness.h, this header DOES reference crdt::Item (via
// checkSuggestionStale below) -- awareness deliberately never touches
// Document-shaped data because presence has no notion of "was this still
// correct." A suggestion's accept path is fundamentally a question about
// document content (did the range I'm about to replace still say what I
// thought it said?), so the one pure function that answers that question
// takes a `vector<Item>` -- the same signature crdt/anchor.h's own
// resolution functions use, and for the same reason: staying decoupled from
// crdt::Document itself (no filesystem/network/threading, easily unit
// tested with plain fixtures) while still being able to reason about
// document content, not just abstract Ids.

#include "anchor.h" // crdt::resolveAnchorToVisibleIndex
#include "encode.h" // crdt::DecodeError, varint/bytes/Id primitives.
#include "types.h"  // crdt::Item, crdt::Id, crdt::AgentId

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace net {

// Client-generated, random 64-bit id -- minted by whichever agent process
// proposes the suggestion, same collision-probabilistic reasoning as
// crdt::AgentId (see net/protocol.h's Hello doc comment / docs/WIRE_FORMAT.md
// "Agent id assignment"). Generation lives in agent/ (the only minter),
// mirroring how editor::generate_random_agent_id() lives in editor/ rather
// than in net/ itself.
using SuggestionId = std::uint64_t;

enum class SuggestionType : std::uint8_t { Propose = 0, Withdraw = 1, Resolved = 2 };

// A proposed edit: replace the live text currently spanning
// [anchorStart, anchorEnd) with `replacement`. Anchors follow the exact same
// convention as net::CursorState (net/awareness.h): each is the id of the
// character immediately to the RIGHT of that endpoint, or nullopt for END
// (the very end of the document) -- reusing crdt::resolveAnchorToVisibleIndex
// unchanged. `anchorStart == anchorEnd` (both resolving to the same index)
// is a pure insertion (nothing removed) -- e.g. FakeBrain's "flag TODO"
// and "complete Lorem ipsum" rules never delete anything, only insert.
//
// `originalText` is the live text in [anchorStart, anchorEnd) AS OBSERVED BY
// THE PROPOSER at the moment it built this message -- an ADDITIVE field
// beyond plans/phase-5-ai-agent.md's literal message sketch (documented as
// such in docs/WIRE_FORMAT.md, same as Phase 4's Welcome.colorIndex
// addition). It exists specifically to make the accept-time race check
// (checkSuggestionStale below) well-defined and reproducible: without a
// captured "what it looked like when proposed" baseline, a client resolving
// anchors at accept time would have nothing to compare the CURRENT live text
// against to decide whether the range "changed meaningfully" -- the plan's
// own required behavior (see plans/phase-5-ai-agent.md 5.2 and its stale-
// suggestion acceptance criterion).
struct Propose {
    SuggestionId suggestionId = 0;
    crdt::AgentId agentClientId =
        0; // the proposing agent's own clientId (== Hello/Welcome agentId).
    std::optional<crdt::Id> anchorStart;
    std::optional<crdt::Id> anchorEnd;
    std::string originalText;
    std::string replacement;
    std::string rationale;

    friend bool operator==(const Propose&, const Propose&) = default;
};

// Sent by the PROPOSING AGENT ONLY (never a human client) when it decides a
// still-active proposal of its own is no longer worth showing -- e.g. the
// underlying text drifted (see net::checkSuggestionStale) or a fresher
// analysis superseded it. Not authenticated/enforced (no auth anywhere in
// this project, see docs/WIRE_FORMAT.md §15) -- a receiver simply removes
// whatever suggestionId this names from its SuggestionTable, regardless of
// agentClientId; the field is carried for observability/logging, not access
// control.
struct Withdraw {
    SuggestionId suggestionId = 0;
    crdt::AgentId agentClientId = 0;

    friend bool operator==(const Withdraw&, const Withdraw&) = default;
};

enum class ResolvedOutcome : std::uint8_t { Accepted = 0, Rejected = 1 };

// Sent by the HUMAN CLIENT that acted on the suggestion (accept or reject) --
// see editor/network_bridge.h's accept_suggestion/reject_suggestion. A
// suggestion resolved as "stale" at accept time (net::checkSuggestionStale
// says the range no longer matches) is broadcast as Resolved{Rejected}, NOT
// a third wire value -- "reject-with-stale" (plans/phase-5-ai-agent.md 5.2)
// means "resolve as rejected because it couldn't be safely applied," not a
// distinct outcome other clients need to distinguish from an ordinary
// human rejection.
struct Resolved {
    SuggestionId suggestionId = 0;
    ResolvedOutcome outcome = ResolvedOutcome::Rejected;

    friend bool operator==(const Resolved&, const Resolved&) = default;
};

// topType = Suggestion frame body: exactly one of the three message kinds
// per frame (a [subType byte][fields...] shape, same convention as Sync's
// SyncStep1/SyncStep2/Update and Control's Hello/Welcome/Reject -- NOT a
// batched entry list the way Awareness is, since Propose/Withdraw/Resolved
// are naturally singular events, not "current full state").
using SuggestionMessage = std::variant<Propose, Withdraw, Resolved>;

[[nodiscard]] std::vector<std::byte> encodeSuggestion(const SuggestionMessage& msg);
[[nodiscard]] std::expected<SuggestionMessage, crdt::DecodeError>
decodeSuggestion(std::span<const std::byte> body);

// ---- Client-side pure tracking table --------------------------------------

// Tracks currently-active (proposed, not yet withdrawn/resolved) suggestions
// -- the Suggestion-protocol analogue of net::AwarenessTable, used by both
// editor/ (rendering + accept/reject) and agent/ (deciding what to withdraw)
// and directly unit-testable without any networking or FTXUI dependency.
// Unlike AwarenessTable there is no LWW-by-clock merge (a suggestionId names
// exactly one lifecycle, not a value that gets overwritten) and no idle
// timeout -- a suggestion lives until explicitly Withdrawn or Resolved (see
// docs/WIRE_FORMAT.md for the known limitation this implies for late
// joiners, mirroring Awareness's own "ephemeral, no catch-up" nature but
// without even a heartbeat to bound how stale a late joiner's view can be).
class SuggestionTable {
public:
    // Applies one incoming message: Propose inserts/replaces the entry for
    // its suggestionId (re-receiving a Propose for an id already active is
    // harmless -- treated as a plain replace, keeping insertion order at the
    // FIRST time this id was seen); Withdraw/Resolved erase it. Returns true
    // if the active set's externally-visible content changed (cheap redraw
    // hint, same convention as AwarenessTable::receive).
    bool receive(const SuggestionMessage& msg);

    // Insertion order (first-seen), for stable "next/prev" cycling in the
    // editor UI -- unordered_map alone has no useful iteration order for
    // that purpose. Entries removed via Withdraw/Resolved are erased from
    // this too.
    [[nodiscard]] const std::vector<SuggestionId>& order() const {
        return order_;
    }
    [[nodiscard]] const std::unordered_map<SuggestionId, Propose>& active() const {
        return active_;
    }
    [[nodiscard]] std::size_t size() const {
        return order_.size();
    }

private:
    std::unordered_map<SuggestionId, Propose> active_;
    std::vector<SuggestionId> order_;
};

// ---- Accept-time staleness / anchor resolution ----------------------------

// A resolved [startIndex, endIndex) visible-character-index range (startIndex
// <= endIndex; a pure insertion has startIndex == endIndex), in the exact
// same "index counts only non-deleted characters" convention
// crdt::Document::localInsert/localDelete and crdt::resolveAnchorToVisibleIndex
// use.
struct SuggestionRange {
    std::size_t startIndex = 0;
    std::size_t endIndex = 0;
};

struct StaleCheck {
    // true iff the live text CURRENTLY spanning the resolved range no longer
    // matches `expectedOriginalText` -- the race plans/phase-5-ai-agent.md
    // 5.2 requires detecting: "if the range changed meaningfully since the
    // proposal (anchors now dead, or the live text between them no longer
    // matches what it was when proposed), reject-with-stale instead of
    // applying blindly." A dead/tombstoned/never-seen anchor is caught by
    // this same text comparison (see the .cpp for why a separate liveness
    // check isn't needed) -- there is no case this flag misses that a
    // second boolean would catch.
    bool stale = false;
    SuggestionRange range;
};

// Resolves anchorStart/anchorEnd against the CURRENT item list (via
// crdt::resolveAnchorToVisibleIndex -- falls forward through tombstones
// exactly like a cursor anchor would) and reports whether the live text now
// spanning that range still equals `expectedOriginalText`
// (Propose::originalText, captured by the proposer). Pure, O(items.size());
// call fresh at accept time from the CURRENT Document, never cache the
// result -- same "resolve fresh" discipline crdt/anchor.h's own doc comment
// establishes, and for the same reason (a concurrent edit landing between
// resolution and use would make a cached answer wrong).
[[nodiscard]] StaleCheck checkSuggestionStale(const std::vector<crdt::Item>& items,
                                              const std::optional<crdt::Id>& anchorStart,
                                              const std::optional<crdt::Id>& anchorEnd,
                                              const std::string& expectedOriginalText);

} // namespace net
