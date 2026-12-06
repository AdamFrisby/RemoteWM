#!/usr/bin/env bash
# End-to-end rig for file drag and drop (ADR 0012 phase 2): a real remotewm-core + remotewm-shell (Desktop mode) on a private
# Xvfb display inside the remotewm-dev image (host network: the endpoints and VMs are on 127.0.0.1), a local Qt drag
# source (remotewm-dnd-source) and drop target (remotewm-dnd-target), xdotool for real XDND drags, ImageMagick for whole-screen
# screenshots (the drag icon and the cursor badge included).
#   tests/dnd-e2e/harness.sh up | down | sh <cmd...> | remotewm <args...> | step "<shell script step>" | shot <name> | xdo <args...>
# State: $DND (default /mnt/data/RemoteWM/dnd): state/ (core data, cache, runtime), shots/, logs/.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
B="${REMOTEWM_DND_BUILD:-/mnt/data/RemoteWM/build/dnd-int}"
DND="${DND:-/mnt/data/RemoteWM/dnd}"
NAME="${REMOTEWM_DND_CONTAINER:-remotewm-dnd-e2e}"
DISP="${REMOTEWM_DND_DISPLAY:-:71}"
ENVV=(-e DISPLAY="$DISP" -e REMOTEWM_RUNTIME_DIR="$DND/state/run" -e XDG_CACHE_HOME="$DND/state/cache" -e HOME="$DND/state/home"
      -e QT_QPA_PLATFORM=xcb -e LANG=C.UTF-8)
run_in() { docker exec "${ENVV[@]}" "$NAME" "$@"; }
case "${1:-}" in
  up)
    mkdir -p "$DND"/{state/run,state/cache,state/home,state/core,shots,logs,files}
    chmod 700 "$DND/state/run"
    docker rm -f "$NAME" >/dev/null 2>&1 || true
    docker run -d --name "$NAME" --network host -u "$(id -u):$(id -g)" \
      -v "$ROOT:$ROOT" -v /mnt/data/RemoteWM:/mnt/data/RemoteWM -w "$ROOT" --shm-size 1g \
      remotewm-dev sleep infinity >/dev/null
    run_in bash -c "Xvfb $DISP -screen 0 1920x1080x24 -nolisten tcp > $DND/logs/xvfb.log 2>&1 &"
    sleep 1.5
    # Local helper windows (remotewm-dnd-*) stay above the shell; the shell is undecorated at 0,0.
    cat > "$DND/state/openbox-rc.xml" <<'XML'
<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <focus><focusNew>yes</focusNew><followMouse>no</followMouse></focus>
  <applications>
    <application class="remotewm-shell"><decor>no</decor><position force="yes"><x>0</x><y>0</y></position></application>
    <application class="*remotewm-dnd*"><layer>above</layer></application>
  </applications>
</openbox_config>
XML
    run_in bash -c "openbox --config-file $DND/state/openbox-rc.xml > $DND/logs/openbox.log 2>&1 &"
    run_in bash -c "xsetroot -solid '#2b2f36' || true"
    run_in bash -c "$B/bin/remotewm-core --data-dir $DND/state/core --vault-sealer=insecure-dev-file > $DND/logs/core.log 2>&1 &"
    for _ in $(seq 1 50); do [ -S "$DND/state/run/core.sock" ] && break; sleep 0.2; done
    echo "core up: $DND/state/run/core.sock"
    ;;
  shell)  # start remotewm-shell in Desktop mode reading script steps from a FIFO
    shift
    run_in bash -c "rm -f $DND/state/run/shell.fifo; mkfifo $DND/state/run/shell.fifo; (sleep infinity > $DND/state/run/shell.fifo &) ;
                $B/bin/remotewm-shell --mode desktop --size 1920x1080 --no-inhibit-shortcuts --script - $* < $DND/state/run/shell.fifo > $DND/logs/shell.log 2>&1 &"
    sleep 3; echo "shell up"
    ;;
  step) shift; run_in bash -c "printf '%s\n' \"\$1\" > $DND/state/run/shell.fifo" _ "$*" ;;
  shot) shift; run_in import -window root -display "$DISP" "$DND/shots/$1.png"; echo "$DND/shots/$1.png" ;;
  xdo) shift; run_in xdotool "$@" ;;
  remotewm) shift; run_in "$B/bin/remotewm" "$@" ;;
  sh) shift; run_in bash -c "$*" ;;
  down) docker rm -f "$NAME" >/dev/null 2>&1 || true ;;
  *) sed -n 2,8p "$0"; exit 2 ;;
esac
