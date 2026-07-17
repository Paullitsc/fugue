#include "crdt.h"

#include <benchmark/benchmark.h>

// Placeholder proving Google Benchmark links and runs. The automerge-perf
// trace replay harness is built in Phase 2 (Stage D) — see plans/phase-2-crdt.md.
static void BM_Placeholder(benchmark::State& state) {
    for (auto _ : state) {
        benchmark::DoNotOptimize(crdt::placeholder_version());
    }
}
BENCHMARK(BM_Placeholder);

BENCHMARK_MAIN();
