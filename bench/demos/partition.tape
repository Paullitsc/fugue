# Phase 6, task 6.2 #2: partition demo -- disconnect, both sides edit
# offline, reconnect, converge. Run from the repo root:
# `vhs bench/demos/partition.tape` (see bench/demos/record_all.sh for the
# one-command way to regenerate all three demo GIFs). Requires a Release
# build already present at build/release and `tmux` on PATH -- see
# bench/demos/lib.sh.

Output "docs/demos/partition.gif"

Set Width 1200
Set Height 640
Set FontSize 13
Set Theme "Dracula"
Set Padding 10

Hide
Type "bash bench/demos/partition.sh > /tmp/crdt-edit-partition-demo.log 2>&1 & disown"
Enter
Sleep 1s
Type "clear && tmux attach -t crdt_demo_partition"
Enter
Sleep 500ms
Show

Sleep 11.5s
