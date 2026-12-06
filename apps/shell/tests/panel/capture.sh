#!/usr/bin/env bash
# Regenerates apps/shell/docs/screenshots/panel-*.png from the gallery (offscreen, software renderer, mock data).
#   scripts/dev.sh apps/shell/tests/panel/capture.sh [path/to/remotewm-panel-gallery [path/to/remotewm-shell]]
# With remotewm-shell given, panel-in-shell-demo.png shows the panel inside the real desktop surface (demo backend).
set -u
BIN="${1:-build/panel-standalone/bin/remotewm-panel-gallery}"
OUT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../docs/screenshots" && pwd)"
shot() { local name=$1 scene=$2; shift 2; "$BIN" --scene "$scene" --out "$OUT/panel-$name.png" "$@" 2>&1 | grep -vi 'locale\|UTF-8'; }
shot launcher launcher
shot launcher-host launcher-host
shot launcher-search launcher-search
shot launcher-context launcher-context
shot top top
shot taskbar bare --crop 0,-120,1920,120
shot taskbar-compact compact --crop 0,-120,1920,120
shot preview preview --crop 0,-300,1920,300
shot jumplist jumplist --crop 0,-460,960,460
shot pager-menu pager-menu --crop 0,-300,960,300
shot calendar calendar --crop 1280,-400,640,400
shot host host --crop 1280,-400,640,400
shot overflow overflow --crop 0,-460,960,460
shot high-contrast launcher-search --high-contrast
QT_SCALE_FACTOR=1.5 shot scale-150 launcher --size 1600x900
if [ -n "${2:-}" ]; then
  "$2" --demo --mode desktop --screenshot "$OUT/panel-in-shell-demo.png" --after-ms 1500 --size 1920x1080 \
    --script "cmd desktop.launcher; wait 600" 2>&1 | grep -v '^{' | grep -vi 'locale\|UTF-8'
fi
