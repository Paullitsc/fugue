#include "file_io.h"

#include <fstream>
#include <sstream>
#include <system_error>

namespace editor {

LoadResult load_file(const std::filesystem::path& path) {
    LoadResult result;

    std::error_code exists_ec;
    const bool exists = std::filesystem::exists(path, exists_ec);
    if (exists_ec || !exists) {
        return result; // existed=false: caller starts an empty buffer with this name.
    }
    result.existed = true;

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        // Exists but unreadable (permissions, etc.) — surface as an empty
        // buffer rather than crashing; the status bar message is the
        // caller's job since it has more context (filename).
        return result;
    }

    std::ostringstream contents;
    contents << in.rdbuf();
    std::string text = contents.str();

    if (text.find('\0') != std::string::npos) {
        result.refused_binary = true;
        return result; // content left empty
    }

    result.content = std::move(text);
    return result;
}

SaveResult save_file(const std::filesystem::path& path, std::string_view content) {
    SaveResult result;

    std::filesystem::path tmp_path = path;
    tmp_path += ".crdt-edit.tmp";

    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            result.error = "failed to open temp file for writing: " + tmp_path.string();
            return result;
        }
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!out) {
            result.error = "failed to write temp file: " + tmp_path.string();
            return result;
        }
    } // scope closes/flushes `out` before rename.

    std::error_code rename_ec;
    std::filesystem::rename(tmp_path, path, rename_ec);
    if (rename_ec) {
        result.error = "rename failed: " + rename_ec.message();
        std::error_code cleanup_ec;
        std::filesystem::remove(tmp_path, cleanup_ec); // best-effort; ignore failure.
        return result;
    }

    result.ok = true;
    return result;
}

} // namespace editor
