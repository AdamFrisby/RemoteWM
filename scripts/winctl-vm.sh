#!/usr/bin/env bash
# The Windows controller (ADR 0016) in a throwaway clone of the Windows 11 test VM's "clean" snapshot
# (docs/testing/windows-controller.md). The main VM and its console user are never touched.
#
#   scripts/winctl-vm.sh up              clone "clean" -> $WCTL_DIR, start it, auto-logon rwsuser
#   scripts/winctl-vm.sh install         copy $REMOTEWM_WIN_BUILD/dist/remotewm-setup.exe in and install it as rwsuser
#   scripts/winctl-vm.sh run NAME        run the cmd.exe lines on stdin in rwsuser's desktop session, print their output
#                                        (SECRET_FILE=<host file>: copied in as %SECRET% for `... --password-stdin < %SECRET%`,
#                                        deleted afterwards; never on a command line)
#   scripts/winctl-vm.sh shell [ARGS]    (re)start remotewm-shell (default --mode tiles) in rwsuser's session
#   scripts/winctl-vm.sh shot NAME       console screenshot -> /mnt/data/RemoteWM/shots/wctl-NAME.png
#   scripts/winctl-vm.sh qmp CMD...      tests/vm/linux/qmp.py against the clone (real keyboard / tablet input; 1280x800)
#   scripts/winctl-vm.sh ssh CMD         PowerShell as rwsadmin
#   scripts/winctl-vm.sh down            stop the clone and delete it
#
# Ports: SSH 12296, RDP 13496, console VNC 5969 (override WCTL_SSH_PORT / WCTL_RDP_PORT / WCTL_VNC_DISPLAY). One clone at
# a time. The Linux VMs are reached from the guest at 10.0.2.2 on their host-side ports (docs/testing/linux-vms.md).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
V=/mnt/data/RemoteWM/vm
C="${WCTL_DIR:-/mnt/data/RemoteWM/vm-wctl}"
T="${WCTL_TPM_HOME:-$HOME/.local/state/rws-winvm-wctl}"
BUILD="${REMOTEWM_WIN_BUILD:-/mnt/data/RemoteWM/build/win}"
SSH_PORT="${WCTL_SSH_PORT:-12296}"
export WINVM_DIR="$C" WINVM_TPM_HOME="$T" WINVM_RDP_PORT="${WCTL_RDP_PORT:-13496}" WINVM_SSH_PORT="$SSH_PORT" \
       WINVM_EXTRA_FWDS= WINVM_EXTRA_UDP_FWDS= WINVM_VNC_DISPLAY="${WCTL_VNC_DISPLAY:-69}" WINVM_MEM=6G WINVM_CPUS=4
export REMOTEWM_WINVM_SSH_PORT="$SSH_PORT" REMOTEWM_WINVM_SSH_KEY="$C/secrets/rwsadmin_ed25519"
SSHO=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -i "$C/secrets/rwsadmin_ed25519")
TMP="$(mktemp -d "${TMPDIR:-/tmp}/wctl.XXXXXX")"; trap 'rm -rf "$TMP"' EXIT

vmssh() { "$ROOT/scripts/winvm.sh" ssh "$*"; }
put() { scp -P "$SSH_PORT" "${SSHO[@]}" "$1" "rwsadmin@127.0.0.1:$2" >/dev/null; }
as_user() {  # as_user EXE ARGS: start EXE in rwsuser's interactive session (scheduled task), do not wait
  REMOTEWM_AS_EXE="$1" "$ROOT/scripts/winhost.sh" as rwsuser "${*:2}" >/dev/null
}

run() {
  local name="$1"
  { echo '@echo off'; echo 'set SECRET=C:\Users\rwsuser\AppData\Local\Temp\wctl-secret.txt'
    echo 'set R=%LOCALAPPDATA%\Programs\RemoteWM'; echo '('; cat
    echo ") > C:\\Users\\Public\\wctl\\$name.log 2>&1"; echo "echo done > C:\\Users\\Public\\wctl\\$name.done"
  } | sed 's/$/\r/' > "$TMP/$name.cmd"
  vmssh "New-Item -ItemType Directory -Force C:\\Users\\Public\\wctl | Out-Null; Remove-Item -Force C:\\Users\\Public\\wctl\\$name.done,C:\\Users\\Public\\wctl\\$name.log -ErrorAction SilentlyContinue; exit 0" >/dev/null
  put "$TMP/$name.cmd" "C:/Users/Public/wctl/$name.cmd"
  [ -n "${SECRET_FILE:-}" ] && put "$SECRET_FILE" "C:/Users/rwsuser/AppData/Local/Temp/wctl-secret.txt"
  as_user cmd.exe "/c C:\\Users\\Public\\wctl\\$name.cmd"
  for _ in $(seq 1 90); do
    vmssh "Test-Path C:\\Users\\Public\\wctl\\$name.done" 2>/dev/null | grep -q True && break; sleep 2
  done
  vmssh "Remove-Item -Force C:\\Users\\rwsuser\\AppData\\Local\\Temp\\wctl-secret.txt -ErrorAction SilentlyContinue; Get-Content C:\\Users\\Public\\wctl\\$name.log"
}

cmd="${1:-}"; shift || true
case "$cmd" in
  up)
    [ -f "$C/win11.qcow2" ] || {
      mkdir -p "$C/secrets" "$T" && chmod 700 "$C/secrets" "$T"
      cp -p "$V"/secrets/rwsadmin.password "$V"/secrets/rwsuser.password "$V"/secrets/rwsadmin_ed25519* "$C/secrets/"
      cp -a "$V/snapshots/clean/tpm" "$T/tpm" && cp "$V/snapshots/clean/OVMF_VARS.fd" "$C/" && touch "$C/installed"
      qemu-img convert -U -O qcow2 -l snapshot.name=clean "$V/win11.qcow2" "$C/win11.qcow2"
    }
    "$ROOT/scripts/winvm.sh" start
    for _ in $(seq 1 60); do vmssh hostname >/dev/null 2>&1 && break; sleep 5; done
    "$ROOT/scripts/winvm.sh" autologon on rwsuser ;;
  install)
    vmssh "New-Item -ItemType Directory -Force C:\\Users\\Public\\wctl | Out-Null" >/dev/null
    put "$BUILD/dist/remotewm-setup.exe" "C:/Users/Public/wctl/remotewm-setup.exe"
    run install <<'EOF'
start "" /wait C:\Users\Public\wctl\remotewm-setup.exe --quiet
echo setup exit code %ERRORLEVEL%
EOF
    ;;
  run) run "$1" ;;
  shell)
    vmssh 'Get-Process remotewm-shell -ErrorAction SilentlyContinue | Stop-Process -Force; exit 0' >/dev/null
    printf "Start-Process -FilePath (Join-Path \$env:LOCALAPPDATA 'Programs\\\\RemoteWM\\\\remotewm-shell.exe') -ArgumentList '%s' -RedirectStandardError 'C:\\\\Users\\\\Public\\\\wctl\\\\shell.log'\r\n" \
      "${*:---mode tiles}" > "$TMP/shell.ps1"
    put "$TMP/shell.ps1" "C:/Users/Public/wctl/shell.ps1"
    as_user powershell.exe "-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File C:\\Users\\Public\\wctl\\shell.ps1" ;;
  shot) "$ROOT/scripts/winvm.sh" screenshot "/mnt/data/RemoteWM/shots/wctl-$1.png" >/dev/null && echo "/mnt/data/RemoteWM/shots/wctl-$1.png" ;;
  qmp) python3 -I "$ROOT/tests/vm/linux/qmp.py" "$C/run/qmp.sock" "$@" ;;
  ssh) vmssh "$*" ;;
  down) "$ROOT/scripts/winvm.sh" stop || true; rm -rf "$C" "$T" ;;
  *) sed -n '2,22p' "$0"; exit 2 ;;
esac
