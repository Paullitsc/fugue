#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace editor {

struct LoadResult {
    std::string content;
    bool existed = false; // false => path didn't exist (start an empty buffer with that name)
    bool refused_binary = false; // true => file exists but contains a NUL byte; content left empty
};

// Loads `path`. A missing file yields an empty, non-`existed` result — the
// caller starts an empty buffer named after that path. A file that exists
// but contains a NUL byte is treated as binary and refused (`existed` is
// true, `refused_binary` is true, `content` left empty) rather than loading
// something that looks like text but would corrupt on save.
LoadResult load_file(const std::filesystem::path& path);

struct SaveResult {
    bool ok = false;
    std::string error;
};

// Writes `content` to `path` atomically: writes to a sibling temp file
// then renames it over the destination. Rename is atomic on the same
// filesystem on POSIX, so readers never observe a partially written file.
SaveResult save_file(const std::filesystem::path& path, std::string_view content);

} // namespace editor
