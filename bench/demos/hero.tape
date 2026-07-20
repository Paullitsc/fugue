# Phase 6, task 6.2 #1: hero demo -- two real `editor` clients live-typing
# side by side, connected through a real `relay_server_main`. Run from the
# repo root: `vhs bench/demos/hero.tape` (see bench/demos/record_all.sh for
# the one-command way to regenerate all three demo GIFs). Requires a Release
# build already present at build/release (bench/demos/lib.sh checks and
# fails loudly if it's missing) and `tmux` on PATH.
#
# The actual scenario (relay + 2 editors + interleaved typing + teardown) is
# bench/demos/hero.sh, run detached here and then attached to via a real
# tmux client so the recording shows exactly what a human watching over
# `tmux attach` would see -- no separate "demo renderer," the same tmux
# session a person could inspect live.

Output "docs/demos/hero.gif"

Set Width 1200
Set Height 640
Set FontSize 13
Set Theme "Dracula"
Set Padding 10

Hide
Type "bash bench/demos/hero.sh > /tmp/crdt-edit-hero-demo.log 2>&1 & disown"
Enter
Sleep 1s
Type "clear && tmux attach -t crdt_demo_hero"
Enter
Sleep 500ms
Show

Sleep 10.5s
