#include "palette.h"

#include <catch2/catch_test_macros.hpp>
#include <limits>
#include <vector>

using editor::palette_color;

TEST_CASE("palette_color: the kAwarenessPaletteSize base indices are pairwise distinct",
          "[palette]") {
    std::vector<ftxui::Color> colors;
    for (std::uint8_t i = 0; i < net::kAwarenessPaletteSize; ++i) {
        colors.push_back(palette_color(i));
    }
    for (std::size_t i = 0; i < colors.size(); ++i) {
        for (std::size_t j = i + 1; j < colors.size(); ++j) {
            CHECK(colors[i] != colors[j]);
        }
    }
}

TEST_CASE("palette_color: deterministic -- same index always maps to the same color", "[palette]") {
    for (std::uint8_t i = 0; i < net::kAwarenessPaletteSize; ++i) {
        CHECK(palette_color(i) == palette_color(i));
    }
}

TEST_CASE("palette_color: wraps for any out-of-range index rather than crashing", "[palette]") {
    // Must never throw/crash/UB for ANY uint8_t value, including the
    // maximum -- presence data (a peer's colorIndex, which travels over
    // the wire from a possibly-untrusted/garbled source) must always
    // render SOMETHING sane, not fail.
    for (int i = 0; i <= std::numeric_limits<std::uint8_t>::max(); ++i) {
        const auto idx = static_cast<std::uint8_t>(i);
        const auto expected = static_cast<std::uint8_t>(idx % net::kAwarenessPaletteSize);
        CHECK(palette_color(idx) == palette_color(expected));
    }
}
