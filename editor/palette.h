#pragma once

// The 8-color presence palette (plans/phase-4-presence-persistence.md 4.2):
// remote cursors, selections, and the status-bar peer list are all colored
// by a peer's `colorIndex` (net::AwarenessState::colorIndex, assigned
// server-side round-robin at join time -- see net/relay_server.cpp's
// joinRoomOnStrand and protocol.h's Welcome::colorIndex). Kept as its own
// tiny header specifically so the actual ftxui::Color values -- a
// rendering concern -- stay out of net/, which only needs to know the
// palette's SIZE (net::kAwarenessPaletteSize) to assign indices at all.

#include "awareness.h"

#include <cstdint>
#include <ftxui/screen/color.hpp>

namespace editor {

// Maps a colorIndex (any value; wrapped mod net::kAwarenessPaletteSize, so
// this never fails even for a garbled/out-of-range value from a remote
// peer -- presence data must always render SOMETHING sane, never crash)
// to one of 8 mutually distinguishable terminal colors.
[[nodiscard]] ftxui::Color palette_color(std::uint8_t colorIndex);

} // namespace editor
