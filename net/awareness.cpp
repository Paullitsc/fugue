#include "awareness.h"

#include <utility>

namespace net {

namespace {

void putCursorState(std::vector<std::byte>& out, const CursorState& cursor) {
    crdt::putOptionalId(out, cursor.anchor);
    crdt::putOptionalId(out, cursor.head);
}

std::expected<CursorState, crdt::DecodeError> getCursorState(std::span<const std::byte>& in) {
    auto anchor = crdt::getOptionalId(in);
    if (!anchor)
        return std::unexpected(anchor.error());
    auto head = crdt::getOptionalId(in);
    if (!head)
        return std::unexpected(head.error());
    return CursorState{.anchor = *anchor, .head = *head};
}

void putAwarenessState(std::vector<std::byte>& out, const AwarenessState& state) {
    crdt::putBytes(out, state.name);
    out.push_back(static_cast<std::byte>(state.colorIndex));
    putCursorState(out, state.cursor);
}

std::expected<AwarenessState, crdt::DecodeError> getAwarenessState(std::span<const std::byte>& in) {
    auto name = crdt::getBytes(in);
    if (!name)
        return std::unexpected(name.error());
    if (in.empty())
        return std::unexpected(crdt::DecodeError::UnexpectedEof);
    const auto colorIndex = static_cast<std::uint8_t>(in.front());
    in = in.subspan(1);
    auto cursor = getCursorState(in);
    if (!cursor)
        return std::unexpected(cursor.error());
    return AwarenessState{.name = std::move(*name), .colorIndex = colorIndex, .cursor = *cursor};
}

// Entry tag byte: distinguishes a real state update from the explicit
// "went offline" marker (state == nullopt) -- mirrors putOptionalId's own
// 0/1 tag convention (crdt/encode.cpp) rather than inventing a new one.
constexpr std::uint8_t kStatePresentTag = 1;
constexpr std::uint8_t kStateNullTag = 0;

void putEntry(std::vector<std::byte>& out, const AwarenessEntry& entry) {
    crdt::putVarint(out, entry.clientId);
    crdt::putVarint(out, entry.clock);
    if (entry.state) {
        out.push_back(static_cast<std::byte>(kStatePresentTag));
        putAwarenessState(out, *entry.state);
    } else {
        out.push_back(static_cast<std::byte>(kStateNullTag));
    }
}

std::expected<AwarenessEntry, crdt::DecodeError> getEntry(std::span<const std::byte>& in) {
    auto clientId = crdt::getVarint(in);
    if (!clientId)
        return std::unexpected(clientId.error());
    auto clock = crdt::getVarint(in);
    if (!clock)
        return std::unexpected(clock.error());
    if (in.empty())
        return std::unexpected(crdt::DecodeError::UnexpectedEof);
    const auto tag = static_cast<std::uint8_t>(in.front());
    in = in.subspan(1);

    if (tag == kStateNullTag) {
        return AwarenessEntry{.clientId = *clientId, .clock = *clock, .state = std::nullopt};
    }
    if (tag != kStatePresentTag)
        return std::unexpected(crdt::DecodeError::InvalidTag);

    auto state = getAwarenessState(in);
    if (!state)
        return std::unexpected(state.error());
    return AwarenessEntry{.clientId = *clientId, .clock = *clock, .state = std::move(*state)};
}

} // namespace

std::vector<std::byte> encodeAwareness(const AwarenessMessage& msg) {
    std::vector<std::byte> out;
    crdt::putVarint(out, msg.entries.size());
    for (const AwarenessEntry& entry : msg.entries)
        putEntry(out, entry);
    return out;
}

std::expected<AwarenessMessage, crdt::DecodeError>
decodeAwareness(std::span<const std::byte> body) {
    auto in = body;
    auto count = crdt::getVarint(in);
    if (!count)
        return std::unexpected(count.error());
    // Each entry needs at least a few bytes on the wire; reject an absurd
    // count up front rather than looping over a hostile huge value (same
    // discipline as net/protocol.cpp's getOpList / crdt/encode.cpp's
    // decodeStateVector).
    if (*count > in.size())
        return std::unexpected(crdt::DecodeError::UnexpectedEof);

    AwarenessMessage msg;
    msg.entries.reserve(static_cast<std::size_t>(*count));
    for (std::uint64_t i = 0; i < *count; ++i) {
        auto entry = getEntry(in);
        if (!entry)
            return std::unexpected(entry.error());
        msg.entries.push_back(std::move(*entry));
    }
    if (!in.empty())
        return std::unexpected(crdt::DecodeError::TrailingBytes);
    return msg;
}

bool AwarenessTable::receive(std::span<const AwarenessEntry> entries,
                             std::chrono::steady_clock::time_point now) {
    bool changed = false;
    for (const AwarenessEntry& entry : entries) {
        const auto existing = live_.find(entry.clientId);
        const bool isNewer = existing == live_.end() || entry.clock > existing->second.clock;
        if (!isNewer)
            continue; // stale (or duplicate/replayed) clock -- LWW drops it.

        if (entry.state) {
            lastSeenAt_[entry.clientId] = now; // refresh the idle timer.
            if (existing == live_.end() || !(existing->second == entry))
                changed = true;
            live_[entry.clientId] = entry;
        } else {
            // Explicit "went offline" -- remove outright rather than
            // storing a null-state entry, so liveEntries() only ever holds
            // entries with something to draw. Nothing to time out anymore
            // either way, so the idle timer is dropped, not refreshed.
            if (existing != live_.end())
                changed = true;
            live_.erase(entry.clientId);
            lastSeenAt_.erase(entry.clientId);
        }
    }
    return changed;
}

bool AwarenessTable::sweepExpired(std::chrono::steady_clock::time_point now) {
    bool changed = false;
    for (auto it = lastSeenAt_.begin(); it != lastSeenAt_.end();) {
        if (now - it->second > kAwarenessTimeout) {
            live_.erase(it->first);
            it = lastSeenAt_.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    return changed;
}

} // namespace net
