#!/usr/bin/env bash
# Phase 6, task 6.1 #6: flamegraph of the trace-replay hot path (integrate()
# expected to dominate). macOS-only (uses /usr/bin/sample, part of Xcode
# Command Line Tools) -- NOT part of bench/run_all.sh's "one command"
# because it isn't portable to the Linux side of this project's CI matrix,
# and profiling tools are inherently more environment-specific than a
# straight timing benchmark. Run separately:
#
#   brew install flamegraph        # Brendan Gregg's stackcollapse*.pl/awk +
#                                   # flamegraph.pl, one-time
#   bench/run_flamegraph.sh
#
# Produces docs/flamegraph-naive-replay.svg.
#
# Tool selection (per the phase plan's ordered fallback list):
#   1. samply (brew install samply / cargo install samply) -- tried first;
#      records a real profile (`samply record --save-only`) but its own
#      output is Firefox-Profiler JSON, viewed via a local web UI
#      (`samply load`), not an SVG -- no CLI flag to export a static SVG as
#      of samply 0.13.1. Installed and confirmed working in this repo's dev
#      environment, but doesn't produce the deliverable this task asks for
#      (an SVG file in docs/) without manually exporting from the
#      interactive browser UI, which isn't scriptable/reproducible.
#   2. macOS `sample` (Xcode CLT, no root needed for your own child
#      process) + Brendan Gregg's `stackcollapse-sample.awk` +
#      `flamegraph.pl` (`brew install flamegraph`) -- what this script
#      actually uses: `sample` gives a real symbolicated call-tree profile,
#      stackcollapse-sample.awk converts it to the folded-stack format
#      flamegraph.pl expects, flamegraph.pl renders a genuine, standalone,
#      interactive SVG. This is the macOS fallback the phase plan names
#      explicitly ("xctrace/Instruments CLI as a macOS fallback") --
#      `sample` was chosen over driving `xctrace` because it needs no
#      Instruments template/XML wrangling and its output format has an
#      off-the-shelf collapser in the flamegraph toolkit.
#
# What's profiled: BM_Replay_Naive_FullTrace specifically (not the block or
# std::string benchmarks) -- naive's ~40-90s wall-clock (this machine's
# runs varied in that range depending on background load -- see the phase
# report) gives `sample`'s 1ms interval a lot of samples to work with,
# unlike BlockDocument's ~0.6s run, which would barely register a
# meaningful profile. This also directly produces the flamegraph the phase
# plan asks for: "integrate() expected to dominate."

set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

if [[ "$(uname)" != "Darwin" ]]; then
    echo "run_flamegraph.sh: macOS-only (uses /usr/bin/sample). On Linux, use" >&2
    echo "'perf record'/'perf script' + Brendan Gregg's stackcollapse-perf.pl +" >&2
    echo "flamegraph.pl (both installed by 'brew install flamegraph' or your" >&2
    echo "distro's FlameGraph package) against the same bench_replay binary." >&2
    exit 1
fi

for tool in sample flamegraph.pl stackcollapse-sample.awk; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "run_flamegraph.sh: missing '$tool' on PATH." >&2
        if [[ "$tool" != "sample" ]]; then
            echo "  brew install flamegraph" >&2
        fi
        exit 1
    fi
done

if [[ ! -x build/release/bench/bench_replay ]]; then
    echo "run_flamegraph.sh: build/release/bench/bench_replay not found -- build it first:" >&2
    echo "  cmake --preset release && cmake --build --preset release --target bench_replay" >&2
    exit 1
fi
if [[ ! -f bench/data/trace.json ]]; then
    bench/fetch_trace.sh
fi

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

echo "=== launching bench_replay (naive-only) and sampling it for up to 120s ==="
# Launched and PID-captured in the SAME shell as the `sample` call (not
# across separate commands) so there's no race between "process exists"
# and "start sampling it" -- naive's wall-clock varies enough run to run on
# a shared dev machine that a fixed sleep-then-sample two-step was
# observed to sometimes miss the process entirely.
(./build/release/bench/bench_replay --benchmark_filter='BM_Replay_Naive_FullTrace' \
    >"$WORK_DIR/bench_replay.log" 2>&1) &
BENCH_PID=$!
sample "$BENCH_PID" 120 1 -file "$WORK_DIR/naive_profile.txt"
wait "$BENCH_PID"

echo "=== collapsing stacks ==="
stackcollapse-sample.awk "$WORK_DIR/naive_profile.txt" > "$WORK_DIR/naive_collapsed.txt"

echo "=== rendering SVG ==="
mkdir -p docs
flamegraph.pl \
    --title "crdt-edit: naive Document full-trace replay (259,778 ops) hot path" \
    --subtitle "macOS arm64 (Apple M4), Release build, sampled via /usr/bin/sample @1ms" \
    --width 1200 \
    "$WORK_DIR/naive_collapsed.txt" > docs/flamegraph-naive-replay.svg

echo "=== done: docs/flamegraph-naive-replay.svg ==="
grep -o 'title>bench_replay`crdt::Document::integrate[^<]*' docs/flamegraph-naive-replay.svg || true
