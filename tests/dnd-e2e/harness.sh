#!/usr/bin/env bash
# End-to-end rig for file drag and drop (ADR 0012 phase 2): a real rws-core + rws-shell (Desktop mode) on a private
# Xvfb display inside the rws-dev image (host network: the endpoints and VMs are on 127.0.0.1), a local Qt drag
# source (rws-dnd-source) and drop target (rws-dnd-target), xdotool for real XDND drags, ImageMagick for whole-screen
# screenshots (the drag icon and the cursor badge included).
#   tests/dnd-e2e/harness.sh up | down | sh <cmd...> | rws <args...> | step "<shell script step>" | shot <name> | xdo <args...>
# State: $DND (default /mnt/data/RemoteWM/dnd): state/ (core data, cache, runtime), shots/, logs/.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
B="${RWS_DND_BUILD:-/mnt/data/RemoteWM/build/dnd-int}"
DND="${DND:-/mnt/data/RemoteWM/dnd}"
NAME="${RWS_DND_CONTAINER:-rws-dnd-e2e}"
DISP="${RWS_DND_DISPLAY:-:71}"
ENVV=(-e DISPLAY="$DISP" -e RWS_RUNTIME_DIR="$DND/state/run" -e XDG_CACHE_HOME="$DND/state/cache" -e HOME="$DND/state/home"
      -e QT_QPA_PLATFORM=xcb -e LANG=C.UTF-8)
run_in() { docker exec "${ENVV[@]}" "$NAME" "$@"; }
case "${1:-}" in
  up)
    mkdir -p "$DND"/{state/run,state/cache,state/home,state/core,shots,logs,files}
    chmod 700 "$DND/state/run"
    docker rm -f "$NAME" >/dev/null 2>&1 || true
    docker run -d --name "$NAME" --network host -u "$(id -u):$(id -g)" \
      -v "$ROOT:$ROOT" -v /mnt/data/RemoteWM:/mnt/data/RemoteWM -w "$ROOT" --shm-size 1g \
      rws-dev sleep infinity >/dev/null
    run_in bash -c "Xvfb $DISP -screen 0 1920x1080x24 -nolisten tcp > $DND/logs/xvfb.log 2>&1 &"
    sleep 1.5
    run_in bash -c "openbox > $DND/logs/openbox.log 2>&1 &"
    run_in bash -c "xsetroot -solid '#2b2f36' || true"
    run_in bash -c "$B/bin/rws-core --data-dir $DND/state/core --vault-sealer=insecure-dev-file > $DND/logs/core.log 2>&1 &"
    for _ in $(seq 1 50); do [ -S "$DND/state/run/core.sock" ] && break; sleep 0.2; done
    echo "core up: $DND/state/run/core.sock"
    ;;
  shell)  # start rws-shell in Desktop mode reading script steps from a FIFO
    shift
    run_in bash -c "rm -f $DND/state/run/shell.fifo; mkfifo $DND/state/run/shell.fifo; (sleep infinity > $DND/state/run/shell.fifo &) ;
                $B/bin/rws-shell --mode desktop --size 1920x1080 --fullscreen --no-inhibit-shortcuts --script - $* < $DND/state/run/shell.fifo > $DND/logs/shell.log 2>&1 &"
    sleep 3; echo "shell up"
    ;;
  step) shift; run_in bash -c "printf '%s\n' \"\$1\" > $DND/state/run/shell.fifo" _ "$*" ;;
  shot) shift; run_in import -window root -display "$DISP" "$DND/shots/$1.png"; echo "$DND/shots/$1.png" ;;
  xdo) shift; run_in xdotool "$@" ;;
  rws) shift; run_in "$B/bin/rws" "$@" ;;
  sh) shift; run_in bash -c "$*" ;;
  down) docker rm -f "$NAME" >/dev/null 2>&1 || true ;;
  *) sed -n 2,8p "$0"; exit 2 ;;
esac
