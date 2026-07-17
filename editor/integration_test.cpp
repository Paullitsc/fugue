// Integration tests exercising TextBuffer + EditorState + file_io together,
// standing in for driving the real FTXUI editor through a scripted
// open/edit/save cycle (see plans/phase-1-editor.md's Dogfood acceptance
// criterion). We can't easily simulate real terminal key events headlessly,
// so this drives the same underlying machinery the FTXUI component calls.
//
// All scratch files live under the OS temp directory — nothing under this
// repo (in particular nothing under plans/, which belongs to another
// phase) is ever written to.

#include "editor_state.h"
#include "file_io.h"
#include "text_buffer.h"

#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>

namespace fs = std::filesystem;

namespace {

fs::path scratch_path(const std::string& name) {
    return fs::temp_directory_path() / ("crdt_edit_test_" + name);
}

} // namespace

TEST_CASE("load_file: missing file yields an empty, non-existed result", "[file_io]") {
    const fs::path path = scratch_path("does_not_exist.txt");
    std::error_code ec;
    fs::remove(path, ec);

    const editor::LoadResult result = editor::load_file(path);
    CHECK_FALSE(result.existed);
    CHECK_FALSE(result.refused_binary);
    CHECK(result.content.empty());
}

TEST_CASE("save_file then load_file round-trips byte-exact content", "[file_io]") {
    const fs::path path = scratch_path("roundtrip.txt");
    std::error_code ec;
    fs::remove(path, ec);

    const std::string content = "line one\nline two\nline three\n";
    const editor::SaveResult save_result = editor::save_file(path, content);
    REQUIRE(save_result.ok);
    CHECK(save_result.error.empty());

    const editor::LoadResult load_result = editor::load_file(path);
    CHECK(load_result.existed);
    CHECK_FALSE(load_result.refused_binary);
    CHECK(load_result.content == content);

    fs::remove(path, ec);
}

TEST_CASE("save_file leaves no leftover temp file on success", "[file_io]") {
    const fs::path path = scratch_path("no_leftover.txt");
    fs::path tmp_path = path;
    tmp_path += ".crdt-edit.tmp";
    std::error_code ec;
    fs::remove(path, ec);
    fs::remove(tmp_path, ec);

    const editor::SaveResult save_result = editor::save_file(path, "hello");
    REQUIRE(save_result.ok);
    CHECK(fs::exists(path));
    CHECK_FALSE(fs::exists(tmp_path));

    fs::remove(path, ec);
}

TEST_CASE("load_file refuses a file containing a NUL byte", "[file_io]") {
    const fs::path path = scratch_path("binary.bin");
    std::error_code ec;
    fs::remove(path, ec);

    {
        std::ofstream out(path, std::ios::binary);
        out << "text before" << '\0' << "text after";
    }

    const editor::LoadResult result = editor::load_file(path);
    CHECK(result.existed);
    CHECK(result.refused_binary);
    CHECK(result.content.empty());

    fs::remove(path, ec);
}

namespace {

// Advances `state`'s cursor from wherever it is to byte offset 0, then to
// `target`, using only the public move_* API (never touching the buffer
// directly) so dirty_/cursor_ bookkeeping is exercised exactly as the real
// key handling would exercise it.
void move_cursor_to(editor::EditorState& state, size_t target) {
    for (int i = 0; i < 100000 && state.cursor() != 0; ++i) {
        state.move_left();
    }
    REQUIRE(state.cursor() == 0);
    for (size_t i = 0; i < target; ++i) {
        state.move_right();
    }
    REQUIRE(state.cursor() == target);
}

} // namespace

// Dogfood-style integration test: writes a real multi-line text file to a
// scratch location, opens it the way main.cpp does (load_file ->
// GapBufferText -> EditorState), drives several edits purely through
// EditorState's public API (mirroring what key handling would call), saves
// it, and verifies the bytes on disk are byte-exact against an independent
// std::string reference model.
TEST_CASE("EditorState edit-and-save reproduces expected content byte-exact", "[integration]") {
    const fs::path scratch = scratch_path("dogfood.txt");
    std::error_code ec;
    fs::remove(scratch, ec);

    const std::string original =
        "# Scratch File\n"
        "\n"
        "This is a small multi-line text file used to dogfood the editor's\n"
        "TextBuffer + EditorState + file I/O plumbing without touching any\n"
        "files that belong to another phase's module.\n"
        "\n"
        "Line six.\n"
        "Line seven.\n";
    {
        std::ofstream out(scratch, std::ios::binary);
        out << original;
    }

    // Open, mirroring main.cpp.
    const editor::LoadResult loaded = editor::load_file(scratch);
    REQUIRE(loaded.existed);
    REQUIRE_FALSE(loaded.refused_binary);
    REQUIRE(loaded.content == original);

    auto buffer = std::make_unique<editor::GapBufferText>(loaded.content);
    editor::EditorState state(std::move(buffer), scratch.string());
    REQUIRE_FALSE(state.dirty());

    std::string reference = original; // independent reference model

    // Edit 1: type a prefix at the very start of the file.
    move_cursor_to(state, 0);
    state.insert_text("PREFIX ");
    reference.insert(0, "PREFIX ");
    REQUIRE(state.buffer().str() == reference);
    REQUIRE(state.dirty());

    // Edit 2: append a line at the very end of the file.
    move_cursor_to(state, reference.size());
    state.insert_text("\nLine eight.");
    reference += "\nLine eight.";
    REQUIRE(state.buffer().str() == reference);

    // Edit 3: delete "Line six.\n" using forward deletes from its start,
    // exactly as repeated Delete key-presses would.
    const size_t pos = reference.find("Line six.\n");
    REQUIRE(pos != std::string::npos);
    move_cursor_to(state, pos);
    const size_t del_len = std::string("Line six.\n").size();
    for (size_t i = 0; i < del_len; ++i) {
        state.delete_forward();
    }
    reference.erase(pos, del_len);
    REQUIRE(state.buffer().str() == reference);

    // Edit 4: backspace the trailing '.' off "Line eight." and retype it,
    // exercising backspace() too.
    move_cursor_to(state, reference.size());
    state.backspace();
    reference.pop_back();
    state.insert_text(".");
    reference.push_back('.');
    REQUIRE(state.buffer().str() == reference);

    REQUIRE(state.dirty());

    // Save and verify byte-exact on disk.
    const editor::SaveResult save_result = editor::save_file(scratch, state.buffer().str());
    REQUIRE(save_result.ok);
    state.mark_saved();
    CHECK_FALSE(state.dirty());

    const editor::LoadResult reloaded = editor::load_file(scratch);
    REQUIRE(reloaded.existed);
    CHECK(reloaded.content == reference);
    CHECK(reloaded.content != original);

    fs::remove(scratch, ec);
}

TEST_CASE("EditorState line/col tracking matches manual line splitting", "[integration]") {
    auto buffer = std::make_unique<editor::GapBufferText>("abc\nde\nfghij");
    editor::EditorState state(std::move(buffer), "inmemory.txt");

    move_cursor_to(state, 0);
    {
        const auto ls = state.lines();
        const auto [line, col] = state.cursor_line_col(ls);
        CHECK(line == 0);
        CHECK(col == 0);
    }

    // "abc\nde\nfghij" — offset 5 is the 'e' in "de" (line 1, col 1).
    move_cursor_to(state, 5);
    {
        const auto ls = state.lines();
        const auto [line, col] = state.cursor_line_col(ls);
        CHECK(line == 1);
        CHECK(col == 1);
    }

    // Offset 12 is the end of the buffer (end of "fghij", line 2, col 5).
    move_cursor_to(state, 12);
    {
        const auto ls = state.lines();
        const auto [line, col] = state.cursor_line_col(ls);
        CHECK(line == 2);
        CHECK(col == 5);
    }
}
