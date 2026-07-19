#pragma once

// Presence / awareness: topType = Awareness (1) frame contents, plus the
// pure client-side presence table (LWW-merge + timeout sweep) both the
// editor and tests build on. See plans/phase-4-presence-persistence.md 4.1
// and plans/OVERVIEW.md's "Awareness state schema" section (the frozen
// contract this implements) and docs/WIRE_FORMAT.md for the wire layout.
//
// This is DELIBERATELY NOT a CRDT: it's a per-client last-write-wins
// register with a monotonic per-client clock and a wall-clock timeout,
// full-entry broadcast every time (no delta sync -- entries are a handful
// of bytes each). Concurrent updates from the SAME client are totally
// ordered by that client's own monotonic clock (never concurrent with each
// other, since one client only ever increments its own clock), so LWW-by-
// clock is exact, not an approximation, for the one thing it needs to
// resolve: "which of this client's updates is newest." There is no attempt
// to merge divergent history the way crdt::Document does -- an awareness
// entry has no history at all, only a current value -- which is exactly
// why a CRDT would be the wrong tool here: presence is inherently
// ephemeral, last-value-wins state, not an append-only log of edits that
// must all be preserved and reconciled.
//
// AWARENESS DATA NEVER TOUCHES crdt::Document. Nothing in this file
// includes document.h or calls into Document/OpBuffer; the only crdt/
// dependency is types.h (Id) and encode.h (the varint/bytes primitives and
// DecodeError type, reused verbatim -- same relationship net/protocol.h
// itself has to crdt/encode.h), because cursor positions are expressed as
// CRDT char ids (crdt/anchor.h resolves those against a Document, but that
// resolution happens entirely in editor/, at render time -- see
// editor/network_bridge.cpp). This boundary is the whole point of treating
// presence as a separate, deliberately dumber mechanism than the CRDT --
// see the phase's acceptance criterion "awareness never touches Document
// state."
//
// Deliberately does NOT include net/protocol.h, even though this message
// type is dispatched from there (protocol.h includes awareness.h, adding
// AwarenessMessage to the FrameBody variant, and protocol.cpp wraps
// decodeAwareness's crdt::DecodeError into its own ProtocolError superset
// exactly the way it already does for crdt::Op/StateVector decode errors)
// -- the reverse direction would be a circular include.

#include "encode.h" // crdt::DecodeError, plus the varint/bytes/Id primitives awareness.cpp reuses.
#include "types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace net {

// Matches Hello.agentId / Welcome.agentId -- awareness entries are keyed by
// the same id a client uses on the Sync/Control side of the protocol, not
// a separate identity space.
using ClientId = crdt::AgentId;

// A cursor position OR selection range, each endpoint a CRDT char id (the
// id of the character immediately to its right) or nullopt for END (the
// very end of the document) -- see crdt/anchor.h for how these get turned
// into a visible screen position. `anchor == head` is a plain caret (no
// selection); this editor's UI does not currently offer text selection at
// all (see editor/keymap.h), so in practice every LOCALLY-broadcast cursor
// has anchor == head today, but the wire schema (and this struct) keeps
// them distinct because OVERVIEW.md's frozen Awareness schema specifies
// both fields and a future selection feature should not need a wire
// change to use them.
struct CursorState {
    std::optional<crdt::Id> anchor;
    std::optional<crdt::Id> head;

    friend bool operator==(const CursorState&, const CursorState&) = default;
};

// The `state` field of one awareness entry -- exactly the 4 fields
// OVERVIEW.md's schema specifies, in our existing binary format (no JSON).
struct AwarenessState {
    std::string name;
    std::uint8_t colorIndex = 0;
    CursorState cursor;

    friend bool operator==(const AwarenessState&, const AwarenessState&) = default;
};

// One per-client entry. `state == nullopt` is the wire schema's explicit
// "this client just went offline" marker (distinct from simply not being
// in the message at all): the relay server sends this proactively on a
// session's disconnect (see docs/WIRE_FORMAT.md and relay_server.cpp) so
// peers remove a departed cursor immediately rather than waiting out the
// 30s idle timeout.
struct AwarenessEntry {
    ClientId clientId = 0;
    std::uint64_t clock = 0;
    std::optional<AwarenessState> state;

    friend bool operator==(const AwarenessEntry&, const AwarenessEntry&) = default;
};

// topType = Awareness frame body: always a full list of entries (never a
// delta -- see the file comment above). In practice a client only ever
// sends ONE entry (its own), but the wire form allows a batch the same way
// Sync's Update does, and the relay server relays whatever list a client
// sent verbatim (plus its own synthesized disconnect-null entries).
struct AwarenessMessage {
    std::vector<AwarenessEntry> entries;

    friend bool operator==(const AwarenessMessage&, const AwarenessMessage&) = default;
};

[[nodiscard]] std::vector<std::byte> encodeAwareness(const AwarenessMessage& msg);
[[nodiscard]] std::expected<AwarenessMessage, crdt::DecodeError>
decodeAwareness(std::span<const std::byte> body);

// ---- Tuning constants (provider defaults, not part of the frozen schema
// -- see docs/WIRE_FORMAT.md) ----------------------------------------------

// Local cursor/selection changes are coalesced to at most this often
// (~20 msg/s) rather than one wire message per keystroke/cursor-move.
inline constexpr std::chrono::milliseconds kAwarenessMinSendInterval{50};
// Re-broadcast the last known local state at this interval even if
// unchanged, so peers' 30s timeout sweep never fires while we're still
// around but simply idle (not typing or moving the cursor).
inline constexpr std::chrono::seconds kAwarenessHeartbeatInterval{15};
// An entry not refreshed (received OR re-received unchanged) for this long
// is swept -- per y-protocols' own convention (OVERVIEW.md's schema
// section).
inline constexpr std::chrono::seconds kAwarenessTimeout{30};

// Palette size for AwarenessState::colorIndex (assigned server-side,
// round-robin, at join time -- see net/relay_server.cpp's
// joinRoomOnStrand). Just the count: the actual 8 color VALUES are a
// rendering concern owned by editor/palette.h, which uses this same
// constant so the two stay in lockstep without net/ taking a TUI
// dependency.
inline constexpr std::uint8_t kAwarenessPaletteSize = 8;

// The pure (no I/O, no timers) per-client LWW presence table: merges
// incoming entries (keep iff clock is newer) and sweeps entries idle past
// kAwarenessTimeout. Used by editor/network_bridge.cpp to track remote
// peers' cursors for rendering, and directly unit-testable without any
// networking or FTXUI dependency.
class AwarenessTable {
public:
    // Merges `entries` in (LWW by clock, per clientId; a strictly newer
    // clock always wins, including a `state == nullopt` "went offline"
    // entry -- offline is just another value in the LWW register, it wins
    // or loses exactly like any other). Refreshes the local idle timer for
    // every entry accepted (whether or not its value actually differed
    // from what was already stored) -- receiving an unchanged heartbeat
    // still counts as "still alive." Returns true if anything about the
    // table's externally-visible state changed (an entry added/updated/
    // removed) -- a cheap redraw hint for callers that only want to
    // re-render on actual change.
    bool receive(std::span<const AwarenessEntry> entries,
                 std::chrono::steady_clock::time_point now);

    // Drops every entry not refreshed (via receive()) for longer than
    // kAwarenessTimeout. Returns true if anything was dropped.
    bool sweepExpired(std::chrono::steady_clock::time_point now);

    // Live entries (state.has_value()) keyed by clientId -- an entry whose
    // most recent update was `state == nullopt` is NOT present here (it's
    // removed from the table entirely the moment that update is accepted,
    // same end result as timing out, just immediate). Read fresh at render
    // time; do not cache across frames (see crdt/anchor.h's own caching
    // warning -- the same "resolve fresh every render" discipline applies
    // to which entries exist, not just where their anchors resolve).
    [[nodiscard]] const std::unordered_map<ClientId, AwarenessEntry>& liveEntries() const {
        return live_;
    }

    [[nodiscard]] std::size_t size() const {
        return live_.size();
    }

private:
    std::unordered_map<ClientId, AwarenessEntry> live_;
    std::unordered_map<ClientId, std::chrono::steady_clock::time_point> lastSeenAt_;
};

} // namespace net
