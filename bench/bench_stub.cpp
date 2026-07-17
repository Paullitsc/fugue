#include "document.h"

#include <benchmark/benchmark.h>

// Minimal real benchmark proving Google Benchmark links against the actual
// crdt library (sequential single-replica typing). The automerge-perf trace
// replay harness (naive vs. block, before/after numbers) is Stage D's full
// deliverable -- see plans/phase-2-crdt.md and bench/fetch_trace.sh.
static void BM_SequentialLocalInsert(benchmark::State& state) {
    const auto n = static_cast<std::size_t>(state.range(0));
    for (auto _ : state) {
        crdt::Document doc(1);
        for (std::size_t i = 0; i < n; ++i) {
            benchmark::DoNotOptimize(doc.localInsert(i, "x"));
        }
        benchmark::DoNotOptimize(doc.text());
    }
    state.SetComplexityN(state.range(0));
}
BENCHMARK(BM_SequentialLocalInsert)->Range(1 << 6, 1 << 12)->Complexity();

BENCHMARK_MAIN();
