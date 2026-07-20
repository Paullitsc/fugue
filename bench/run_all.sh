#!/usr/bin/env bash
# Phase 6, task 6.1: regenerates every benchmark number that appears in
# README.md, in one command, against a Release build -- see the phase
# plan's #1 pitfall ("never benchmark Debug"). Configures/builds a Release
# preset if one doesn't already exist, fetches the automerge-perf trace if
# needed, then runs, in order:
#
#   1. bench_replay        -- local trace replay: BlockDocument vs. naive
#                              Document vs. std::string baseline. ops/sec,
#                              wall-clock, peak bytes, bytes/char.
#   2. bench_remote_apply   -- the honest end-to-end remote-apply path
#                              (encode -> decode -> applyRemote), both
#                              backends, full trace.
#   3. bench_sync_payload   -- real SyncStep2 wire sizes at 100/1k/10k-op
#                              divergence, average Update bytes/keystroke.
#   4. crdt property suite  -- convergence-scale run: bumps RapidCheck's
#                              trial count (RC_PARAMS) well past the
#                              default and reports the real wall-clock and
#                              trial count for this run, zero divergence.
#
# Every run's raw output is saved under bench/results/ (gitignored -- these
# are regenerated, not committed) AND echoed to stdout, so both a human
# skimming the terminal and a diff against a prior results/ directory can
# confirm the numbers. Nothing in this script edits README.md automatically
# -- the numbers are copied in by hand after eyeballing the results (see the
# phase report for the exact values as of this repo's current state).
#
# Usage:
#   bench/run_all.sh                       # default: RC_PARAMS=200000
#   RC_PARAMS_MAX_SUCCESS=20000 bench/run_all.sh   # faster, smaller headline number
#
# Does NOT attempt the flamegraph (docs/*.svg) -- that requires an
# interactive profiler (samply/sample+FlameGraph/Instruments) and, on this
# project's macOS dev machine, was generated separately via
# bench/run_flamegraph.sh (macOS-only, not part of "one command" since it's
# not portable to the Linux CI matrix). See that script and the phase
# report for how it was produced.

set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

RESULTS_DIR="bench/results"
mkdir -p "$RESULTS_DIR"

# ---- 0. Hardware / toolchain fingerprint, for the README's methodology
# caption -- printed AND saved, since "numbers without hardware/compiler
# are meaningless" (phase plan pitfall). ---------------------------------
{
    echo "=== bench/run_all.sh: hardware / toolchain fingerprint ==="
    date
    echo "--- uname ---"
    uname -a
    if [[ "$(uname)" == "Darwin" ]]; then
        sysctl -n machdep.cpu.brand_string 2>/dev/null || true
        sw_vers 2>/dev/null || true
    elif [[ -r /proc/cpuinfo ]]; then
        grep -m1 "model name" /proc/cpuinfo || true
    fi
    echo "--- compiler ---"
    ${CXX:-c++} --version | head -1
    echo "--- cmake ---"
    cmake --version | head -1
} | tee "$RESULTS_DIR/00_fingerprint.txt"

# ---- 1. Release build ---------------------------------------------------
if [[ ! -d build/release ]]; then
    echo "=== configuring release preset ==="
    cmake --preset release
fi
echo "=== building release preset (bench targets + property tests) ==="
cmake --build --preset release --target bench_replay bench_remote_apply bench_sync_payload unit_tests -j "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"

# Guard against the #1 pitfall the phase plan calls out by name: confirm
# the binaries we're about to run were actually compiled with
# CMAKE_BUILD_TYPE=Release, not silently pointing at a debug build.
BUILD_TYPE="$(grep -m1 '^CMAKE_BUILD_TYPE:' build/release/CMakeCache.txt | cut -d= -f2)"
if [[ "$BUILD_TYPE" != "Release" ]]; then
    echo "run_all.sh: build/release/CMakeCache.txt says CMAKE_BUILD_TYPE=$BUILD_TYPE," >&2
    echo "not Release -- refusing to report benchmark numbers from a non-Release build." >&2
    exit 1
fi

# ---- 2. automerge-perf trace ---------------------------------------------
if [[ ! -f bench/data/trace.json ]]; then
    echo "=== fetching automerge-perf trace ==="
    bench/fetch_trace.sh
fi

# ---- 3. Local replay: naive vs. block vs. std::string --------------------
echo "=== bench_replay (local trace replay) ==="
./build/release/bench/bench_replay 2>&1 | tee "$RESULTS_DIR/01_replay.txt"

# ---- 4. Remote-apply path (encode -> decode -> applyRemote) --------------
echo "=== bench_remote_apply (honest end-to-end remote-apply path) ==="
./build/release/bench/bench_remote_apply 2>&1 | tee "$RESULTS_DIR/02_remote_apply.txt"

# ---- 5. Sync payload sizes ------------------------------------------------
echo "=== bench_sync_payload (SyncStep2 / Update wire sizes) ==="
(cd bench && ../build/release/bench/bench_sync_payload) 2>&1 | tee "$RESULTS_DIR/03_sync_payload.txt"

# ---- 6. Convergence-scale property run ------------------------------------
# 10 rc::prop bodies (4 naive + 4 block + 2 differential, see
# tests/crdt_properties.cpp) each run RC_PARAMS_MAX_SUCCESS trials, plus a
# fixed ~2,000 trials from the targeted interleaving-anomaly TEST_CASEs
# (not RC_PARAMS-controlled -- they loop a fixed count internally). N
# replicas range 2..5, scripts up to 40 ops each (crdt_properties.cpp's
# genScript/rc::gen::inRange calls are the source of truth for these
# ranges if this comment ever drifts from the code).
RC_PARAMS_MAX_SUCCESS="${RC_PARAMS_MAX_SUCCESS:-200000}"
echo "=== crdt property suite: convergence-scale run (RC_PARAMS max_success=$RC_PARAMS_MAX_SUCCESS) ==="
{
    echo "RC_PARAMS max_success=$RC_PARAMS_MAX_SUCCESS"
    echo "10 rc::prop bodies x max_success = $((RC_PARAMS_MAX_SUCCESS * 10)) generated trials,"
    echo "plus ~2,000 fixed-count interleaving-anomaly trials (not RC_PARAMS-controlled)."
    time RC_PARAMS="max_success=$RC_PARAMS_MAX_SUCCESS" ./build/release/tests/unit_tests "[crdt]"
} 2>&1 | tee "$RESULTS_DIR/04_convergence_scale.txt"

echo ""
echo "=== done. Raw output saved under $RESULTS_DIR/ (gitignored). ==="
echo "See docs/ for the flamegraph SVG (bench/run_flamegraph.sh, macOS-only, run separately)."
