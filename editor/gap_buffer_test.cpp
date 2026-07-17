#include "gap_buffer.h"

#include <catch2/catch_test_macros.hpp>
#include <random>
#include <string>

using editor::GapBuffer;

TEST_CASE("empty buffer", "[gap_buffer]") {
    GapBuffer gb;
    CHECK(gb.size() == 0);
    CHECK(gb.str().empty());
    CHECK(gb.empty());
}

TEST_CASE("insert at beginning", "[gap_buffer]") {
    GapBuffer gb;
    gb.insert(0, "hello");
    CHECK(gb.str() == "hello");
    CHECK(gb.size() == 5);
}

TEST_CASE("insert in the middle", "[gap_buffer]") {
    GapBuffer gb;
    gb.insert(0, "hello");
    gb.insert(2, "XY");
    CHECK(gb.str() == "heXYllo");
}

TEST_CASE("insert at the end", "[gap_buffer]") {
    GapBuffer gb;
    gb.insert(0, "hello");
    gb.insert(gb.size(), "!");
    CHECK(gb.str() == "hello!");
}

TEST_CASE("multiple inserts at different positions move the gap correctly", "[gap_buffer]") {
    GapBuffer gb;
    gb.insert(0, "world");  // "world"
    gb.insert(0, "hello "); // "hello world"
    gb.insert(11, "!");     // "hello world!"
    gb.insert(5, ",");      // "hello, world!"
    CHECK(gb.str() == "hello, world!");
}

TEST_CASE("erase within a single insert run", "[gap_buffer]") {
    GapBuffer gb;
    gb.insert(0, "hello world");
    gb.erase(5, 6); // remove " world"
    CHECK(gb.str() == "hello");
}

TEST_CASE("erase across a relocated gap", "[gap_buffer]") {
    // Force the gap to sit in the middle, then move it elsewhere via a
    // second insert, then erase a range that spans where the gap used to
    // be — exercises move_gap() being called from both insert() and
    // erase() in sequence.
    GapBuffer gb;
    gb.insert(0, "0123456789");
    gb.insert(5, "ABCDE"); // "01234ABCDE56789", gap now sits right after "ABCDE"
    CHECK(gb.str() == "01234ABCDE56789");

    gb.insert(0, "XY"); // gap relocates to the front: "XY01234ABCDE56789"
    CHECK(gb.str() == "XY01234ABCDE56789");

    // Erase a range straddling where the first gap used to live (index 5..10).
    gb.erase(5, 5); // removes "34ABC" from "XY01234ABCDE56789"
    CHECK(gb.str() == "XY012DE56789");
}

TEST_CASE("erase clamps length at the end of the buffer", "[gap_buffer]") {
    GapBuffer gb;
    gb.insert(0, "hello");
    gb.erase(3, 100); // only 2 bytes ("lo") remain from position 3
    CHECK(gb.str() == "hel");
}

TEST_CASE("erase of zero length is a no-op", "[gap_buffer]") {
    GapBuffer gb;
    gb.insert(0, "hello");
    gb.erase(2, 0);
    CHECK(gb.str() == "hello");
}

TEST_CASE("at() returns the correct byte on both sides of the gap", "[gap_buffer]") {
    GapBuffer gb;
    gb.insert(0, "hello");
    gb.insert(2, "XY"); // "heXYllo", gap sits right after "XY"
    CHECK(gb.at(0) == 'h');
    CHECK(gb.at(1) == 'e');
    CHECK(gb.at(2) == 'X');
    CHECK(gb.at(3) == 'Y');
    CHECK(gb.at(4) == 'l');
    CHECK(gb.at(5) == 'l');
    CHECK(gb.at(6) == 'o');
}

TEST_CASE("gap growth across many sequential appends", "[gap_buffer]") {
    // Forces grow_gap() to run repeatedly (default growth floor is small);
    // verifies the buffer stays byte-exact across many reallocations.
    GapBuffer gb;
    std::string expected;
    for (int i = 0; i < 5000; ++i) {
        const char c = static_cast<char>('a' + (i % 26));
        gb.insert(gb.size(), std::string_view(&c, 1));
        expected.push_back(c);
    }
    CHECK(gb.str() == expected);
    CHECK(gb.size() == expected.size());
}

TEST_CASE("gap growth with a single large insert", "[gap_buffer]") {
    GapBuffer gb;
    gb.insert(0, "start-");
    const std::string big(10000, 'z');
    gb.insert(gb.size(), big);
    gb.insert(gb.size(), "-end");
    CHECK(gb.str() == "start-" + big + "-end");
}

// --- Randomized reference-model test -----------------------------------
//
// Drives a GapBuffer and a std::string (the reference model) through the
// same sequence of random insert/erase operations and asserts byte-exact
// agreement after every single op. Fixed seeds keep this reproducible in
// CI. This pattern previews Phase 2's property tests against N replicas.
namespace {

void run_random_session(unsigned seed, int num_ops) {
    std::mt19937 rng(seed);
    GapBuffer gb;
    std::string reference;

    std::uniform_int_distribution<int> op_dist(0, 1); // 0 = insert, 1 = erase
    std::uniform_int_distribution<int> len_dist(1, 12);
    std::uniform_int_distribution<int> char_dist('a', 'z');

    for (int op = 0; op < num_ops; ++op) {
        INFO("op index " << op << ", seed " << seed);

        if (reference.empty() || op_dist(rng) == 0) {
            std::uniform_int_distribution<size_t> pos_dist(0, reference.size());
            const size_t pos = pos_dist(rng);
            const int len = len_dist(rng);
            std::string text(static_cast<size_t>(len), ' ');
            for (char& c : text) {
                c = static_cast<char>(char_dist(rng));
            }

            gb.insert(pos, text);
            reference.insert(pos, text);
        } else {
            std::uniform_int_distribution<size_t> pos_dist(0, reference.size() - 1);
            const size_t pos = pos_dist(rng);
            std::uniform_int_distribution<size_t> len_dist_bounded(1, reference.size() - pos);
            const size_t len = len_dist_bounded(rng);

            gb.erase(pos, len);
            reference.erase(pos, len);
        }

        REQUIRE(gb.size() == reference.size());
        REQUIRE(gb.str() == reference);
    }

    // Spot-check at() against the reference for every remaining byte.
    for (size_t i = 0; i < reference.size(); ++i) {
        REQUIRE(gb.at(i) == reference[i]);
    }
}

} // namespace

TEST_CASE("randomized insert/erase sequence matches std::string reference model", "[gap_buffer]") {
    for (unsigned seed : {1u, 2u, 3u, 42u, 1337u, 90210u, 7777u, 99999u}) {
        run_random_session(seed, 300);
    }
}
