// Phase 6, task 6.1 #3: the "honest end-to-end" remote-apply path.
//
// bench_replay.cpp's BM_Replay_* time *local* edits -- localInsert/
// localDelete calling integrate() directly. For BlockDocument specifically,
// local edits get a documented fast path (crdt/block_document.cpp) that
// skips the YATA conflict scan entirely, because a local edit's origins are
// always the current immediate left/right neighbors -- provably a no-op
// scan. That fast path does NOT apply to an op arriving from the network:
// its origins are historical, so the receiving replica must run the full
// integrate() scan (block-granularity for BlockDocument, item-granularity
// for Document) no matter how the op was produced. This file measures that
// real path: crdt::encodeOp -> crdt::decodeOp -> apply-if-ready via a
// causal-deferral buffer (the same buffering net/'s OpBuffer and this
// project's editor integration actually use), which is what a joining or
// resyncing peer actually experiences replaying a stream of remote updates.
//
// Two phases per benchmark:
//   1. (untimed setup) replay the trace locally into a SOURCE replica
//      exactly like bench_replay.cpp, then capture the full causal-order op
//      log with ONE diffSince({}) call. (Calling diffSince after every
//      individual edit, which would look like the "obvious" way to do this,
//      is an O(n) scan per call -- see BlockDocument::diffSince/
//      Document::diffSince, both `for (op : opLog_) if (!isCovered(...))
//      ...` -- so doing that inside the replay loop turns an O(n) capture
//      into an accidental O(n^2) one. Bitten by this while developing this
//      benchmark; one diffSince({}) after the full replay is O(n) and
//      returns the same causal-order sequence.)
//   2. (timed) encode each op, decode it back over the exact wire format
//      crdt/encode.cpp defines, and apply it into a FRESH destination
//      replica (a different agent id, standing in for a peer that has never
//      seen this document) via a small causal-deferral buffer -- crdt::
//      OpBuffer for Document; BlockDocument has no OpBuffer overload (see
//      op_buffer.h -- it is frozen to Document's shape per OVERVIEW.md's
//      Shared Contracts), so this file carries the same minimal
//      backend-generic buffer tests/crdt_properties.cpp already defines for
//      exactly this reason, scoped locally here to avoid a cross-directory
//      dependency between bench/ and tests/.
//
// crdt::BlockDocument::applyInsertRemote's origin-resolution walk is
// O(document size) (see block_document.h's own doc comment on charPos --
// "not a Stage C performance target"), unlike local typing's O(1)-amortized
// fast path, so this is expected to be meaningfully slower than
// BM_Replay_Block_FullTrace even though it replays the identical edit
// sequence -- that gap IS the honest number this benchmark exists to
// report. An informal throughput probe across the full trace (not
// committed) showed BlockDocument remote-apply slowing from ~18 ops/ms
// early (small document) to ~4 ops/ms late (document near its ~104K-char
// final size) as the per-op walk cost grows with document size -- tens of
// seconds total, tractable to run once on the full trace, unlike a naive
// O(n^2) blowup -- so this benchmark runs the FULL trace for both backends,
// matching bench_replay.cpp's existing full-trace policy.

#include "block_document.h"
#include "counting_allocator.h"
#include "document.h"
#include "encode.h"
#include "op_buffer.h"
#include "trace.h"

#include <benchmark/benchmark.h>
#include <cstdint>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef BENCH_TRACE_JSON
#define BENCH_TRACE_JSON "data/trace.json"
#endif

namespace {

// crdt::OpBuffer (crdt/op_buffer.h) is frozen to Document& per OVERVIEW.md's
// Shared Contracts -- BlockDocument has no buffer of its own. This is the
// same minimal, backend-generic causal-deferral buffer
// tests/crdt_properties.cpp defines (TestOpBuffer there) for the identical
// reason, duplicated locally rather than shared across bench/tests to avoid
// introducing a cross-directory test-only dependency for a handful of lines.
template <typename Doc> class RemoteApplyBuffer {
public:
    explicit RemoteApplyBuffer(Doc& doc) : doc_(&doc) {}

    void apply(const crdt::Op& op) {
        const crdt::ApplyResult result = doc_->applyRemote(op);
        if (const auto* deferred = std::get_if<crdt::Deferred>(&result)) {
            waiting_[deferred->missingDep].push_back(op);
            ++pendingCount_;
            return;
        }
        drain(opIdentity(op));
    }

    [[nodiscard]] std::size_t pendingCount() const {
        return pendingCount_;
    }

private:
    // Same "what id did applying this op just make available" rule
    // TestOpBuffer uses: an InsertOp's own id, or a DeleteOp's opId (the
    // deleting replica's fresh clock tick -- see docs/WIRE_FORMAT.md §3 on
    // why deletes carry their own id distinct from the target they remove).
    [[nodiscard]] static crdt::Id opIdentity(const crdt::Op& op) {
        return std::visit(
            [](const auto& concrete) -> crdt::Id {
                using T = std::decay_t<decltype(concrete)>;
                if constexpr (std::is_same_v<T, crdt::InsertOp>) {
                    return concrete.id;
                } else {
                    return concrete.opId;
                }
            },
            op);
    }

    void drain(const crdt::Id& landed) {
        auto it = waiting_.find(landed);
        if (it == waiting_.end())
            return;
        std::vector<crdt::Op> ready = std::move(it->second);
        waiting_.erase(it);
        pendingCount_ -= ready.size();
        for (const crdt::Op& op : ready)
            apply(op);
    }

    Doc* doc_;
    std::unordered_map<crdt::Id, std::vector<crdt::Op>> waiting_;
    std::size_t pendingCount_ = 0;
};

// Replays `edits` locally into `source` (untimed setup), then returns the
// FULL causal-order op log via a single diffSince({}) call -- see the
// file-header comment on why this must not be called per-edit.
template <typename Doc>
std::vector<crdt::Op> localReplayThenCaptureOps(Doc& source,
                                                const std::vector<bench::TraceEdit>& edits) {
    for (const bench::TraceEdit& e : edits) {
        if (e.del > 0)
            source.localDelete(e.pos, e.del);
        if (!e.ins.empty())
            source.localInsert(e.pos, e.ins);
    }
    return source.diffSince(crdt::StateVector{});
}

void BM_RemoteApply_Block(benchmark::State& state, const bench::Trace* trace) {
    crdt::BlockDocument source(1);
    const std::vector<crdt::Op> ops = localReplayThenCaptureOps(source, trace->edits);

    std::int64_t peakBytes = 0;
    std::size_t finalLen = 0;
    for (auto _ : state) {
        bench::resetAllocStats();
        crdt::BlockDocument dest(2); // a peer who has never seen this document.
        RemoteApplyBuffer<crdt::BlockDocument> buf(dest);
        for (const crdt::Op& op : ops) {
            const std::vector<std::byte> wire = crdt::encodeOp(op);
            const std::expected<crdt::Op, crdt::DecodeError> decoded = crdt::decodeOp(wire);
            if (!decoded.has_value()) {
                state.SkipWithError("decodeOp failed on the remote-apply path");
                return;
            }
            buf.apply(*decoded);
        }
        if (buf.pendingCount() != 0) {
            state.SkipWithError("remote-apply path left ops permanently deferred (missing dep)");
            return;
        }
        peakBytes = bench::allocStats().peak.load(std::memory_order_relaxed);
        const std::string text = dest.text();
        finalLen = text.size();
        if (text != trace->finalText) {
            state.SkipWithError("BlockDocument remote-apply produced text that doesn't match "
                                "automerge-perf's documented finalText");
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(ops.size()));
    state.counters["ops"] = static_cast<double>(ops.size());
    state.counters["peak_bytes"] = static_cast<double>(peakBytes);
    if (finalLen > 0)
        state.counters["bytes_per_char"] =
            static_cast<double>(peakBytes) / static_cast<double>(finalLen);
}

void BM_RemoteApply_Naive(benchmark::State& state, const bench::Trace* trace) {
    crdt::Document source(1);
    const std::vector<crdt::Op> ops = localReplayThenCaptureOps(source, trace->edits);

    std::int64_t peakBytes = 0;
    std::size_t finalLen = 0;
    for (auto _ : state) {
        bench::resetAllocStats();
        crdt::Document dest(2);
        crdt::OpBuffer buf(dest); // the real crdt::OpBuffer -- Document is its frozen shape.
        for (const crdt::Op& op : ops) {
            const std::vector<std::byte> wire = crdt::encodeOp(op);
            const std::expected<crdt::Op, crdt::DecodeError> decoded = crdt::decodeOp(wire);
            if (!decoded.has_value()) {
                state.SkipWithError("decodeOp failed on the remote-apply path");
                return;
            }
            buf.apply(*decoded);
        }
        if (buf.pendingCount() != 0) {
            state.SkipWithError("remote-apply path left ops permanently deferred (missing dep)");
            return;
        }
        peakBytes = bench::allocStats().peak.load(std::memory_order_relaxed);
        const std::string text = dest.text();
        finalLen = text.size();
        if (text != trace->finalText) {
            state.SkipWithError("Document remote-apply produced text that doesn't match "
                                "automerge-perf's documented finalText");
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(ops.size()));
    state.counters["ops"] = static_cast<double>(ops.size());
    state.counters["peak_bytes"] = static_cast<double>(peakBytes);
    if (finalLen > 0)
        state.counters["bytes_per_char"] =
            static_cast<double>(peakBytes) / static_cast<double>(finalLen);
}

} // namespace

int main(int argc, char** argv) {
    benchmark::Initialize(&argc, argv);

    std::cerr << "Loading " BENCH_TRACE_JSON " ...\n";
    static const bench::Trace trace = bench::loadTrace(BENCH_TRACE_JSON);
    std::cerr << "edits=" << trace.edits.size() << "\n";

    // Both backends run the full 259,778-op trace once -- see the
    // file-header comment for why this is tractable (tens of seconds, not
    // an O(n^2) blowup) despite neither backend's remote-apply path getting
    // the local-edit fast path.
    benchmark::RegisterBenchmark("BM_RemoteApply_Block_FullTrace", BM_RemoteApply_Block, &trace)
        ->Iterations(1)
        ->Unit(benchmark::kMillisecond);
    benchmark::RegisterBenchmark("BM_RemoteApply_Naive_FullTrace", BM_RemoteApply_Naive, &trace)
        ->Iterations(1)
        ->Unit(benchmark::kMillisecond);

    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
}
