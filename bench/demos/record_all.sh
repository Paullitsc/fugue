#!/usr/bin/env bash
# Regenerates all three Phase 6 demo GIFs (docs/demos/{hero,partition,ai}.gif)
# from their committed vhs tapes. Each tape drives the matching *.sh
# scenario against REAL relay_server_main/editor/agent binaries over real
# 127.0.0.1 sockets -- see bench/demos/lib.sh's file header.
#
# Requires:
#   - a Release build already present at build/release
#       (cmake --preset release && cmake --build --preset release)
#   - vhs (https://github.com/charmbracelet/vhs, `brew install vhs`) and its
#     own deps (ttyd, ffmpeg) on PATH
#   - tmux on PATH
#   - vhs needs to talk to a local Chrome/Chromium instance over localhost
#     (its screenshot mechanism); if that connection is blocked by your
#     environment's sandboxing, run this script with sandboxing disabled.
#
# Usage: bash bench/demos/record_all.sh

set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."

if [[ ! -x build/release/editor/editor ]]; then
    echo "record_all: no Release build at build/release -- build it first:" >&2
    echo "  cmake --preset release && cmake --build --preset release" >&2
    exit 1
fi

mkdir -p docs/demos

for demo in hero partition ai; do
    echo "=== recording $demo ==="
    # Best-effort cleanup before each recording: an interrupted prior run's
    # tmux session/relay could otherwise interfere (see lib.sh's kill_port
    # for why this matters -- a leftover relay_server_main silently
    # absorbing a "fresh" run's connections was a real, confusing failure
    # mode during development).
    tmux kill-session -t "crdt_demo_$demo" >/dev/null 2>&1 || true
    vhs "bench/demos/$demo.tape"
done

echo "=== done: docs/demos/{hero,partition,ai}.gif ==="
ls -la docs/demos/*.gif
