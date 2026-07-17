#!/usr/bin/env bash
# Fetches the automerge-perf editing trace (automerge/automerge-perf,
# edit-by-index/editing-trace.js) and converts it to bench/data/trace.json
# for bench/trace.{h,cpp} to load. See plans/phase-2-crdt.md, Stage D.
#
# bench/data/ is gitignored -- this script is how you (re)populate it. Run it
# once before running bench_replay:
#
#   ./bench/fetch_trace.sh
#
# Set FORCE=1 to re-fetch/re-convert even if trace.json already exists.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DATA_DIR="$SCRIPT_DIR/data"
TRACE_URL="https://raw.githubusercontent.com/automerge/automerge-perf/master/edit-by-index/editing-trace.js"
TRACE_JS="$DATA_DIR/editing-trace.js"
TRACE_JSON="$DATA_DIR/trace.json"

mkdir -p "$DATA_DIR"

if [[ -f "$TRACE_JSON" && "${FORCE:-0}" != "1" ]]; then
    echo "bench/data/trace.json already exists -- skipping fetch (set FORCE=1 to redo)."
    exit 0
fi

echo "Fetching automerge-perf editing trace from $TRACE_URL ..."
curl -sSfL "$TRACE_URL" -o "$TRACE_JS"

echo "Converting to $TRACE_JSON ..."
python3 "$SCRIPT_DIR/convert_trace.py" "$TRACE_JS" "$TRACE_JSON"

echo "Done. Expected counts: 259778 edits = 182315 inserts + 77463 deletes, final text 104852 chars."
