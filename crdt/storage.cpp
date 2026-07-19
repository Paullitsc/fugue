#include "storage.h"

#include "encode.h"

#include <fstream>
#include <optional>
#include <span>
#include <system_error>
#include <utility>

namespace crdt::storage {

namespace {

std::filesystem::path snapshotPathFor(const std::filesystem::path& basePath) {
    std::filesystem::path p = basePath;
    p += ".snapshot";
    return p;
}

std::filesystem::path oplogPathFor(const std::filesystem::path& basePath) {
    std::filesystem::path p = basePath;
    p += ".oplog";
    return p;
}

// A missing file is not a failure at this level -- callers distinguish
// "absent" (nullopt, expected/normal for a brand-new document) from a
// read error at an EXISTING path (also nullopt here, deliberately folded
// together since std::ifstream gives no clean way to tell "doesn't exist"
// from "exists but unreadable" without a separate exists() probe, and
// callers already do that probe before calling this).
std::optional<std::vector<std::byte>> readWholeFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
        return std::nullopt;
    const std::streamoff size = in.tellg();
    if (size < 0)
        return std::nullopt;
    in.seekg(0, std::ios::beg);
    std::vector<std::byte> buf(static_cast<std::size_t>(size));
    if (!buf.empty()) {
        in.read(reinterpret_cast<char*>(buf.data()), size);
        if (!in)
            return std::nullopt;
    }
    return buf;
}

// Bytes below kMinOplogBeforeFirstSnapshot accumulate uncompacted -- avoids
// the degenerate case of compacting on literally the first flush() ever
// (an empty/near-empty snapshot compared against a just-as-small oplog
// would otherwise satisfy "oplog > 4x snapshot" immediately, defeating the
// entire point of buffering ops between snapshots). Small enough that a
// unit test can cross it with a handful of ops.
constexpr std::uintmax_t kMinOplogBeforeFirstSnapshot = 256;

} // namespace

LoadResult load(const std::filesystem::path& basePath, AgentId agent) {
    std::vector<std::string> warnings;

    std::vector<Item> items;
    StateVector stateVector;

    const std::filesystem::path snapPath = snapshotPathFor(basePath);
    if (std::filesystem::exists(snapPath)) {
        auto bytes = readWholeFile(snapPath);
        if (!bytes) {
            warnings.push_back("snapshot exists but could not be read (" + snapPath.string() +
                               "); starting from an empty document");
        } else {
            auto snap = decodeSnapshot(*bytes);
            if (!snap) {
                warnings.push_back("snapshot is corrupt (" + std::string(toString(snap.error())) +
                                   ", " + snapPath.string() + "); starting from an empty document");
            } else {
                // snap->agent is intentionally NOT used here -- see load()'s
                // doc comment in storage.h for why the caller-provided
                // `agent` always wins for future-edit identity.
                items = std::move(snap->items);
                stateVector = std::move(snap->stateVector);
            }
        }
    }

    Document doc = Document::fromSnapshot(agent, std::move(items), std::move(stateVector));

    std::size_t opsReplayed = 0;
    const std::filesystem::path oplogFilePath = oplogPathFor(basePath);
    if (std::filesystem::exists(oplogFilePath)) {
        auto bytes = readWholeFile(oplogFilePath);
        if (!bytes) {
            warnings.push_back("oplog exists but could not be read (" + oplogFilePath.string() +
                               "); replaying nothing from it");
        } else {
            std::span<const std::byte> in{*bytes};
            const std::size_t total = in.size();
            while (!in.empty()) {
                const std::size_t offset = total - in.size();

                auto len = getVarint(in);
                if (!len) {
                    warnings.push_back("oplog truncated mid-length-prefix at byte offset " +
                                       std::to_string(offset) +
                                       "; keeping everything parsed before it");
                    break;
                }
                if (*len > in.size()) {
                    warnings.push_back("oplog truncated mid-record at byte offset " +
                                       std::to_string(offset) +
                                       "; keeping everything parsed before it");
                    break;
                }

                const auto recordLen = static_cast<std::size_t>(*len);
                const std::span<const std::byte> opBytes = in.subspan(0, recordLen);
                in = in.subspan(recordLen);

                auto op = decodeOp(opBytes);
                if (!op) {
                    warnings.push_back("oplog record corrupt at byte offset " +
                                       std::to_string(offset) + " (" +
                                       std::string(toString(op.error())) +
                                       "); keeping everything parsed before it");
                    break;
                }

                ApplyResult result = doc.applyRemote(*op);
                if (std::holds_alternative<Deferred>(result)) {
                    warnings.push_back(
                        "oplog record at byte offset " + std::to_string(offset) +
                        " depends on an op this replay never saw; keeping everything before it");
                    break;
                }
                ++opsReplayed;
            }
        }
    }

    return LoadResult{std::move(doc), opsReplayed, std::move(warnings)};
}

Writer::Writer(std::filesystem::path basePath, const Document& document)
    : basePath_(std::move(basePath)), document_(&document) {}

void Writer::append(const std::vector<Op>& ops) {
    pending_.insert(pending_.end(), ops.begin(), ops.end());
}

void Writer::append(const Op& op) {
    pending_.push_back(op);
}

void Writer::writePendingToOplog() {
    if (pending_.empty())
        return;
    std::ofstream out(oplogPathFor(basePath_), std::ios::binary | std::ios::app);
    for (const Op& op : pending_) {
        const std::vector<std::byte> encoded = encodeOp(op);
        std::vector<std::byte> record;
        putVarint(record, encoded.size());
        record.insert(record.end(), encoded.begin(), encoded.end());
        out.write(reinterpret_cast<const char*>(record.data()),
                  static_cast<std::streamsize>(record.size()));
    }
    pending_.clear();
}

void Writer::flush() {
    writePendingToOplog();

    const std::filesystem::path snapPath = snapshotPathFor(basePath_);
    const std::filesystem::path oplogFilePath = oplogPathFor(basePath_);
    std::error_code ec;
    const bool hasSnapshot = std::filesystem::exists(snapPath);
    const std::uintmax_t snapshotSize = hasSnapshot ? std::filesystem::file_size(snapPath, ec) : 0;
    const std::uintmax_t oplogSize =
        std::filesystem::exists(oplogFilePath) ? std::filesystem::file_size(oplogFilePath, ec) : 0;

    const bool shouldCompact = hasSnapshot ? (oplogSize > kCompactionRatio * snapshotSize)
                                           : (oplogSize > kMinOplogBeforeFirstSnapshot);
    if (shouldCompact)
        compact();
}

void Writer::compact() {
    // Persist anything buffered before superseding it with a snapshot --
    // redundant with the snapshot the moment it lands, but never leaves a
    // window where calling compact() directly (bypassing flush()) silently
    // drops ops that were appended but never written to disk at all.
    writePendingToOplog();

    Snapshot snap;
    snap.agent = document_->agent();
    snap.items = document_->items();
    snap.stateVector = document_->stateVector();
    const std::vector<std::byte> bytes = encodeSnapshot(snap);

    const std::filesystem::path snapPath = snapshotPathFor(basePath_);
    std::filesystem::path tmpPath = snapPath;
    tmpPath += ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    std::filesystem::rename(tmpPath, snapPath); // atomic on the same filesystem.

    // Only now that the new snapshot is durably in place: the oplog tail it
    // supersedes can be safely emptied.
    std::ofstream(oplogPathFor(basePath_), std::ios::binary | std::ios::trunc);
}

} // namespace crdt::storage
