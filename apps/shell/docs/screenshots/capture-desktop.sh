#!/usr/bin/env bash
# Regenerates the desktop-mode (ADR 0010) screenshots headlessly from the demo backend.
#   scripts/dev.sh apps/shell/docs/screenshots/capture-desktop.sh [path/to/remotewm-shell]
set -u
BIN="${1:-build/shell/bin/remotewm-shell}"
OUT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
shot() { local name=$1 script=$2; shift 2; "$BIN" --demo --mode desktop --screenshot "$OUT/$name.png" --after-ms 700 --script "$script" "$@" 2>&1 | grep -v '^{' | grep -vi 'locale\|UTF-8' ; }
FOCUS="dwin Kate activate; wait 150"
# One 1920x1080 display: windows of three hosts, the second client's focus border on the Mac's browser.
shot desktop-windows "$FOCUS" --size 1920x1080
shot desktop-alt-tab "$FOCUS; hold Alt+Tab; wait 200" --size 1920x1080
shot desktop-overview "$FOCUS; cmd desktop.overview; key Right; wait 200" --size 1920x1080
shot desktop-snap "dwin Firefox snap right; dwin Kate snap top-left; dwin forge: snap bottom-left; dwin Monitor minimise; dwin Dolphin minimise; dwin Kate activate; wait 400" --size 1920x1080
shot desktop-snap-preview "$FOCUS; press 1500 516; dragto 1300 400; dragto 600 300; dragto 3 300; wait 100" --size 1920x1080
shot desktop-window-menu "$FOCUS; cmd desktop.window.menu; key Down; key Down; wait 150" --size 1920x1080
shot desktop-launcher "$FOCUS; cmd desktop.launcher; wait 400" --size 1920x1080
shot desktop-maximised-scaled "dwin Kate activate; wait 200; dwin Kate othermax; wait 400" --size 1920x1080
shot desktop-resize "$FOCUS; dwin forge: activate; dwin forge: resize 900 520; wait 30" --size 1920x1080
shot desktop-second-desktop "key Meta+3; wait 300" --size 1920x1080
shot desktop-shared-typing "dwin Firefox activate; dwin Firefox otherfocus; text hello; wait 200" --size 1920x1080
# Two displays: one surface (and task bar) per display, a window across the boundary.
shot desktop-dual "$FOCUS; dwin Dolphin move 2700 640; dwin Monitor move 2300 760" --topology laptop-external
# Ultrawide: thirds.
shot desktop-ultrawide-thirds "dwin Kate snap third-left; dwin Firefox snap third-centre; dwin forge: snap third-right; dwin Kate activate; wait 400" --topology ultrawide-only
