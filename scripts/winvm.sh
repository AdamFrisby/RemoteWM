#!/usr/bin/env bash
# Windows 11 test VM under KVM for RemoteWM (ADR 0011 test bed: agentless RDP/RemoteApp and the Windows remotewm-host).
#
#   scripts/winvm.sh create [--force]      unattended install from the evaluation ISO, then snapshot "clean"
#   scripts/winvm.sh start | stop | status
#   scripts/winvm.sh ssh [command...]      key-only SSH as rwsadmin, PowerShell is the remote shell
#   scripts/winvm.sh screenshot FILE.png   console screenshot (QMP screendump)
#   scripts/winvm.sh snapshot NAME [--force] | revert NAME | snapshots   (VM must be stopped)
#   scripts/winvm.sh rdp-info              where/how to connect over RDP (no secrets printed)
#   scripts/winvm.sh rdp-check [USER] [--app PROGRAM]   NLA login (and optionally a RemoteApp) via xfreerdp3
#   scripts/winvm.sh autologon on|off [USER] [--no-reboot]
#   scripts/winvm.sh keys KEY [N]          send a QEMU key code to the console (debugging)
#   scripts/winvm.sh licence [--activate]  evaluation licence state (slmgr /dlv, /xpr); --activate runs slmgr /ato
#                                          first (online activation; needed by clones of the "clean" snapshot)
#
# Everything (disk, TPM state, UEFI vars, unattend ISO, logs, secrets) lives in $WINVM_DIR
# (default /mnt/data/RemoteWM/vm). Settings can be overridden by environment or by $WINVM_DIR/winvm.conf.
# See docs/testing/windows-vm.md.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TPL="$ROOT/tests/vm/windows"
VM_DIR="${WINVM_DIR:-/mnt/data/RemoteWM/vm}"
# shellcheck disable=SC1091
[ -f "$VM_DIR/winvm.conf" ] && . "$VM_DIR/winvm.conf"

ISO="${WINVM_ISO:-/home/adam/Downloads/26300.9457.260913-1737.26h2_ge_release_svc_refresh_CLIENTENTERPRISEEVAL_OEMRET_x64FRE_en-us.iso}"
MEM="${WINVM_MEM:-8G}"
CPUS="${WINVM_CPUS:-6}"
DISK_SIZE="${WINVM_DISK_SIZE:-80G}"
GUEST_HOSTNAME="${WINVM_HOSTNAME:-RWS-WIN11}"
ADMIN_USER="${WINVM_ADMIN_USER:-rwsadmin}"
STD_USER="${WINVM_STD_USER:-rwsuser}"
RDP_PORT="${WINVM_RDP_PORT:-13391}"
SSH_PORT="${WINVM_SSH_PORT:-12222}"
# Extra host:guest TCP forwards (remotewm-host companion 7443 and agent 7444).
EXTRA_FWDS="${WINVM_EXTRA_FWDS-13443:7443 13444:7444}"  # set empty to disable
# Extra host:guest UDP forwards: remotewm-host's native stream (ADR 0013, config stream.udp_port 7445). Same port number on
# both sides because remotewm-host announces its own port to the controller.
EXTRA_UDP_FWDS="${WINVM_EXTRA_UDP_FWDS-7445:7445}"
VNC_DISPLAY="${WINVM_VNC_DISPLAY:-59}"
OVMF_CODE="${WINVM_OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.ms.fd}"
OVMF_VARS_TEMPLATE="${WINVM_OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.ms.fd}"
INSTALL_TIMEOUT="${WINVM_INSTALL_TIMEOUT:-7200}"
STOP_TIMEOUT="${WINVM_STOP_TIMEOUT:-180}"

DISK="$VM_DIR/win11.qcow2"
VARS="$VM_DIR/OVMF_VARS.fd"
# swtpm is confined by AppArmor (usr.bin.swtpm) to paths under $HOME (and libvirt's dirs), so its small
# state (a few KB), socket, pid and log live there; snapshots copy the state into $VM_DIR/snapshots.
TPM_HOME="${WINVM_TPM_HOME:-$HOME/.local/state/rws-winvm}"
TPM_DIR="$TPM_HOME/tpm"
SECRETS="$VM_DIR/secrets"
LOGS="$VM_DIR/logs"
RUN="$VM_DIR/run"
SNAPS="$VM_DIR/snapshots"
CFG_ISO="$SECRETS/unattend.iso"
QMP_SOCK="$RUN/qmp.sock"
TPM_SOCK="$TPM_HOME/swtpm.sock"
QEMU_PID="$RUN/qemu.pid"
TPM_PID="$TPM_HOME/swtpm.pid"
SSH_KEY="$SECRETS/${ADMIN_USER}_ed25519"
KNOWN_HOSTS="$VM_DIR/known_hosts"
INSTALLED="$VM_DIR/installed"
READY="$VM_DIR/READY"

log() { printf '[winvm %(%H:%M:%S)T] %s\n' -1 "$*" >&2; }
die() { log "ERROR: $*"; exit 1; }

qmp() { python3 -I "$TPL/qmp.py" "$QMP_SOCK" "$@"; }

qemu_pid() {
  local pid
  [ -f "$QEMU_PID" ] || return 1
  pid="$(cat "$QEMU_PID" 2>/dev/null)" || return 1
  [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null && grep -q qemu "/proc/$pid/cmdline" 2>/dev/null || return 1
  echo "$pid"
}
is_running() { qemu_pid >/dev/null; }

ssh_opts() {
  printf '%s\n' -i "$SSH_KEY" -p "$SSH_PORT" -o IdentitiesOnly=yes -o BatchMode=yes \
    -o UserKnownHostsFile="$KNOWN_HOSTS" -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR \
    -o ConnectTimeout=10 -o ServerAliveInterval=15
}
ssh_vm() {
  local opts; mapfile -t opts < <(ssh_opts)
  ssh "${opts[@]}" "$@" "$ADMIN_USER@127.0.0.1"
}
ssh_run() { local opts; mapfile -t opts < <(ssh_opts); ssh "${opts[@]}" "$ADMIN_USER@127.0.0.1" "$@"; }

wait_ssh() {
  local timeout="$1" t=0
  while [ "$t" -lt "$timeout" ]; do
    if ssh_run 'Write-Output ok' 2>/dev/null </dev/null | grep -q ok; then return 0; fi
    sleep 10; t=$((t + 10))
  done
  return 1
}

hostfwds() {
  local f="hostfwd=tcp:127.0.0.1:$RDP_PORT-:3389,hostfwd=udp:127.0.0.1:$RDP_PORT-:3389,hostfwd=tcp:127.0.0.1:$SSH_PORT-:22"
  local p
  for p in $EXTRA_FWDS; do f+=",hostfwd=tcp:127.0.0.1:${p%%:*}-:${p##*:}"; done
  for p in $EXTRA_UDP_FWDS; do f+=",hostfwd=udp:127.0.0.1:${p%%:*}-:${p##*:}"; done
  echo "$f"
}

start_vm() { # [install]
  local mode="${1:-normal}"
  is_running && { log "already running (pid $(qemu_pid))"; return 0; }
  [ -f "$DISK" ] || die "no disk at $DISK; run: $0 create"
  mkdir -p "$RUN" "$LOGS" "$TPM_HOME"
  rm -f "$QMP_SOCK" "$TPM_SOCK"
  if [ -f "$TPM_PID" ] && kill -0 "$(cat "$TPM_PID")" 2>/dev/null; then kill "$(cat "$TPM_PID")" || true; sleep 1; fi
  swtpm socket --tpm2 --tpmstate dir="$TPM_DIR" --ctrl type=unixio,path="$TPM_SOCK" \
    --log file="$TPM_HOME/swtpm.log",level=1 --pid file="$TPM_PID" --terminate --daemon 9>&-
  for _ in $(seq 1 50); do [ -S "$TPM_SOCK" ] && break; sleep 0.1; done
  local args=(
    -name "rws-winvm,process=rws-winvm"
    -machine q35,smm=on,accel=kvm
    -global driver=cfi.pflash01,property=secure,value=on
    -drive "if=pflash,format=raw,unit=0,readonly=on,file=$OVMF_CODE"
    -drive "if=pflash,format=raw,unit=1,file=$VARS"
    -cpu host,hv_relaxed,hv_vapic,hv_spinlocks=0x1fff,hv_vpindex,hv_runtime,hv_synic,hv_stimer,hv_time,hv_frequencies,hv_tlbflush,hv_ipi
    -smp "$CPUS,sockets=1,cores=$CPUS,threads=1" -m "$MEM"
    -rtc base=localtime,driftfix=slew -global kvm-pit.lost_tick_policy=discard
    -drive "file=$DISK,if=none,id=hd0,format=qcow2,cache=writeback,discard=unmap"
    -device ide-hd,drive=hd0,bus=ide.0,bootindex=0
    -chardev "socket,id=chrtpm,path=$TPM_SOCK" -tpmdev emulator,id=tpm0,chardev=chrtpm -device tpm-crb,tpmdev=tpm0
    -netdev "user,id=n0,$(hostfwds)" -device e1000e,netdev=n0,romfile=
    -device qemu-xhci,id=xhci -device usb-tablet,bus=xhci.0
    -audiodev none,id=snd0 -device ich9-intel-hda -device hda-duplex,audiodev=snd0
    -vga std -display none -vnc "127.0.0.1:$VNC_DISPLAY"
    -qmp "unix:$QMP_SOCK,server=on,wait=off"
    -chardev "file,id=ser0,path=$LOGS/serial.log,append=on" -serial chardev:ser0
    -daemonize -pidfile "$QEMU_PID" -D "$LOGS/qemu.log"
  )
  if [ "$mode" = install ]; then
    args+=(
      -drive "file=$ISO,if=none,id=cd0,media=cdrom,readonly=on" -device ide-cd,drive=cd0,bus=ide.1,bootindex=1
      -drive "file=$CFG_ISO,if=none,id=cd1,media=cdrom,readonly=on" -device ide-cd,drive=cd1,bus=ide.2
    )
  fi
  echo "--- $(date -Is) start ($mode)" >>"$LOGS/qemu.log"
  qemu-system-x86_64 "${args[@]}" 2>>"$LOGS/qemu.log" 9>&- || die "qemu failed to start; see $LOGS/qemu.log"
  log "started (pid $(qemu_pid)); VNC 127.0.0.1:$((5900 + VNC_DISPLAY)), RDP 127.0.0.1:$RDP_PORT, SSH 127.0.0.1:$SSH_PORT"
}

stop_vm() {
  is_running || { log "not running"; return 0; }
  local pid t=0; pid="$(qemu_pid)"
  log "ACPI shutdown (timeout ${STOP_TIMEOUT}s)"
  qmp powerdown || true
  while kill -0 "$pid" 2>/dev/null && [ "$t" -lt "$STOP_TIMEOUT" ]; do
    sleep 2; t=$((t + 2))
    # Windows can ignore the power button while it is busy at the lock screen; nudge it over SSH once.
    if [ "$t" -eq 60 ]; then ssh_run 'Stop-Computer -Force' </dev/null >/dev/null 2>&1 || true; fi
  done
  if kill -0 "$pid" 2>/dev/null; then
    log "still running after ${STOP_TIMEOUT}s; hard stop"
    qmp quit || kill "$pid" || true
    sleep 2; kill -0 "$pid" 2>/dev/null && kill -9 "$pid" || true
  fi
  for _ in $(seq 1 20); do [ -f "$TPM_PID" ] && kill -0 "$(cat "$TPM_PID")" 2>/dev/null || break; sleep 0.5; done
  rm -f "$QEMU_PID"
  log "stopped"
}

require_stopped() { ! is_running || die "the VM is running; run: $0 stop"; }

gen_password() { # 24 chars: upper, lower, digit and a symbol; XML/shell-safe charset
  python3 -I -c '
import secrets, string
alnum = string.ascii_letters + string.digits
while True:
    s = "".join(secrets.choice(alnum) for _ in range(22))
    if any(c.isupper() for c in s) and any(c.islower() for c in s) and any(c.isdigit() for c in s):
        break
i = secrets.randbelow(20) + 1
print(s[:i] + secrets.choice("-_.+") + s[i:] + secrets.choice("-_.+"))'
}

ensure_secrets() {
  mkdir -p "$SECRETS"; chmod 700 "$SECRETS"
  local u
  for u in "$ADMIN_USER" "$STD_USER"; do
    if [ ! -s "$SECRETS/$u.password" ]; then
      (umask 077; gen_password >"$SECRETS/$u.password")
      log "generated password for $u -> $SECRETS/$u.password"
    fi
    chmod 600 "$SECRETS/$u.password"
  done
  if [ ! -f "$SSH_KEY" ]; then
    (umask 077; ssh-keygen -q -t ed25519 -N '' -C "$ADMIN_USER@rws-winvm" -f "$SSH_KEY")
    log "generated SSH key $SSH_KEY"
  fi
  chmod 600 "$SSH_KEY"
}

build_unattend_iso() {
  local stage="$SECRETS/unattend-stage" tpl admin_pw user_pw
  rm -rf "$stage"; (umask 077; mkdir -p "$stage/rws")
  admin_pw="$(<"$SECRETS/$ADMIN_USER.password")"
  user_pw="$(<"$SECRETS/$STD_USER.password")"
  tpl="$(<"$TPL/autounattend.xml.in")"
  # Pure bash substitution: passwords never appear on a command line.
  tpl="${tpl//@@HOSTNAME@@/$GUEST_HOSTNAME}"
  tpl="${tpl//@@ADMIN_USER@@/$ADMIN_USER}"
  tpl="${tpl//@@USER_USER@@/$STD_USER}"
  tpl="${tpl//@@ADMIN_PW@@/$admin_pw}"
  tpl="${tpl//@@USER_PW@@/$user_pw}"
  (umask 077; printf '%s\n' "$tpl" >"$stage/autounattend.xml")
  cp "$TPL/firstboot.ps1" "$stage/rws/"
  cp "$SSH_KEY.pub" "$stage/rws/admin_authorized_keys"
  printf 'admin=%s\r\nuser=%s\r\n' "$ADMIN_USER" "$STD_USER" >"$stage/rws/accounts.txt"
  rm -f "$CFG_ISO"
  (umask 077; genisoimage -quiet -J -r -V RWSCFG -o "$CFG_ISO" "$stage")
  chmod 600 "$CFG_ISO"
  rm -rf "$stage"
}

snapshot_save() { # NAME [--force]
  local name="$1" force="${2:-}"
  require_stopped
  [[ "$name" =~ ^[A-Za-z0-9_.-]+$ ]] || die "bad snapshot name"
  if qemu-img snapshot -l "$DISK" | awk 'NR>2{print $2}' | grep -qx "$name"; then
    [ "$force" = --force ] || die "snapshot $name exists (use --force to replace)"
    qemu-img snapshot -d "$name" "$DISK"
  fi
  qemu-img snapshot -c "$name" "$DISK"
  rm -rf "${SNAPS:?}/$name"; mkdir -p "$SNAPS/$name"
  cp -a "$TPM_DIR" "$SNAPS/$name/tpm"; cp "$VARS" "$SNAPS/$name/OVMF_VARS.fd"
  log "snapshot $name saved (disk internal snapshot + TPM state + UEFI vars)"
}

snapshot_revert() {
  local name="$1"
  require_stopped
  [ -d "$SNAPS/$name" ] || die "no snapshot $name (see: $0 snapshots)"
  qemu-img snapshot -a "$name" "$DISK"
  rm -rf "$TPM_DIR"; cp -a "$SNAPS/$name/tpm" "$TPM_DIR"; cp "$SNAPS/$name/OVMF_VARS.fd" "$VARS"
  log "reverted to $name"
}

write_ready() {
  cat >"$READY" <<EOF
RemoteWM Windows 11 test VM ($GUEST_HOSTNAME) is installed and usable. Written $(date -Is).
Control:   $ROOT/scripts/winvm.sh start|stop|status|ssh|rdp-info|snapshot|revert|autologon
Started:   yes when this file was written (check: scripts/winvm.sh status)
RDP:       127.0.0.1:$RDP_PORT (NLA; TCP+UDP)
SSH:       127.0.0.1:$SSH_PORT  user $ADMIN_USER, key $SSH_KEY (key-only, PowerShell shell)
Forwards:  $(for p in $EXTRA_FWDS; do printf '127.0.0.1:%s->guest %s  ' "${p%%:*}" "${p##*:}"; done)(reserved for remotewm-host)
Console:   VNC 127.0.0.1:$((5900 + VNC_DISPLAY)) (no password), QMP $QMP_SOCK
Accounts:  $ADMIN_USER (Administrators, Remote Desktop Users)  password file $SECRETS/$ADMIN_USER.password
           $STD_USER  (Users, Remote Desktop Users)           password file $SECRETS/$STD_USER.password
RemoteApp: unlisted programs allowed (fDisabledAllowList=1), e.g. xfreerdp3 /app:program:'C:\Windows\System32\notepad.exe' (full paths; the '||notepad' alias is not registered)
Snapshots: $(ls "$SNAPS" 2>/dev/null | tr '\n' ' ')(clean = tier 0, no RemoteWM software; revert needs the VM stopped)
Docs:      $ROOT/docs/testing/windows-vm.md
EOF
}

cmd_create() {
  local force="${1:-}"
  mkdir -p "$VM_DIR"; exec 9>"$VM_DIR/.create.lock"
  flock -n 9 || die "another create is running"
  if [ -f "$INSTALLED" ] && [ "$force" != --force ]; then
    log "already installed ($INSTALLED); use 'create --force' to reinstall from scratch"
    [ -d "$SNAPS/clean" ] || log "warning: no 'clean' snapshot"
    return 0
  fi
  [ -r "$ISO" ] || die "ISO not found: $ISO"
  [ -w /dev/kvm ] || die "no write access to /dev/kvm"
  for t in qemu-system-x86_64 qemu-img swtpm swtpm_setup genisoimage python3 ssh ssh-keygen; do
    command -v "$t" >/dev/null || die "missing tool: $t"
  done
  [ -f "$OVMF_CODE" ] && [ -f "$OVMF_VARS_TEMPLATE" ] || die "OVMF Secure Boot firmware not found"
  local t0=$SECONDS
  if is_running && [ -f "$RUN/installing" ]; then
    # A previous create was interrupted (e.g. its terminal closed) while Windows was installing: keep waiting.
    t0=$(( SECONDS - ($(date +%s) - $(stat -c %Y "$RUN/installing")) ))
    log "resuming: install in progress since $(date -r "$RUN/installing" +%H:%M:%S)"
  else
    is_running && stop_vm
    mkdir -p "$VM_DIR" "$LOGS" "$RUN" "$SNAPS"
    rm -f "$READY" "$INSTALLED"
    ensure_secrets
    build_unattend_iso
    log "unattend ISO built ($CFG_ISO)"
    rm -f "$DISK"; qemu-img create -q -f qcow2 "$DISK" "$DISK_SIZE"
    rm -rf "${SNAPS:?}"/*
    cp "$OVMF_VARS_TEMPLATE" "$VARS"
    rm -rf "$TPM_DIR"; mkdir -p "$TPM_DIR"; chmod 700 "$TPM_HOME"
    swtpm_setup --tpm2 --tpmstate "$TPM_DIR" --createek --overwrite >"$LOGS/swtpm_setup.log" 2>&1 \
      || die "swtpm_setup failed; see $LOGS/swtpm_setup.log"
    rm -f "$KNOWN_HOSTS" "$LOGS/serial.log"; : >"$LOGS/serial.log"
    start_vm install
    touch "$RUN/installing"
    # "Press any key to boot from CD or DVD": press Enter for ~20 s, then stop (later Enters would hit Setup's
    # Cancel button). The empty disk boots first, so the prompt appears only on this first boot.
    qmp sendkey ret 30 0.7 >/dev/null 2>&1 || true
  fi
  log "installing; progress: $LOGS/serial.log, console: $LOGS/install-latest.png (timeout ${INSTALL_TIMEOUT}s)"
  local seen=0 lines
  while ! grep -aq 'RWS-SETUP-DONE' "$LOGS/serial.log" 2>/dev/null; do
    is_running || die "VM exited during install; see $LOGS/qemu.log and $LOGS/install-latest.png"
    [ $((SECONDS - t0)) -lt "$INSTALL_TIMEOUT" ] || die "install timed out; see $LOGS/install-latest.png"
    qmp screendump "$LOGS/install-latest.png" 2>/dev/null || true
    lines="$(grep -ac '^RWS:' "$LOGS/serial.log" 2>/dev/null || true)"
    if [ "$lines" -gt "$seen" ]; then grep -a '^RWS:' "$LOGS/serial.log" | tail -n +$((seen + 1)) | tr -d '\r' >&2; seen=$lines; fi
    sleep 30
  done
  grep -a '^RWS:' "$LOGS/serial.log" | tail -n +$((seen + 1)) | tr -d '\r' >&2 || true
  log "first-boot configuration done after $(( (SECONDS - t0) / 60 )) min; checking SSH"
  wait_ssh 600 || die "SSH did not come up"
  stop_vm
  rm -f "$CFG_ISO" "$RUN/installing"   # contains the passwords; regenerated by the next create
  touch "$INSTALLED"
  snapshot_save clean --force
  start_vm
  wait_ssh 600 || die "SSH did not come up after the clean snapshot"
  ssh_run 'Get-ComputerInfo | Select-Object OsName,OsVersion,CsName | Format-List' </dev/null >&2
  write_ready
  log "create finished in $(( (SECONDS - t0) / 60 )) min; $READY written"
}

cmd_status() {
  if is_running; then
    echo "running: pid $(qemu_pid) ($(qmp status 2>/dev/null || echo '?'))"
    if ssh_run 'Write-Output ok' </dev/null 2>/dev/null | grep -q ok; then echo "ssh: up (127.0.0.1:$SSH_PORT)"; else echo "ssh: not answering"; fi
  else
    echo "stopped"
  fi
  [ -f "$INSTALLED" ] && echo "installed: yes" || echo "installed: no (run create)"
  echo "ports: RDP 127.0.0.1:$RDP_PORT  SSH 127.0.0.1:$SSH_PORT  extra: $EXTRA_FWDS  VNC 127.0.0.1:$((5900 + VNC_DISPLAY))"
  echo "snapshots: $(ls "$SNAPS" 2>/dev/null | tr '\n' ' ')"
  echo "dir: $VM_DIR"
}

cmd_rdp_info() {
  cat <<EOF
host:      127.0.0.1
port:      $RDP_PORT (TCP+UDP), NLA required
users:     $STD_USER (standard)   password file: $SECRETS/$STD_USER.password
           $ADMIN_USER (admin)     password file: $SECRETS/$ADMIN_USER.password
domain:    $GUEST_HOSTNAME (or empty)
remoteapp: any program path or '||alias' (unlisted programs allowed)
example:   xfreerdp3 /v:127.0.0.1:$RDP_PORT /u:$STD_USER /cert:ignore /from-stdin:force < $SECRETS/$STD_USER.password
EOF
}

cmd_rdp_check() { # [USER] [--app PROGRAM]
  local user="$STD_USER" app=""
  while [ $# -gt 0 ]; do
    case "$1" in --app) app="$2"; shift 2 ;; *) user="$1"; shift ;; esac
  done
  [ -s "$SECRETS/$user.password" ] || die "no password file for $user"
  local shot="$LOGS/rdp-check-$user.png"
  # The password goes in on stdin (xfreerdp3 /from-stdin), inside a throwaway dev container.
  if [ -z "$app" ]; then
    REMOTEWM_DOCKER_ARGS="--network host -i" "$ROOT/scripts/dev.sh" \
      xfreerdp3 /auth-only /v:127.0.0.1:"$RDP_PORT" /u:"$user" /d: /cert:ignore /from-stdin:force /log-level:WARN \
      <"$SECRETS/$user.password"
    log "NLA auth-only login as $user: OK"
  else
    # Xvfb + xfreerdp3 in the container; RAIL windows appear as top-level X windows. stdin (the password) is
    # handed to the background xfreerdp3 explicitly (bash gives async jobs /dev/null otherwise).
    REMOTEWM_DOCKER_ARGS="--network host -i -v $LOGS:$LOGS" "$ROOT/scripts/dev.sh" bash -c '
      out="$1"; wait_s="$2"; shift 2
      Xvfb :77 -screen 0 1280x800x24 >/dev/null 2>&1 & xv=$!; export DISPLAY=:77; sleep 1
      exec 3<&0; xfreerdp3 "$@" <&3 >"${out%.png}.log" 2>&1 & fr=$!
      sleep "$wait_s"; import -window root "$out" || true
      echo "X windows:"; xdotool search --name . 2>/dev/null | while read -r w; do xdotool getwindowname "$w"; done | sort -u
      kill $fr 2>/dev/null && echo "xfreerdp3 still connected after ${wait_s}s" || echo "xfreerdp3 exited early"
      wait $fr 2>/dev/null || true; kill $xv || true
      grep -E "ERRINFO|ERRCONNECT|LOGON_FAILED" "${out%.png}.log" | grep -v DANGER | head -5 || true' _ "$shot" "${WINVM_RDP_WAIT:-45}" \
      /v:127.0.0.1:"$RDP_PORT" /u:"$user" /d: /cert:ignore /from-stdin:force /log-level:INFO /app:program:"$app" \
      <"$SECRETS/$user.password"
    log "RemoteApp '$app' as $user: X screenshot at $shot"
  fi
}

cmd_autologon() { # on|off [USER] [--no-reboot]
  local mode="${1:-}" user="$STD_USER" reboot=1; shift || true
  while [ $# -gt 0 ]; do case "$1" in --no-reboot) reboot=0 ;; *) user="$1" ;; esac; shift; done
  [ "$mode" = on ] || [ "$mode" = off ] || die "usage: $0 autologon on|off [USER] [--no-reboot]"
  local enc
  enc="$(iconv -f utf-8 -t utf-16le "$TPL/autologon.ps1" | base64 -w0)"
  { echo "$mode"; echo "$user"; [ "$mode" = on ] && cat "$SECRETS/$user.password"; } \
    | ssh_run "powershell -NoProfile -NonInteractive -EncodedCommand $enc" \
      2> >(grep -v -e '^#< CLIXML' -e '^<Objs Version' >&2)   # drop the nested shell's progress records
  if [ "$reboot" = 1 ]; then
    log "rebooting the guest so the console session follows the new setting"
    ssh_run 'Restart-Computer -Force' </dev/null || true
    sleep 20; wait_ssh 600 || die "SSH did not come back after reboot"
    log "guest back"
  fi
}

usage() { sed -n '2,16p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }

verb="${1:-}"; [ $# -gt 0 ] && shift
case "$verb" in
  create) cmd_create "$@" ;;
  start) start_vm normal ;;
  stop) stop_vm ;;
  status) cmd_status ;;
  ssh) if [ $# -eq 0 ]; then ssh_vm -t; else ssh_run "$*"; fi ;;
  screenshot) [ $# -eq 1 ] || usage 2; is_running || die "not running"; qmp screendump "$1"; log "wrote $1" ;;
  snapshot) [ $# -ge 1 ] || usage 2; snapshot_save "$@" ;;
  revert) [ $# -eq 1 ] || usage 2; snapshot_revert "$1" ;;
  snapshots) qemu-img snapshot -l "$DISK" ;;
  rdp-info) cmd_rdp_info ;;
  rdp-check) cmd_rdp_check "$@" ;;
  autologon) cmd_autologon "$@" ;;
  keys) is_running || die "not running"; qmp sendkey "$1" "${2:-1}" ;;
  licence|license)
    is_running || die "not running"
    if [ "${1:-}" = --activate ]; then ssh_run 'cscript //nologo C:\Windows\System32\slmgr.vbs /ato'; fi
    ssh_run 'cscript //nologo C:\Windows\System32\slmgr.vbs /dlv | Select-String "Name:|License Status|expiration|rearm"; cscript //nologo C:\Windows\System32\slmgr.vbs /xpr' ;;
  -h|--help|help|"") usage 0 ;;
  *) usage 2 ;;
esac
