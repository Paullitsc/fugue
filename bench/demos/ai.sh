#!/usr/bin/env bash
# AI-suggestion demo (Phase 6, task 6.2 #3): a real `editor` (human) and a
# real headless `agent --brain fake` (FakeBrain -- deterministic, no network
# calls, see agent/fake_brain.cpp) connected through a real
# `relay_server_main`. The human types a sentence with the typo "teh"; the
# agent's typo-fix rule (agent/fake_brain.cpp's kTypoFixes table has an
# exact "teh" -> "the" entry) proposes a correction after its ~2s debounce
# (agent/runner.h's config_.debounceInterval); the human accepts with
# Ctrl-A (editor/keymap.cpp: Action::kSuggestionAccept); the corrected text
# integrates as an ordinary CRDT edit. This is the exact scenario
# plans/STATUS.md's Phase 5 log describes running manually end to end
# ("human typed 'I teh cat sat on the mat' ... agent proposed a fix ...
# human accepted with Ctrl-A"), scripted here for reproducible recording.
#
# Single pane (just the human's editor) is enough to show the whole story:
# the agent has no TUI of its own (agent/main.cpp is headless by design),
# and its proposal/presence show up inside the human's own editor.
#
# < 30s total: ~2s connect, ~3s typing the typo, ~3s debounce wait for the
# suggestion, ~2s accept + settle.

cd "$(dirname "${BASH_SOURCE[0]}")/../.."
source bench/demos/lib.sh ai

start_relay

tmux new-session -d -s "$SESSION" -x 140 -y 44
launch_editor "$SESSION:0.0" ai Human human

sleep 1.5 # let the human's editor connect before the agent joins.

start_agent ai "Claude (agent)"

sleep 1.5 # let the agent join and the human's editor render its presence.

(
    type_into "$SESSION:0.0" "I teh cat sat on the mat" 0.06
    sleep 3.5 # agent's debounce interval (~2s) + reconcile/propose round trip.
    tmux send-keys -t "$SESSION:0.0" C-a # Action::kSuggestionAccept.
    sleep 2.5
    tmux kill-session -t "$SESSION"
) &
TYPIST_PID=$!

wait "$TYPIST_PID"
