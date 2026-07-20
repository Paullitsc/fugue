// Phase 6, task 6.1 #4: real wire-protocol payload sizes.
//
// Not a Google Benchmark target (there's nothing worth timing here -- the
// interesting number is BYTES, not throughput) -- a small standalone
// program, same spirit as bench/trace.h's own hand-rolled loader. Answers
// two questions with the REAL net:: encoders (net/protocol.{h,cpp}), not a
// hand-estimate:
//
//   1. How big is a SyncStep2 (the "catch a reconnecting/joining peer up"
//      message, docs/WIRE_FORMAT.md §5) for a peer that's 100 / 1,000 /
//      10,000 ops behind the automerge-perf trace's fully-replayed
//      document?
//   2. How big is an average Update frame (docs/WIRE_FORMAT.md §5, "usually
//      one op") -- i.e. what does one real keystroke cost on the wire,
//      amortized over the whole trace?
//
// Both numbers use the naive (per-character) crdt::Document's op stream,
// not BlockDocument's: crdt_properties.cpp's differential property
// ("naive and block agree" -- byte-identical op logs for the same input
// script) already establishes that the two backends produce IDENTICAL Op
// sequences for the same edit sequence -- block compression changes how a
// replica stores items internally, never what an individual wire Op looks
// like -- so there is exactly one real answer here, not a naive-vs-block
// pair.

#include "document.h"
#include "protocol.h"
#include "trace.h"

#include <cstdio>
#include <numeric>
#include <vector>

namespace {

// A "lagging peer who's seen the first `prefixLen` ops" state vector,
// computed DIRECTLY from the ops' own id fields rather than by replaying
// `prefixLen` ops through a real Document. This is deliberately not
// `replayCausalOrder(...).stateVector()` -- Document::applyInsertLocal/
// applyDeleteLocal's state-vector update (crdt/document.cpp) is exactly
// `stateVector_[op.id.agent] = op.id.seq + content.size() - 1` (insert) /
// `stateVector_[op.opId.agent] = op.opId.seq` (delete), and critically that
// update never reads `items_` -- so computing it directly, without paying
// for a real O(prefixLen^2) naive-Document replay (the same O(n^2)
// integrate() cost bench_replay.cpp's naive numbers document) just to
// throw the reconstructed document away afterwards, produces the identical
// StateVector Document::applyRemote would have. This is the one place in
// bench/ that exploits this trace's single-agent structure instead of
// going through a generic replica -- documented here so it isn't mistaken
// for the general-purpose way to compute a state vector.
crdt::StateVector stateVectorAfterPrefix(const std::vector<crdt::Op>& ops, std::size_t prefixLen) {
    crdt::StateVector sv;
    for (std::size_t i = 0; i < prefixLen; ++i) {
        std::visit(
            [&sv](const auto& concrete) {
                using T = std::decay_t<decltype(concrete)>;
                if constexpr (std::is_same_v<T, crdt::InsertOp>) {
                    sv[concrete.id.agent] = concrete.id.seq + concrete.content.size() - 1;
                } else {
                    sv[concrete.opId.agent] = concrete.opId.seq;
                }
            },
            ops[i]);
    }
    return sv;
}

std::size_t syncStep2WireBytes(const std::vector<crdt::Op>& diff) {
    const std::vector<std::byte> body =
        net::encodeSync(net::SyncMessage{net::SyncStep2{.ops = diff}});
    const std::vector<std::byte> frame = net::encodeFrame(net::TopType::Sync, body);
    return frame.size();
}

std::size_t updateWireBytes(const crdt::Op& op) {
    const std::vector<std::byte> body = net::encodeSync(net::SyncMessage{net::Update{.ops = {op}}});
    const std::vector<std::byte> frame = net::encodeFrame(net::TopType::Sync, body);
    return frame.size();
}

} // namespace

int main() {
    std::fprintf(stderr, "Loading bench/data/trace.json ...\n");
    const bench::Trace trace = bench::loadTrace("data/trace.json");

    // Full replay (naive Document -- see file header for why naive, not
    // block) to get the real, complete, causal-order op log.
    crdt::Document full(1);
    for (const bench::TraceEdit& e : trace.edits) {
        if (e.del > 0)
            full.localDelete(e.pos, e.del);
        if (!e.ins.empty())
            full.localInsert(e.pos, e.ins);
    }
    const std::vector<crdt::Op> allOps = full.diffSince(crdt::StateVector{});
    std::fprintf(stderr,
                 "full trace: %zu edits -> %zu ops (final text %zu chars)\n",
                 trace.edits.size(),
                 allOps.size(),
                 full.text().size());

    // ---- 1. SyncStep2 size at representative divergences -----------------
    std::printf("== SyncStep2 size by divergence (peer N ops behind) ==\n");
    for (const std::size_t behind : {std::size_t{100}, std::size_t{1000}, std::size_t{10000}}) {
        if (behind >= allOps.size()) {
            std::printf(
                "  behind=%zu: skipped (trace only has %zu ops total)\n", behind, allOps.size());
            continue;
        }
        const std::size_t caughtUpThrough = allOps.size() - behind;
        const crdt::StateVector laggingPeerSv = stateVectorAfterPrefix(allOps, caughtUpThrough);

        const std::vector<crdt::Op> diff = full.diffSince(laggingPeerSv);
        if (diff.size() != behind) {
            std::fprintf(stderr,
                         "FATAL: expected diffSince() to return exactly %zu ops, got %zu -- "
                         "the trace isn't the single linear history this program assumes.\n",
                         behind,
                         diff.size());
            return 1;
        }
        const std::size_t wireBytes = syncStep2WireBytes(diff);
        std::printf("  %6zu ops behind: SyncStep2 = %8zu bytes (%.2f bytes/op)\n",
                    behind,
                    wireBytes,
                    static_cast<double>(wireBytes) / static_cast<double>(behind));
    }

    // ---- 2. Average Update bytes per keystroke ---------------------------
    // "Usually one op per Update" (docs/WIRE_FORMAT.md §5) is the live-typing
    // case this measures -- one frame per keystroke, exactly what net::Client
    // sends on every localInsert/localDelete flush.
    std::size_t insertBytes = 0, insertCount = 0;
    std::size_t deleteBytes = 0, deleteCount = 0;
    for (const crdt::Op& op : allOps) {
        const std::size_t bytes = updateWireBytes(op);
        if (std::holds_alternative<crdt::InsertOp>(op)) {
            insertBytes += bytes;
            ++insertCount;
        } else {
            deleteBytes += bytes;
            ++deleteCount;
        }
    }
    const std::size_t totalBytes = insertBytes + deleteBytes;
    const std::size_t totalCount = insertCount + deleteCount;

    std::printf("\n== Average Update frame size (one op per frame, \"per keystroke\") ==\n");
    std::printf("  insert ops: %8zu, avg %.2f bytes/frame\n",
                insertCount,
                static_cast<double>(insertBytes) / static_cast<double>(insertCount));
    std::printf("  delete ops: %8zu, avg %.2f bytes/frame\n",
                deleteCount,
                static_cast<double>(deleteBytes) / static_cast<double>(deleteCount));
    std::printf("  overall:    %8zu, avg %.2f bytes/frame\n",
                totalCount,
                static_cast<double>(totalBytes) / static_cast<double>(totalCount));

    return 0;
}
