#!/usr/bin/env bash
# A SECOND RWS client (rws-core + rws-shell) inside one Linux test VM (default: gnome), attached to the other VMs'
# endpoints and seamless agents through the host (QEMU user networking: guest 10.0.2.2 = host loopback, where the
# other VMs' ports are forwarded). ADR 0010 two-client scenario across desktop environments.
#
#   tests/vm/linux/client-in-vm.sh [VM] install     copy the built binaries, apt-install their runtime packages
#   tests/vm/linux/client-in-vm.sh [VM] up          start the in-VM core (own state), relays, endpoints + credentials
#   tests/vm/linux/client-in-vm.sh [VM] shell [args]   start rws-shell in the VM's graphical session (Wayland)
#   tests/vm/linux/client-in-vm.sh [VM] script 'STEPS'  feed shell script steps to the running in-VM shell
#   tests/vm/linux/client-in-vm.sh [VM] rws <args>  | status | down
#
# Passwords for the endpoints go from the host's secret files to `rws credential set --password-stdin` over SSH stdin.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
VM=gnome; case "${1:-}" in kde|gnome|xfce) VM=$1; shift ;; esac
LVM="$ROOT/scripts/linuxvm.sh"
BIN="${RWS_BIN:-/mnt/data/RemoteWM/build/linuxvm/bin}"
SECRETS="${LINUXVM_ROOT:-/mnt/data/RemoteWM/vm}/secrets"
CLIENT_NAME="${RWS_VM2_CLIENT_NAME:-desk-$VM}"
CLIENT_COLOR="${RWS_VM2_CLIENT_COLOR:-#e0a030}"
vm() { "$LVM" "$VM" ssh "$@"; }
# Environment of the in-VM client (its own runtime dir and state, the user's Wayland session).
ENV='export XDG_RUNTIME_DIR=/run/user/$(id -u) WAYLAND_DISPLAY=wayland-0 RWS_RUNTIME_DIR=/run/user/$(id -u)/rws-client2 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u)/bus; B=$HOME/rws/bin; mkdir -p $RWS_RUNTIME_DIR $HOME/rws/state; chmod 700 $RWS_RUNTIME_DIR;'

case "${1:-}" in
  install)
    vm 'mkdir -p ~/rws/bin' </dev/null
    for b in rws rws-core rws-shell rws-rdp-worker rws-vnc-worker; do
      "$LVM" "$VM" ssh "cat > ~/rws/bin/$b.new && chmod 755 ~/rws/bin/$b.new && mv -f ~/rws/bin/$b.new ~/rws/bin/$b" <"$BIN/$b"
    done
    # Runtime packages = what the host build links (same distro), plus the QML modules and the Wayland QPA plugin.
    pkgs="$(for b in rws rws-core rws-shell rws-rdp-worker rws-vnc-worker; do ldd "$BIN/$b" | awk '/=> \//{print $3}'; done \
            | sort -u | xargs -r dpkg -S 2>/dev/null | cut -d: -f1 | sort -u | tr '\n' ' ')"
    pkgs+=" qml6-module-qtquick qml6-module-qtquick-window qml6-module-qtqml-models qml6-module-qtqml-workerscript qt6-wayland socat"
    vm "sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -q $pkgs >/dev/null && echo 'runtime packages installed'" </dev/null
    vm 'for b in ~/rws/bin/*; do ldd $b | grep "not found" && echo "MISSING in $b"; done; true' </dev/null
    ;;
  up)
    vm "$ENV"' $B/rws status >/dev/null 2>&1 || { nohup $B/rws-core --data-dir $HOME/rws/state --vault-sealer insecure-dev-file >>$HOME/rws/core.log 2>&1 </dev/null & for i in $(seq 1 50); do $B/rws status >/dev/null 2>&1 && break; sleep 0.1; done; }
      $B/rws client set-name '"$CLIENT_NAME"' >/dev/null; $B/rws client set-color "'"$CLIENT_COLOR"'" >/dev/null
      # The core reaches seamless agents on loopback only: relay the host-forwarded agent ports of the other VMs.
      for p in 13452 13453 13454; do pgrep -f "TCP-LISTEN:$p," >/dev/null || (setsid nohup socat TCP-LISTEN:$p,bind=127.0.0.1,fork,reuseaddr TCP:10.0.2.2:$p >/dev/null 2>&1 </dev/null &); done
      add() { n=$1; shift; $B/rws endpoint show $n >/dev/null 2>&1 || $B/rws endpoint add --name $n --host 10.0.2.2 --os linux "$@"; }
      add xfce-vnc --protocol vnc --port 15994 --slot 1 --mode console-mirror --allow-unencrypted --clipboard both --trust-zone lab --color "#2284f2" --option seamless_agent=tcp:13454
      add kde-krfb --protocol vnc --port 15992 --slot 2 --mode console-mirror --allow-unencrypted --clipboard both --trust-zone lab --color "#3daee9" --option seamless_agent=tcp:13452
      add kde-krdp --protocol rdp --port 13392 --slot 3 --mode current-session-share --username rws --clipboard both --trust-zone lab --color "#1d99f3"' </dev/null
    vm "$ENV"' $B/rws credential set xfce-vnc --password-stdin' <"$SECRETS/xfce-vnc-password.txt"
    vm "$ENV"' $B/rws credential set kde-krfb --password-stdin' <"$SECRETS/kde-vnc-password.txt"
    vm "$ENV"' $B/rws credential set kde-krdp --password-stdin' <"$SECRETS/kde-rws-password.txt"
    vm "$ENV"' for e in xfce-vnc kde-krfb kde-krdp; do $B/rws endpoint connect $e >/dev/null 2>&1 || true; done; sleep 3; $B/rws endpoint list' </dev/null
    ;;
  shell) # runs rws-shell in the VM's session; script steps can be fed later through a FIFO (see "script")
    shift
    vm "$ENV"' pkill -f "[r]ws/bin/rws-shell" || true; rm -f $HOME/rws/shell.fifo; mkfifo $HOME/rws/shell.fifo
      (setsid sh -c "tail -f $HOME/rws/shell.fifo | QT_QPA_PLATFORM=wayland $B/rws-shell --script - '"$*"' >$HOME/rws/shell.log 2>&1" </dev/null >/dev/null 2>&1 &)
      sleep 4; pgrep -af "[r]ws/bin/rws-shell" | head -2' </dev/null
    ;;
  script) shift; printf '%s\n' "$*" | vm 'cat >> $HOME/rws/shell.fifo' ;;
  state) vm 'grep "^STATE" $HOME/rws/shell.log | tail -1' </dev/null ;;
  rws) shift; vm "$ENV"' $B/rws '"$*" </dev/null ;;
  status) vm "$ENV"' $B/rws status; $B/rws client show; $B/rws endpoint list' </dev/null ;;
  down) vm 'pkill -f "[r]ws/bin/rws-shell"; pkill -f "[r]ws/bin/rws-core"; true' </dev/null ;;
  *) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
