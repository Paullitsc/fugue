#include "encode.h"
#include "storage.h"

#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <fstream>
#include <random>

using namespace crdt;

namespace {

// A unique <tmpdir>/crdt_storage_test_<random> base path for one test case,
// with best-effort cleanup of every file that might exist alongside it
// (.snapshot, .oplog, and the .snapshot.tmp compact() briefly creates) when
// it goes out of scope -- so test cases don't leak files into the real
// filesystem temp dir across runs, and don't collide with each other when
// ctest runs them in parallel.
class TempBase {
public:
    TempBase() {
        std::random_device rd;
        path_ = std::filesystem::temp_directory_path() /
                ("crdt_storage_test_" + std::to_string(rd()) + "_" + std::to_string(rd()));
    }
    ~TempBase() {
        std::error_code ec;
        std::filesystem::remove(snapshotPath(), ec);
        std::filesystem::remove(oplogPath(), ec);
        std::filesystem::remove(snapshotTmpPath(), ec);
    }

    TempBase(const TempBase&) = delete;
    TempBase& operator=(const TempBase&) = delete;

    [[nodiscard]] const std::filesystem::path& base() const {
        return path_;
    }
    [[nodiscard]] std::filesystem::path snapshotPath() const {
        std::filesystem::path p = path_;
        p += ".snapshot";
        return p;
    }
    [[nodiscard]] std::filesystem::path oplogPath() const {
        std::filesystem::path p = path_;
        p += ".oplog";
        return p;
    }
    [[nodiscard]] std::filesystem::path snapshotTmpPath() const {
        std::filesystem::path p = snapshotPath();
        p += ".tmp";
        return p;
    }

private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("storage::load on a fresh base path returns an empty document", "[storage]") {
    TempBase tmp;
    storage::LoadResult result = storage::load(tmp.base(), /*agent=*/42);
    CHECK(result.document.agent() == 42);
    CHECK(result.document.text().empty());
    CHECK(result.opsReplayed == 0);
    CHECK(result.warnings.empty());
}

TEST_CASE("storage::load always uses the CALLER's agent, never the snapshot's own", "[storage]") {
    // Regression test for a real bug caught during development: an earlier
    // version let the snapshot's own stored agent id win, which would let
    // two independent processes loading the same on-disk snapshot both
    // resume as the SAME agent id (this project mints a fresh random one
    // per process launch -- see docs/WIRE_FORMAT.md) and mint colliding
    // ids the moment either one edits. See storage.h's load() doc comment.
    TempBase tmp;
    {
        Document original(100); // written by agent 100...
        storage::Writer writer(tmp.base(), original);
        const StateVector before = original.stateVector();
        original.localInsert(0, "hi");
        writer.append(original.diffSince(before));
        writer.compact(); // ...and captured into a snapshot under agent 100.
    }

    // ...but THIS session resumes as a different agent (200, simulating a
    // fresh random id from a new process launch).
    storage::LoadResult result = storage::load(tmp.base(), /*agent=*/200);
    CHECK(result.document.agent() == 200);
    CHECK(result.document.text() == "hi"); // content is unaffected either way.

    // The restored replica's NEXT local edit must be authored as agent
    // 200, not silently reuse agent 100's id space.
    const StateVector before = result.document.stateVector();
    result.document.localInsert(result.document.text().size(), "!");
    const std::vector<Op> newOps = result.document.diffSince(before);
    REQUIRE(newOps.size() == 1);
    CHECK(std::get<InsertOp>(newOps.front()).id.agent == 200);
}

TEST_CASE("storage: Writer::flush persists ops, load() replays them", "[storage]") {
    TempBase tmp;
    Document doc(7);
    storage::Writer writer(tmp.base(), doc);

    const StateVector before1 = doc.stateVector();
    doc.localInsert(0, "hello");
    writer.append(doc.diffSince(before1));

    const StateVector before2 = doc.stateVector();
    doc.localInsert(5, " world");
    writer.append(doc.diffSince(before2));

    writer.flush();
    REQUIRE(std::filesystem::exists(tmp.oplogPath()));

    storage::LoadResult result = storage::load(tmp.base(), /*agent=*/7);
    CHECK(result.document.text() == "hello world");
    CHECK(result.opsReplayed == 2);
    CHECK(result.warnings.empty());
    CHECK(result.document.agent() == 7);
    CHECK(result.document.stateVector() == doc.stateVector());
}

TEST_CASE("storage: compact() writes a snapshot and empties the oplog", "[storage]") {
    TempBase tmp;
    Document doc(3);
    storage::Writer writer(tmp.base(), doc);

    const StateVector before = doc.stateVector();
    doc.localInsert(0, "snapshot me");
    writer.append(doc.diffSince(before));
    writer.flush();
    REQUIRE(std::filesystem::exists(tmp.oplogPath()));

    writer.compact();
    REQUIRE(std::filesystem::exists(tmp.snapshotPath()));
    // The oplog is truncated to empty (still exists, but zero bytes) --
    // everything now lives in the fresh snapshot instead.
    REQUIRE(std::filesystem::exists(tmp.oplogPath()));
    CHECK(std::filesystem::file_size(tmp.oplogPath()) == 0);

    storage::LoadResult result = storage::load(tmp.base(), /*agent=*/3);
    CHECK(result.document.text() == "snapshot me");
    CHECK(result.opsReplayed == 0); // everything came from the snapshot, not the (now-empty) oplog.
    CHECK(result.warnings.empty());
}

TEST_CASE("storage: flush() auto-compacts once the oplog crosses the size threshold", "[storage]") {
    TempBase tmp;
    Document doc(1);
    storage::Writer writer(tmp.base(), doc);

    // Establish a real first snapshot with a small baseline so the ratio
    // check has something nonzero to compare against.
    const StateVector before = doc.stateVector();
    doc.localInsert(0, "x");
    writer.append(doc.diffSince(before));
    writer.compact();
    REQUIRE(std::filesystem::exists(tmp.snapshotPath()));
    const auto snapshotSize = std::filesystem::file_size(tmp.snapshotPath());

    // Push enough further ops through flush() that the oplog exceeds
    // storage::kCompactionRatio times that snapshot's size -- flush()
    // should compact on its own, without an explicit compact() call, and
    // the oplog should end up back at (near) zero afterward rather than
    // growing past the threshold.
    for (int i = 0; i < 200; ++i) {
        const StateVector b = doc.stateVector();
        doc.localInsert(doc.text().size(), "more text to grow the oplog past the ratio ");
        writer.append(doc.diffSince(b));
        writer.flush();
    }

    REQUIRE(std::filesystem::exists(tmp.oplogPath()));
    const auto finalOplogSize = std::filesystem::file_size(tmp.oplogPath());
    const auto finalSnapshotSize = std::filesystem::file_size(tmp.snapshotPath());
    INFO("initial snapshot=" << snapshotSize << " final oplog=" << finalOplogSize
                             << " final snapshot=" << finalSnapshotSize);
    // Auto-compaction must have kicked in at least once: the oplog should
    // not have been allowed to grow to kCompactionRatio times the CURRENT
    // snapshot size indefinitely.
    CHECK(finalOplogSize <= storage::kCompactionRatio * finalSnapshotSize);

    storage::LoadResult result = storage::load(tmp.base(), /*agent=*/1);
    CHECK(result.warnings.empty());
    CHECK(result.document.text() == doc.text());
}

TEST_CASE("storage: load() recovers from a truncated oplog tail", "[storage]") {
    TempBase tmp;
    {
        Document doc(5);
        storage::Writer writer(tmp.base(), doc);
        const StateVector before = doc.stateVector();
        doc.localInsert(0, "abc");
        writer.append(doc.diffSince(before));
        writer.flush();
    }
    REQUIRE(std::filesystem::exists(tmp.oplogPath()));

    // Simulate a crash mid-append: chop the last few bytes off the oplog
    // file, landing mid-record.
    const auto fullSize = std::filesystem::file_size(tmp.oplogPath());
    REQUIRE(fullSize > 2);
    std::filesystem::resize_file(tmp.oplogPath(), fullSize - 2);

    storage::LoadResult result = storage::load(tmp.base(), /*agent=*/5);
    // Never refuses to open -- opens with whatever DID parse (here: nothing
    // parsed cleanly, since the file is a single truncated record) plus a
    // warning, rather than throwing or aborting.
    CHECK_FALSE(result.warnings.empty());
    CHECK(result.opsReplayed == 0);
}

TEST_CASE("storage: load() recovers a valid prefix before a truncated trailing record",
          "[storage]") {
    TempBase tmp;
    {
        Document doc(6);
        storage::Writer writer(tmp.base(), doc);
        StateVector before = doc.stateVector();
        doc.localInsert(0, "first");
        writer.append(doc.diffSince(before));
        writer.flush(); // one clean, complete record on disk.
    }
    const auto cleanSize = std::filesystem::file_size(tmp.oplogPath());

    // Append a deliberately truncated SECOND record (a length prefix
    // claiming more bytes than actually follow) directly to the file,
    // simulating a crash partway through appending it.
    {
        std::ofstream out(tmp.oplogPath(), std::ios::binary | std::ios::app);
        std::vector<std::byte> garbage;
        crdt::putVarint(garbage, 500); // claims 500 bytes follow.
        garbage.push_back(std::byte{1});
        garbage.push_back(std::byte{2}); // only 2 actually do.
        out.write(reinterpret_cast<const char*>(garbage.data()),
                  static_cast<std::streamsize>(garbage.size()));
    }
    REQUIRE(std::filesystem::file_size(tmp.oplogPath()) > cleanSize);

    storage::LoadResult result = storage::load(tmp.base(), /*agent=*/6);
    CHECK(result.document.text() == "first"); // the valid prefix was kept.
    CHECK(result.opsReplayed == 1);
    CHECK_FALSE(result.warnings.empty());
}

TEST_CASE("storage: load() recovers from a corrupt snapshot by starting empty", "[storage]") {
    TempBase tmp;
    {
        std::ofstream out(tmp.snapshotPath(), std::ios::binary);
        out << "this is not a valid encoded snapshot";
    }

    storage::LoadResult result = storage::load(tmp.base(), /*agent=*/11);
    CHECK(result.document.agent() == 11);
    CHECK(result.document.text().empty());
    CHECK_FALSE(result.warnings.empty());
}

TEST_CASE("storage: a full offline-edit / restart / reconnect flow converges", "[storage]") {
    // Mirrors the phase's flagship acceptance scenario end-to-end at the
    // crdt::storage level (net/'s own test_support.h-based tests cover the
    // networked half): persist, "restart" (a fresh Document + Writer built
    // from load()), then converge against a peer that never went offline.
    TempBase tmp;
    constexpr AgentId kClientAgent = 21;

    // Session 1: edit, then persist (as if flushing on quit).
    {
        Document doc(kClientAgent);
        storage::Writer writer(tmp.base(), doc);
        const StateVector before = doc.stateVector();
        doc.localInsert(0, "offline edit");
        writer.append(doc.diffSince(before));
        writer.flush();
    }

    // "Restart": load fresh from disk -- this is a NEW Document object,
    // not the one above.
    storage::LoadResult restored = storage::load(tmp.base(), kClientAgent);
    CHECK(restored.document.text() == "offline edit");

    // A peer that was online the whole time and already has different
    // content of its own.
    Document peer(22);
    peer.localInsert(0, "peer content ");

    // Reconnect: two-way diffSince/applyRemote, exactly what the wire sync
    // handshake does (see net/relay_server.cpp's SyncStep1/SyncStep2).
    Document& client = restored.document;
    for (const Op& op : peer.diffSince(client.stateVector()))
        REQUIRE(std::holds_alternative<Applied>(client.applyRemote(op)));
    for (const Op& op : client.diffSince(peer.stateVector()))
        REQUIRE(std::holds_alternative<Applied>(peer.applyRemote(op)));

    CHECK(client.text() == peer.text());
    CHECK(client.text().find("offline edit") != std::string::npos);
    CHECK(client.text().find("peer content") != std::string::npos);
}
