#!/usr/bin/env bash
# An isolated remotewm-core + remotewm-shell on the HOST attached to the Windows test VM's remotewm-host (ADR 0011 tier 1), without
# an RDP session: the endpoint is reached only through the companion's seamless tunnel (127.0.0.1:13443).
#   scripts/winhost-client.sh up            start the core (own state + runtime dir), enrol it with remotewm-host (a fresh
#                                           one-time code from `remotewm-host.exe --enrol` run as the console user), add the
#                                           endpoint "win11" (RDP profile kept for an explicit desktop=true) and connect
#   scripts/winhost-client.sh shell [args]  remotewm-shell --mode desktop attached to that core
#   scripts/winhost-client.sh shot NAME 'SCRIPT' [args]   offscreen shell screenshot -> $SHOTS/NAME.png
#   scripts/winhost-client.sh remotewm <cli args...> | down
# Several clients: REMOTEWM_WH_CLIENT=a|b|... (state, runtime dir, client name and colour differ).
# State: /mnt/data/RemoteWM/fixes/winclient-<client>. Uses the UNPROTECTED dev vault sealer (no secrets are stored:
# the endpoint has no credential). The enrolment code goes from remotewm-host to `remotewm companion enrol` through a 0600 file
# and stdin, never a command line, and the file is removed at once.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="${REMOTEWM_BIN:-/mnt/data/RemoteWM/build/fixes/bin}"
CLIENT="${REMOTEWM_WH_CLIENT:-a}"
BASE="${REMOTEWM_WH_BASE:-/mnt/data/RemoteWM/fixes}"
STATE="$BASE/winclient-$CLIENT"
SHOTS="${REMOTEWM_WH_SHOTS:-$BASE/shots}"
HOST_USER="${REMOTEWM_WH_USER:-rwshost}"
COMPANION="${REMOTEWM_WH_COMPANION:-127.0.0.1:13443}"
export REMOTEWM_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/remotewm-wh-$CLIENT"
case "$CLIENT" in a) NAME=laptop; COLOR='#4fb3ff' ;; b) NAME=desk; COLOR='#e69f00' ;; *) NAME="client-$CLIENT"; COLOR='#009e73' ;; esac
remotewm() { "$BIN/remotewm" "$@"; }

case "${1:-}" in
  up)
    mkdir -p "$STATE/data" "$REMOTEWM_RUNTIME_DIR" "$SHOTS"; chmod 700 "$REMOTEWM_RUNTIME_DIR" "$STATE"
    if ! remotewm status >/dev/null 2>&1; then
      nohup "$BIN/remotewm-core" --data-dir "$STATE/data" --vault-sealer insecure-dev-file >>"$STATE/core.log" 2>&1 &
      for _ in $(seq 1 50); do remotewm status >/dev/null 2>&1 && break; sleep 0.1; done
    fi
    remotewm client set-name "$NAME" >/dev/null; remotewm client set-color "$COLOR" >/dev/null
    if ! remotewm companion list 2>/dev/null | grep -q win11; then
      code="$STATE/enrol.txt"; (umask 077; "$ROOT/scripts/winhost.sh" as "$HOST_USER" --enrol --scopes health,seamless >"$code" 2>&1)
      sed -n -E 's/.*valid [0-9]+ s\): ([0-9a-f-]+).*/\1/p' "$code" | remotewm companion enrol "$COMPANION" --code-stdin --name win11 \
        --scopes health,seamless || { rm -f "$code"; exit 1; }
      rm -f "$code"
    fi
    if ! remotewm endpoint show win11 >/dev/null 2>&1; then
      remotewm endpoint add --name win11 --protocol rdp --host 127.0.0.1 --port 13391 --slot 1 --os windows \
        --username "$HOST_USER" --color '#0078d4' --companion win11
    fi
    remotewm endpoint connect win11 >/dev/null; sleep 3; remotewm endpoint show win11 | sed -n '1,20p'
    ;;
  shell) exec "$BIN/remotewm-shell" --mode desktop "${@:2}" ;;
  shot) # NAME SCRIPT [extra shell args]
    name=$2; script=$3; shift 3
    QT_QPA_PLATFORM=offscreen "$BIN/remotewm-shell" --mode desktop --size 1920x1080 --screenshot "$SHOTS/$name.png" \
      --after-ms "${REMOTEWM_WH_AFTER_MS:-1500}" --script "$script" "$@" 2>&1 | grep "^STATE" | cut -c1-"${REMOTEWM_WH_STATE_CHARS:-600}" || true
    echo "$SHOTS/$name.png" ;;
  remotewm) remotewm "${@:2}" ;;
  down) pkill -u "$(id -u)" -f "$BIN/remotewm-core --data-dir $STATE/data" || true ;;
  *) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
