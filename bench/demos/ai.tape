# Phase 6, task 6.2 #3: AI-suggestion demo -- a real headless `agent
# --brain fake` proposes a typo fix, the human accepts with Ctrl-A, the
# text integrates as an ordinary CRDT edit. Run from the repo root:
# `vhs bench/demos/ai.tape` (see bench/demos/record_all.sh for the
# one-command way to regenerate all three demo GIFs). Requires a Release
# build already present at build/release and `tmux` on PATH -- see
# bench/demos/lib.sh.

Output "docs/demos/ai.gif"

Set Width 1000
Set Height 560
Set FontSize 14
Set Theme "Dracula"
Set Padding 10

Hide
Type "bash bench/demos/ai.sh > /tmp/crdt-edit-ai-demo.log 2>&1 & disown"
Enter
Sleep 1s
Type "clear && tmux attach -t crdt_demo_ai"
Enter
Sleep 500ms
Show

Sleep 7.5s
