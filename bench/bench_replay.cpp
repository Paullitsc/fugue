// Stage D benchmark harness (plans/phase-2-crdt.md): replays the
// automerge-perf editing trace (bench/data/trace.json, produced by
// bench/fetch_trace.sh -- run that first) through:
//   1. crdt::BlockDocument   (the Stage C "after" story)
//   2. crdt::Document        (the Stage A naive "before" story)
//   3. std::string           (speed-of-light baseline, no CRDT metadata)
//
// Reports ops/sec + wall-clock (Google Benchmark's normal per-iteration
// timing) and bytes-per-final-char (via a process-wide counting allocator,
// see counting_allocator.h, reset immediately before each replay and read
// immediately after -- excludes the trace data itself and any one-off
// materialization scratch space).
//
// An earlier probe (see git history / STATUS.md) measured naive Document at
// ~37s for the full 259,778-op trace in a Release build -- slow, but
// tractable to run once, so unlike the phase file's contingency ("if
// impractically slow, benchmark a documented prefix"), this harness runs
// naive on the FULL trace too, not a prefix. Iterations(1) is used for both
// CRDT replays specifically so Google Benchmark doesn't try to repeat a
// 37-second operation.

#include "block_document.h"
#include "counting_allocator.h"
#include "document.h"
#include "trace.h"

#include <benchmark/benchmark.h>
#include <cstdint>
#include <iostream>
#include <string>

#ifndef BENCH_TRACE_JSON
#define BENCH_TRACE_JSON "data/trace.json"
#endif

namespace {

template <typename Doc> void replayInto(Doc& doc, const std::vector<bench::TraceEdit>& edits) {
    for (const bench::TraceEdit& e : edits) {
        if (e.del > 0)
            doc.localDelete(e.pos, e.del);
        if (!e.ins.empty())
            doc.localInsert(e.pos, e.ins);
    }
}

// ---- 1. Full trace replay: naive Document vs. BlockDocument -------------
// Also reports bytes-per-final-char via the counting allocator (benchmark
// group 2 -- memory -- piggybacks on the same replay rather than paying for
// a second one).

void BM_Replay_Block(benchmark::State& state, const bench::Trace* trace) {
    std::int64_t peakBytes = 0;
    std::size_t finalLen = 0;
    std::size_t finalBlockCount = 0;
    for (auto _ : state) {
        bench::resetAllocStats();
        crdt::BlockDocument doc(1);
        replayInto(doc, trace->edits);
        peakBytes = bench::allocStats().peak.load(std::memory_order_relaxed);
        finalBlockCount = doc.blockCount();
        const std::string text = doc.text();
        finalLen = text.size();
        if (text != trace->finalText) {
            state.SkipWithError("BlockDocument replay produced text that doesn't match "
                                "automerge-perf's documented finalText");
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(trace->edits.size()));
    state.counters["peak_bytes"] = static_cast<double>(peakBytes);
    state.counters["blocks"] = static_cast<double>(finalBlockCount);
    if (finalLen > 0)
        state.counters["bytes_per_char"] =
            static_cast<double>(peakBytes) / static_cast<double>(finalLen);
}

void BM_Replay_Naive(benchmark::State& state, const bench::Trace* trace) {
    std::int64_t peakBytes = 0;
    std::size_t finalLen = 0;
    std::size_t finalItemCount = 0;
    for (auto _ : state) {
        bench::resetAllocStats();
        crdt::Document doc(1);
        replayInto(doc, trace->edits);
        peakBytes = bench::allocStats().peak.load(std::memory_order_relaxed);
        finalItemCount = doc.itemCount();
        const std::string text = doc.text();
        finalLen = text.size();
        if (text != trace->finalText) {
            state.SkipWithError(
                "Document replay produced text that doesn't match automerge-perf's documented "
                "finalText");
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(trace->edits.size()));
    state.counters["peak_bytes"] = static_cast<double>(peakBytes);
    state.counters["items"] = static_cast<double>(finalItemCount);
    if (finalLen > 0)
        state.counters["bytes_per_char"] =
            static_cast<double>(peakBytes) / static_cast<double>(finalLen);
}

// ---- 3. std::string baseline: speed-of-light, no CRDT metadata at all ---

void BM_Replay_StdString(benchmark::State& state, const bench::Trace* trace) {
    std::string result;
    for (auto _ : state) {
        std::string s;
        for (const bench::TraceEdit& e : trace->edits) {
            if (e.del > 0)
                s.erase(e.pos, e.del);
            if (!e.ins.empty())
                s.insert(e.pos, e.ins);
        }
        result = s;
    }
    if (result != trace->finalText) {
        state.SkipWithError(
            "std::string replay produced text that doesn't match automerge-perf's documented "
            "finalText");
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(trace->edits.size()));
}

} // namespace

int main(int argc, char** argv) {
    benchmark::Initialize(&argc, argv);

    std::cerr << "Loading " BENCH_TRACE_JSON " ...\n";
    // `static`: RegisterBenchmark's lambdas capture a pointer to this and
    // must outlive RunSpecifiedBenchmarks().
    static const bench::Trace trace = bench::loadTrace(BENCH_TRACE_JSON);
    std::cerr << "edits=" << trace.edits.size() << " inserts=" << trace.insertCount()
              << " deletes=" << trace.deleteCount()
              << " finalText.size()=" << trace.finalText.size() << "\n";

    if (trace.edits.size() != 259778 || trace.insertCount() != 182315 ||
        trace.deleteCount() != 77463 || trace.finalText.size() != 104852) {
        std::cerr << "WARNING: trace counts do not match the documented automerge-perf numbers "
                     "(259778 edits = 182315 inserts + 77463 deletes, final text 104852 chars). "
                     "Re-run bench/fetch_trace.sh -- something is wrong with the fetched/converted "
                     "trace.\n";
    }

    benchmark::RegisterBenchmark("BM_Replay_Block_FullTrace", BM_Replay_Block, &trace)
        ->Iterations(1)
        ->Unit(benchmark::kMillisecond);
    benchmark::RegisterBenchmark("BM_Replay_Naive_FullTrace", BM_Replay_Naive, &trace)
        ->Iterations(1)
        ->Unit(benchmark::kMillisecond);
    benchmark::RegisterBenchmark("BM_Replay_StdString_FullTrace", BM_Replay_StdString, &trace)
        ->Unit(benchmark::kMillisecond);

    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
}
