#!/usr/bin/env bash
# Hero demo (Phase 6, task 6.2 #1): two real `editor` clients, side by side
# in a tmux split, connected to a real `relay_server_main`, live-typing at
# the same time -- demonstrates real-time sync and colored named remote
# cursors.
#
# This script deliberately does NOT attach to the tmux session itself (an
# unattended `tmux attach` needs a real controlling terminal, which this
# script doesn't have when launched by a recording tool or a plain
# background job -- see bench/demos/hero.tape, which is what actually
# attaches, from inside a real pty ttyd/vhs provides). This script's job is
# only to bring the session and both editors up, drive the typing, and hold
# the process open (via `wait`) until the typing is done and the session is
# torn down -- run it directly (`bash bench/demos/hero.sh`) and attach from
# another real terminal (`tmux attach -t crdt_demo_hero`) to watch it live.
#
# < 30s total: ~2.5s connect, ~14s interleaved typing, ~1.5s settle, then
# this script kills the tmux session itself so the recorder's `Sleep`
# doesn't need to guess when to stop.

cd "$(dirname "${BASH_SOURCE[0]}")/../.."
source bench/demos/lib.sh hero

start_relay

tmux new-session -d -s "$SESSION" -x 200 -y 48
tmux split-window -h -t "$SESSION"
launch_editor "$SESSION:0.0" hero Alice alice
launch_editor "$SESSION:0.1" hero Bob bob

sleep 2.5 # let both connect and render before typing starts.

(
    type_into "$SESSION:0.0" "Alice: let's write the intro together." 0.06
    sleep 0.6
    tmux send-keys -t "$SESSION:0.0" Enter
    type_into "$SESSION:0.1" "Bob: sounds good, I'll add the second line." 0.06
    sleep 0.6
    tmux send-keys -t "$SESSION:0.1" Enter
    type_into "$SESSION:0.0" "Two terminals, one CRDT document." 0.06
    sleep 3.0
    tmux kill-session -t "$SESSION"
) &
TYPIST_PID=$!

wait "$TYPIST_PID"
