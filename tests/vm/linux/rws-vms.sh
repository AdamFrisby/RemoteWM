#!/usr/bin/env bash
# An isolated rws-core + rws-shell on the HOST attached to the Linux test VMs (scripts/linuxvm.sh).
#   tests/vm/linux/rws-vms.sh up        start the core (own state + runtime dir), add the VM endpoints, connect
#   tests/vm/linux/rws-vms.sh shell [args...]       rws-shell attached to that core (e.g. --mode desktop)
#   tests/vm/linux/rws-vms.sh shot NAME 'SCRIPT' [args...]   offscreen shell screenshot -> $SHOTS/NAME.png
#   tests/vm/linux/rws-vms.sh rws <cli args...> | status | down
#
# State: /mnt/data/RemoteWM/vm/rws-host-client (data) and $XDG_RUNTIME_DIR/rws-linuxvm (sockets).
# Uses the UNPROTECTED dev vault sealer: test credentials only. Passwords go to the CLI on stdin from the
# secret files written by scripts/linuxvm.sh; nothing secret is printed or put on a command line.
set -euo pipefail
BIN="${RWS_BIN:-/mnt/data/RemoteWM/build/linuxvm/bin}"
VMROOT="${LINUXVM_ROOT:-/mnt/data/RemoteWM/vm}"
SECRETS="$VMROOT/secrets"
STATE="${RWS_VM_STATE:-$VMROOT/rws-host-client}"
SHOTS="${RWS_VM_SHOTS:-$VMROOT/shots}"
export RWS_RUNTIME_DIR="${RWS_RUNTIME_DIR:-${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/rws-linuxvm}"
CLIENT_NAME="${RWS_VM_CLIENT_NAME:-host-kde}"
CLIENT_COLOR="${RWS_VM_CLIENT_COLOR:-#4fb3ff}"
rws() { "$BIN/rws" "$@"; }

add() { # name proto port slot secretfile [extra endpoint-add flags...]
  local name=$1 proto=$2 port=$3 slot=$4 pwf=$5; shift 5
  if ! rws endpoint show "$name" >/dev/null 2>&1; then
    rws endpoint add --name "$name" --protocol "$proto" --host 127.0.0.1 --port "$port" --slot "$slot" --os linux "$@"
    rws credential set "$name" --password-stdin <"$pwf"
  fi
}

case "${1:-}" in
  up)
    mkdir -p "$STATE/data" "$RWS_RUNTIME_DIR" "$SHOTS"; chmod 700 "$RWS_RUNTIME_DIR"
    if ! rws status >/dev/null 2>&1; then
      nohup "$BIN/rws-core" --data-dir "$STATE/data" --vault-sealer insecure-dev-file >>"$STATE/core.log" 2>&1 &
      for _ in $(seq 1 50); do rws status >/dev/null 2>&1 && break; sleep 0.1; done
    fi
    rws client set-name "$CLIENT_NAME" >/dev/null; rws client set-color "$CLIENT_COLOR" >/dev/null
    # KDE Plasma (Wayland): KRdp shares the logged-in session; agent on XWayland apps only.
    add kde-krdp   rdp 13392 1 "$SECRETS/kde-rws-password.txt"   --mode current-session-share --username rws \
        --clipboard both --trust-zone lab --color '#1d99f3'
    # KDE Plasma: Krfb (Plasma desktop sharing, VNC via the ScreenCast/RemoteDesktop portal) + agent on XWayland.
    add kde-krfb   vnc 15992 6 "$SECRETS/kde-vnc-password.txt"   --mode console-mirror --allow-unencrypted \
        --clipboard both --trust-zone lab --color '#3daee9' --option seamless_agent=tcp:13452
    # GNOME (Wayland): gnome-remote-desktop desktop sharing of the logged-in session.
    add gnome-grd  rdp 13393 2 "$SECRETS/gnome-rws-password.txt" --mode current-session-share --username rws \
        --clipboard both --trust-zone lab --color '#e95420' --option seamless_agent=tcp:13453
    # GNOME remote login (system gnome-remote-desktop -> GDM headless login session); guest 3390.
    add gnome-login rdp 13395 5 "$SECRETS/gnome-rws-password.txt" --mode session --username rws \
        --clipboard both --trust-zone lab --color '#77216f'
    # XFCE (X11): x11vnc on the console display + the seamless agent; xrdp gives a separate session.
    add xfce-vnc   vnc 15994 3 "$SECRETS/xfce-vnc-password.txt"  --mode console-mirror --allow-unencrypted \
        --clipboard both --trust-zone lab --color '#2284f2' --option seamless_agent=tcp:13454
    add xfce-xrdp  rdp 13394 4 "$SECRETS/xfce-rws-password.txt"  --mode session --username rws \
        --clipboard both --trust-zone lab --color '#7a3e9d'
    for e in kde-krdp kde-krfb gnome-grd gnome-login xfce-vnc xfce-xrdp; do rws endpoint connect "$e" >/dev/null 2>&1 || true; done
    sleep 3; rws endpoint list
    ;;
  shell) exec "$BIN/rws-shell" "${@:2}" ;;
  shot) # NAME SCRIPT [extra shell args]
    name=$2; script=$3; shift 3
    QT_QPA_PLATFORM=offscreen "$BIN/rws-shell" --size 1920x1080 --screenshot "$SHOTS/$name.png" --after-ms 1500 \
      --script "$script" "$@" 2>&1 | grep "^STATE" | cut -c1-"${RWS_VM_STATE_CHARS:-600}" || true
    echo "$SHOTS/$name.png" ;;
  rws) rws "${@:2}" ;;
  status) rws status; rws client show; rws endpoint list ;;
  down) pkill -u "$(id -u)" -f "$BIN/rws-core --data-dir $STATE/data" || true ;;
  *) sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
