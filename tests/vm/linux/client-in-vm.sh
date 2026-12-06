#!/usr/bin/env bash
# A SECOND RemoteWM client (remotewm-core + remotewm-shell) inside one Linux test VM (default: gnome), attached to the other VMs'
# endpoints and seamless agents through the host (QEMU user networking: guest 10.0.2.2 = host loopback, where the
# other VMs' ports are forwarded). ADR 0010 two-client scenario across desktop environments.
#
#   tests/vm/linux/client-in-vm.sh [VM] install     copy the built binaries, apt-install their runtime packages
#   tests/vm/linux/client-in-vm.sh [VM] up          start the in-VM core (own state), relays, endpoints + credentials
#   tests/vm/linux/client-in-vm.sh [VM] shell [args]   start remotewm-shell in the VM's graphical session (Wayland)
#   tests/vm/linux/client-in-vm.sh [VM] script 'STEPS'  feed shell script steps to the running in-VM shell
#   tests/vm/linux/client-in-vm.sh [VM] remotewm <args>  | status | down
#
# Passwords for the endpoints go from the host's secret files to `remotewm credential set --password-stdin` over SSH stdin.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
VM=gnome; case "${1:-}" in kde|gnome|xfce) VM=$1; shift ;; esac
LVM="$ROOT/scripts/linuxvm.sh"
BIN="${REMOTEWM_BIN:-/mnt/data/RemoteWM/build/linuxvm/bin}"
SECRETS="${LINUXVM_ROOT:-/mnt/data/RemoteWM/vm}/secrets"
CLIENT_NAME="${REMOTEWM_VM2_CLIENT_NAME:-desk-$VM}"
CLIENT_COLOR="${REMOTEWM_VM2_CLIENT_COLOR:-#e0a030}"
vm() { "$LVM" "$VM" ssh "$@"; }
# Environment of the in-VM client (its own runtime dir and state, the user's Wayland session).
ENV='export XDG_RUNTIME_DIR=/run/user/$(id -u) WAYLAND_DISPLAY=wayland-0 REMOTEWM_RUNTIME_DIR=/run/user/$(id -u)/remotewm-client2 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u)/bus; B=$HOME/remotewm/bin; mkdir -p $REMOTEWM_RUNTIME_DIR $HOME/remotewm/state; chmod 700 $REMOTEWM_RUNTIME_DIR;'

case "${1:-}" in
  install)
    # Before the RemoteWM rename this client lived in ~/rws (rws-* binaries, state in ~/rws/state): move it once.
    vm '[ -d ~/rws ] && [ ! -e ~/remotewm ] && { pkill -f "[r]ws/bin/rws-" || true; mv ~/rws ~/remotewm && rm -f ~/remotewm/bin/rws*; }; mkdir -p ~/remotewm/bin' </dev/null
    for b in remotewm remotewm-core remotewm-shell remotewm-rdp-worker remotewm-vnc-worker; do
      "$LVM" "$VM" ssh "cat > ~/remotewm/bin/$b.new && chmod 755 ~/remotewm/bin/$b.new && mv -f ~/remotewm/bin/$b.new ~/remotewm/bin/$b" <"$BIN/$b"
    done
    # Runtime packages = what the host build links (same distro), plus the QML modules and the Wayland QPA plugin.
    pkgs="$(for b in remotewm remotewm-core remotewm-shell remotewm-rdp-worker remotewm-vnc-worker; do ldd "$BIN/$b" | awk '/=> \//{print $3}'; done \
            | sort -u | xargs -r dpkg -S 2>/dev/null | cut -d: -f1 | sort -u | tr '\n' ' ')"
    pkgs+=" qml6-module-qtquick qml6-module-qtquick-window qml6-module-qtqml-models qml6-module-qtqml-workerscript qt6-wayland socat"
    vm "sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -q $pkgs >/dev/null && echo 'runtime packages installed'" </dev/null
    vm 'for b in ~/remotewm/bin/*; do ldd $b | grep "not found" && echo "MISSING in $b"; done; true' </dev/null
    ;;
  up)
    vm "$ENV"' $B/remotewm status >/dev/null 2>&1 || { nohup $B/remotewm-core --data-dir $HOME/remotewm/state --vault-sealer insecure-dev-file >>$HOME/remotewm/core.log 2>&1 </dev/null & for i in $(seq 1 50); do $B/remotewm status >/dev/null 2>&1 && break; sleep 0.1; done; }
      $B/remotewm client set-name '"$CLIENT_NAME"' >/dev/null; $B/remotewm client set-color "'"$CLIENT_COLOR"'" >/dev/null
      # The core reaches seamless agents on loopback only: relay the host-forwarded agent ports of the other VMs.
      for p in 13452 13453 13454; do pgrep -f "TCP-LISTEN:$p," >/dev/null || (setsid nohup socat TCP-LISTEN:$p,bind=127.0.0.1,fork,reuseaddr TCP:10.0.2.2:$p >/dev/null 2>&1 </dev/null &); done
      add() { n=$1; shift; $B/remotewm endpoint show $n >/dev/null 2>&1 || $B/remotewm endpoint add --name $n --host 10.0.2.2 --os linux "$@"; }
      add xfce-vnc --protocol vnc --port 15994 --slot 1 --mode console-mirror --allow-unencrypted --clipboard both --trust-zone lab --color "#2284f2" --option seamless_agent=tcp:13454
      add kde-krfb --protocol vnc --port 15992 --slot 2 --mode console-mirror --allow-unencrypted --clipboard both --trust-zone lab --color "#3daee9" --option seamless_agent=tcp:13452
      add kde-krdp --protocol rdp --port 13392 --slot 3 --mode current-session-share --username rws --clipboard both --trust-zone lab --color "#1d99f3"' </dev/null
    vm "$ENV"' $B/remotewm credential set xfce-vnc --password-stdin' <"$SECRETS/xfce-vnc-password.txt"
    vm "$ENV"' $B/remotewm credential set kde-krfb --password-stdin' <"$SECRETS/kde-vnc-password.txt"
    vm "$ENV"' $B/remotewm credential set kde-krdp --password-stdin' <"$SECRETS/kde-rws-password.txt"
    vm "$ENV"' for e in xfce-vnc kde-krfb kde-krdp; do $B/remotewm endpoint connect $e >/dev/null 2>&1 || true; done; sleep 3; $B/remotewm endpoint list' </dev/null
    ;;
  shell) # runs remotewm-shell in the VM's session; script steps can be fed later through a FIFO (see "script")
    shift
    vm "$ENV"' pkill -f "[r]emotewm/bin/remotewm-shell" || true; rm -f $HOME/remotewm/shell.fifo; mkfifo $HOME/remotewm/shell.fifo
      (setsid sh -c "tail -f $HOME/remotewm/shell.fifo | QT_QPA_PLATFORM=wayland $B/remotewm-shell --script - '"$*"' >$HOME/remotewm/shell.log 2>&1" </dev/null >/dev/null 2>&1 &)
      sleep 4; pgrep -af "[r]emotewm/bin/remotewm-shell" | head -2' </dev/null
    ;;
  script) shift; printf '%s\n' "$*" | vm 'cat >> $HOME/remotewm/shell.fifo' ;;
  state) vm 'grep "^STATE" $HOME/remotewm/shell.log | tail -1' </dev/null ;;
  remotewm) shift; vm "$ENV"' $B/remotewm '"$*" </dev/null ;;
  status) vm "$ENV"' $B/remotewm status; $B/remotewm client show; $B/remotewm endpoint list' </dev/null ;;
  down) vm 'pkill -f "[r]emotewm/bin/remotewm-shell"; pkill -f "[r]emotewm/bin/remotewm-core"; true' </dev/null ;;
  *) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
