#pragma once

// Loader for bench/data/trace.json (produced by bench/fetch_trace.sh from
// automerge/automerge-perf's edit-by-index/editing-trace.js). Stage D of
// the CRDT benchmark harness.
//
// trace.json is genuine JSON: {"finalText": "...", "edits": [[pos,del,ins],
// ...]}. This loader is a small, purpose-built parser scoped to exactly that
// shape (full JSON string-escape support, but only object/array/string/
// unsigned-integer -- no floats/null/bool, since the schema never uses
// them) -- not a general JSON library. bench/ isn't part of the wire-format
// surface, so pulling in a JSON dependency for a benchmark-only, uncommitted
// artifact didn't seem worth it; this keeps the same "hand-rolled parsing"
// spirit as crdt/encode.cpp.

#include <cstddef>
#include <string>
#include <vector>

namespace bench {

struct TraceEdit {
    std::size_t pos; // visible-index insertion/deletion point.
    std::size_t del; // characters to delete at `pos` first (0 or 1 in this dataset).
    std::string ins; // characters to insert at `pos` after deleting (possibly empty).
};

struct Trace {
    std::string finalText;
    std::vector<TraceEdit> edits;

    [[nodiscard]] std::size_t insertCount() const;
    [[nodiscard]] std::size_t deleteCount() const;
};

// Loads and parses `path` (expected to be bench/data/trace.json). Throws
// std::runtime_error on any I/O or parse failure -- this is a benchmark-only
// loader (unlike crdt/encode.h's std::expected-returning decoders): a
// malformed trace file means "run bench/fetch_trace.sh again", not
// adversarial input that must be handled without exceptions.
[[nodiscard]] Trace loadTrace(const std::string& path);

} // namespace bench
