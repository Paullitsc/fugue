#include "palette.h"

#include <array>

namespace editor {

namespace {
// 8 mutually distinguishable ftxui::Color::Palette16 entries -- deliberately
// avoids Black/White/GrayDark/GrayLight, which read as "no color"/dimmed
// default text in most terminal color schemes rather than a peer's own
// color. Not `constexpr`: ftxui::Color is not a literal type (it has a
// non-trivial internal representation), so this is `const` -- still
// initialized exactly once, before main().
const std::array<ftxui::Color, net::kAwarenessPaletteSize> kPalette = {
    ftxui::Color::Red,
    ftxui::Color::Green,
    ftxui::Color::Yellow,
    ftxui::Color::Blue,
    ftxui::Color::Magenta,
    ftxui::Color::Cyan,
    ftxui::Color::BlueLight,
    ftxui::Color::GreenLight,
};
} // namespace

ftxui::Color palette_color(std::uint8_t colorIndex) {
    return kPalette[colorIndex % kPalette.size()];
}

} // namespace editor
