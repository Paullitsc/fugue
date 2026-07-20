#!/usr/bin/env bash
# Partition demo (Phase 6, task 6.2 #2): two real `editor` clients converge
# normally, the relay server is killed (simulating a network partition),
# both sides keep editing fully offline, the server comes back, and both
# reconnect and converge to byte-identical text -- the same real-process
# scenario plans/STATUS.md's Phase 3 log describes running manually
# ("[offline: reconnecting in N.Ns]" backoff, editing offline on both
# sides, restart the server, both reconnect and converge"), scripted here
# for reproducible recording. See bench/demos/lib.sh for the shared
# helpers and hero.sh for why this doesn't attach to tmux itself.
#
# < 30s total: ~2.5s connect + a shared line, ~1.5s partition, ~7s offline
# editing on both sides, restart the server, ~4s reconnect + converge,
# ~2s settle.

cd "$(dirname "${BASH_SOURCE[0]}")/../.."
source bench/demos/lib.sh partition

start_relay

tmux new-session -d -s "$SESSION" -x 200 -y 48
tmux split-window -h -t "$SESSION"
launch_editor "$SESSION:0.0" partition Alice alice
launch_editor "$SESSION:0.1" partition Bob bob

sleep 2.5 # let both connect and render.

(
    type_into "$SESSION:0.0" "Shared doc, both online: " 0.05
    sleep 1.2 # let it fully sync before the partition.

    stop_relay
    sleep 1.5 # let both clients notice the drop (reconnect backoff shows in the status bar).

    type_into "$SESSION:0.0" "Alice offline edit." 0.05
    type_into "$SESSION:0.1" "Bob offline edit." 0.05
    sleep 1.0

    start_relay
    sleep 4.0 # reconnect handshake + diffSince catch-up both ways.

    sleep 2.0 # settle so the converged state is visible for a moment.
    tmux kill-session -t "$SESSION"
) &
TYPIST_PID=$!

wait "$TYPIST_PID"
