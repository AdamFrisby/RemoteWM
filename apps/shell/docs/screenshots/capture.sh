#!/usr/bin/env bash
# Regenerates the reference screenshots headlessly (software scene graph, offscreen QPA) from the demo backend.
# The core-*.png screenshots (real remotewm-core, real endpoints) come from capture-core.sh.
#   scripts/dev.sh apps/shell/docs/screenshots/capture.sh [path/to/remotewm-shell]
set -u
BIN="${1:-build/shell/bin/remotewm-shell}"
OUT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
shot() { local name=$1 script=$2; shift 2; "$BIN" --demo --mode tiles --screenshot "$OUT/$name.png" --after-ms 700 --script "$script" "$@" 2>&1 | grep -v '^{' | grep -vi 'locale\|UTF-8' ; }
# Single 2560x1080 display (default headless display).
shot workspace ""
shot incident "leader; key Shift+3"
shot overview "leader; key Space"
shot palette "leader; key P; text prod"
shot special-keys "leader; key 2; leader; key S"
shot leader-hud "leader; wait 600"
shot zone-editor "leader; key T"
shot zone-editor-custom "leader; key T; key 4; key Tab; key S; key L; key L"
shot shield "leader; key Backspace"
shot inspector "leader; key 2; leader; key E"
shot inspector-desktops "leader; key 2; leader; key E; key Tab; key Down"
shot inspector-publish "leader; key 2; leader; key E; key Tab; key Down; key G; key Tab; key Left"
shot inspector-publish-confirm "leader; key 2; leader; key E; key Tab; key G; key Return"
shot enrol-companion "leader; key 2; leader; key E; key C"
shot seamless "leader; key X; wait 3000"
shot add-endpoint "cmd endpoint.add"
shot workspaces "leader; key N"
shot clipboard-confirm "leader; key Shift+3; leader; key V"
shot maximised "leader; key 2; leader; key Return"
shot pip "leader; key 2; leader; key Return; leader; key I"
shot high-contrast "leader; key 2" --high-contrast --reduced-motion --text-scale 1.2
# Display topologies (one shell window per display, composed at their positions).
shot topology-ultrawide-66-34 "" --topology ultrawide-only
shot topology-ultrawide-thirds "leader; key Shift+2" --topology ultrawide-only
shot topology-dual-4k "" --topology dual-4k
shot topology-desk-3-displays "" --topology ultrawide-portraits
shot topology-laptop-after-undock "topology laptop; wait 900" --topology ultrawide-portraits --debounce-ms 300
