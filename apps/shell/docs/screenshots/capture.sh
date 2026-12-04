#!/usr/bin/env bash
# Regenerates the reference screenshots headlessly (software scene graph, offscreen QPA).
#   scripts/dev.sh apps/shell/docs/screenshots/capture.sh [path/to/rws-shell]
set -u
BIN="${1:-build/shell/bin/rws-shell}"
OUT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
shot() { "$BIN" --demo --screenshot "$OUT/$1.png" --after-ms 700 --script "$2" 2>&1 | grep -v '^{' | grep -vi 'locale\|UTF-8' ; }
shot workspace ""
shot incident "leader; key Shift+3"
shot overview "leader; key Space"
shot palette "leader; key P; text prod"
shot leader-hud "leader; wait 600"
shot zone-editor "leader; key T"
shot shield "leader; key Backspace"
shot inspector "leader; key 2; leader; key E; key Down"
shot seamless "leader; key X; wait 3000"
shot add-endpoint "cmd view.addEndpoint.open"
shot workspaces "leader; key N"
shot clipboard-confirm "leader; key Shift+3; leader; key V"
shot maximised "leader; key 2; leader; key Return"
