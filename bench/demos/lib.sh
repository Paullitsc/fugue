#!/usr/bin/env bash
# Shared helpers for the Phase 6 demo-recording scripts (bench/demos/*.sh),
# each driven by a matching *.tape file via `vhs` (bench/demos/record_all.sh).
# Every demo runs the REAL relay_server_main/editor/agent binaries from a
# Release build over real 127.0.0.1 sockets -- no faked terminal output,
# matching every prior phase's "don't fake a demo" rule (see plans/STATUS.md's
# Phase 3/4/5 log entries for the same real-process, tmux-driven pattern this
# reuses for automated *recording* instead of a one-off manual run). Each demo
# script is self-contained and reproducible: wipes its own scratch data
# directory before every run, uses a fixed port + doc name, and tears down
# every process/tmux session it started on exit (success or failure).
#
# Usage: `source lib.sh <demo-name>` from a demo script, then call
# start_relay/stop_relay/type_into/etc. Must be sourced, not executed.

set -euo pipefail

DEMO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$DEMO_ROOT/../.." && pwd)"
BUILD_DIR="${DEMO_BUILD_DIR:-$REPO_ROOT/build/release}"

EDITOR_BIN="$BUILD_DIR/editor/editor"
AGENT_BIN="$BUILD_DIR/agent/agent"
RELAY_BIN="$BUILD_DIR/net/relay_server_main"

for bin in "$EDITOR_BIN" "$AGENT_BIN" "$RELAY_BIN"; do
    if [[ ! -x "$bin" ]]; then
        echo "demo: missing $bin -- build a Release preset first:" >&2
        echo "  cmake --preset release && cmake --build --preset release" >&2
        exit 1
    fi
done

DEMO_NAME="${1:?usage: source lib.sh <demo-name>}"
PORT="${DEMO_PORT:-8791}"
RUN_DIR="$DEMO_ROOT/.run/$DEMO_NAME" # gitignored scratch dir, one per demo.
SESSION="crdt_demo_$DEMO_NAME"

rm -rf "$RUN_DIR"
mkdir -p "$RUN_DIR"

# Defensive: forcibly free $PORT before starting anything. Found necessary
# during development -- if a PRIOR demo run's relay_server_main is killed
# abruptly (its own shell's EXIT trap never runs, e.g. SIGKILL from an
# interrupted terminal/session rather than a clean stop), it stays bound to
# $PORT holding OLD persisted room state. Every later "fresh" run's
# wait_for_port only checks that *something* answers on the port, which a
# leftover stale server satisfies just as well as a real fresh one, so a
# rerun would silently join the OLD server's room instead of a clean one --
# reproduced during development as a real, confusing failure (relay log
# showed hundreds of pre-existing ops replayed at join, from typing
# accumulated across earlier runs). Not a relay_server_main bug; a
# throwaway-script process-hygiene gap this closes rather than papers over.
kill_port() {
    local port="$1"
    local pids
    pids="$(lsof -ti "tcp:$port" 2>/dev/null || true)"
    if [[ -n "$pids" ]]; then
        # shellcheck disable=SC2086
        kill -9 $pids 2>/dev/null || true
        sleep 0.3
    fi
}
kill_port "$PORT"

RELAY_PID=""
AGENT_PID=""

cleanup() {
    tmux kill-session -t "$SESSION" >/dev/null 2>&1 || true
    if [[ -n "$AGENT_PID" ]]; then
        kill "$AGENT_PID" >/dev/null 2>&1 || true
    fi
    if [[ -n "$RELAY_PID" ]]; then
        kill "$RELAY_PID" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

wait_for_port() {
    local port="$1"
    for _ in $(seq 1 100); do
        if nc -z 127.0.0.1 "$port" 2>/dev/null; then
            return 0
        fi
        sleep 0.1
    done
    echo "demo: nothing came up listening on port $port" >&2
    exit 1
}

wait_for_port_closed() {
    local port="$1"
    for _ in $(seq 1 100); do
        if ! nc -z 127.0.0.1 "$port" 2>/dev/null; then
            return 0
        fi
        sleep 0.1
    done
    echo "demo: port $port never closed" >&2
    exit 1
}

start_relay() {
    ( cd "$RUN_DIR" && exec "$RELAY_BIN" "$PORT" --data-dir "$RUN_DIR" ) &
    RELAY_PID=$!
    wait_for_port "$PORT"
}

stop_relay() {
    if [[ -n "$RELAY_PID" ]]; then
        kill "$RELAY_PID" >/dev/null 2>&1 || true
        wait "$RELAY_PID" 2>/dev/null || true
        RELAY_PID=""
    fi
    wait_for_port_closed "$PORT"
}

# Sends the tmux command to launch a real `editor --connect` client into
# `target` (a tmux pane), with its OWN isolated CWD (`$RUN_DIR/$subdir`) so
# its local-first persistence (crdt/storage.h: `<docName>.snapshot`/
# `<docName>.oplog`, written relative to the process's CWD) never collides
# with another pane's, or with a leftover file from a PRIOR run of this or
# any other demo script. Found necessary during development: launching
# `editor` without first `cd`-ing gave every pane the SAME default CWD
# (wherever the tmux session itself was created from), so two panes using
# the same --doc name silently shared (and stomped on) one on-disk
# snapshot/oplog pair, and successive demo runs kept accumulating on top of
# whatever a PRIOR run had already written there -- reproduced as
# real, confusing, growing/duplicated document content across runs that
# looked like a sync bug but wasn't one; real machines in real usage don't
# share a filesystem this way, so this is purely a same-machine demo
# artifact, not a product bug.
launch_editor() {
    local target="$1" doc="$2" name="$3" subdir="$4"
    mkdir -p "$RUN_DIR/$subdir"
    tmux send-keys -t "$target" \
        "cd '$RUN_DIR/$subdir' && '$EDITOR_BIN' --connect 127.0.0.1:$PORT --doc '$doc' --as '$name'" \
        Enter
}

start_agent() {
    local doc="$1" name="${2:-Claude (agent)}"
    ( cd "$RUN_DIR" && exec "$AGENT_BIN" --connect "127.0.0.1:$PORT" --doc "$doc" --as "$name" \
        --brain fake ) &
    AGENT_PID=$!
}

# Moves a pane's LOCAL cursor to the true end of the document before typing.
# Necessary because each editor client's cursor is its own local UI state,
# not something a remote peer's edits move -- a pane that's been sitting
# idle (or that just joined and caught up via sync) keeps whatever cursor
# position it started at even as the document grows around it. There's no
# single "jump to document end" key bound (editor/keymap.h has per-line
# Home/End and Page Up/Down only), so this presses Down/Right far more times
# than this demo's tiny (a handful of lines) documents could ever have,
# which harmlessly clamps at the true end (same "sticky preferred column"
# vertical-movement logic from Phase 1 -- moving past the last line/column
# is a no-op, not a crash or wraparound).
#
# Deliberately uses ONLY Down/Right, not End: `tmux send-keys ... End` was
# tried first and found to silently corrupt the document (verified with a
# single, un-networked `editor` instance -- not a race with a remote peer)
# -- a detached tmux session (no client ever attached, which is exactly
# this demo's setup, see hero.tape/etc. attaching only to WATCH, well after
# the pane already exists) doesn't reliably translate the "End" key name to
# the same byte sequence FTXUI expects, and the resulting garbage bytes get
# parsed as something else, up to and including a stray delete/backspace
# that silently merges two lines back together. Reproduced in isolation:
# "Line one.<Enter>" + Down + End on a bare, un-networked `editor` yields
# ONE merged line, not two -- vs. Down + Right (this function), which is
# correct. Down and Right alone were each verified reliable the same way;
# this is a tmux/pty key-translation quirk specific to a never-attached
# session, not an editor bug (Home/End work fine for a real interactive
# user, whose real terminal keeps tmux's key tables in sync) -- flagged
# here rather than worked around inside editor/, which this phase must not
# touch.
goto_doc_end() {
    local target="$1"
    tmux send-keys -t "$target" -N 60 Down
    tmux send-keys -t "$target" -N 300 Right
}

# Sends literal text into a tmux pane, a few characters at a time with a
# small delay, so the recording shows realistic (not instantaneous) typing.
# tmux send-keys -l sends bytes literally (no keybinding interpretation).
# Always jumps to the document's true end first -- see goto_doc_end.
type_into() {
    local target="$1" text="$2" delay="${3:-0.05}"
    local i char
    goto_doc_end "$target"
    for ((i = 0; i < ${#text}; i++)); do
        char="${text:$i:1}"
        tmux send-keys -t "$target" -l -- "$char"
        sleep "$delay"
    done
}

send_keys() {
    local target="$1"
    shift
    tmux send-keys -t "$target" "$@"
}
