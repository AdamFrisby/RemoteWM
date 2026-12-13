#!/usr/bin/env bash
# Linux desktop test VMs under KVM for RemoteWM interoperability tests (KDE Plasma, GNOME, XFCE).
#
#   scripts/linuxvm.sh <vm> create [--force]   Ubuntu 26.04 cloud image + cloud-init, unattended; snapshot "clean"
#   scripts/linuxvm.sh <vm> start | stop | status | info
#   scripts/linuxvm.sh <vm> ssh [command...]   key-only SSH as the test user (passwordless sudo)
#   scripts/linuxvm.sh <vm> screenshot FILE.png        QMP screendump of the console
#   scripts/linuxvm.sh <vm> input VERB ARGS...         REAL input via QMP: key ctrl-alt-t | type TEXT |
#                                                      click X Y [btn] [n] | move X Y | drag X1 Y1 X2 Y2 | scroll X Y N
#   scripts/linuxvm.sh <vm> snapshot NAME [--force] | revert NAME | snapshots   (VM must be stopped)
#   scripts/linuxvm.sh <vm> access             enable the DE's built-in remote access (KRdp / gnome-remote-desktop /
#                                              xrdp + x11vnc) with the test user's credentials (tests/vm/linux/access-*.sh)
#   scripts/linuxvm.sh <vm> agent [BUILD_BIN]  copy remotewm-seamless-agent into the VM and run it in the user's session
#   scripts/linuxvm.sh ready                   write /mnt/data/RemoteWM/vm/LINUX-READY
#
# vm = kde | gnome | xfce. Everything lives in $LINUXVM_ROOT/linux-<vm>/ (default /mnt/data/RemoteWM/vm);
# passwords only in $LINUXVM_ROOT/secrets/<vm>-*.txt (0600). See docs/testing/linux-vms.md.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TPL="$ROOT/tests/vm/linux"
VMROOT="${LINUXVM_ROOT:-/mnt/data/RemoteWM/vm}"
SECRETS="$VMROOT/secrets"
IMAGES="$VMROOT/images"
BASE_URL="${LINUXVM_IMAGE_URL:-https://cloud-images.ubuntu.com/resolute/current}"
BASE_IMG="$IMAGES/resolute-server-cloudimg-amd64.img"
USERNAME="${LINUXVM_USER:-rws}"
MIN_FREE_GB="${LINUXVM_MIN_FREE_GB:-20}"
INSTALL_TIMEOUT="${LINUXVM_INSTALL_TIMEOUT:-5400}"
STOP_TIMEOUT="${LINUXVM_STOP_TIMEOUT:-120}"

log() { printf '[linuxvm %s %(%H:%M:%S)T] %s\n' "${VM:-}" -1 "$*" >&2; }
die() { log "ERROR: $*"; exit 1; }
usage() { sed -n '2,19p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }

# name | memory | vCPUs | ssh | rdp | vnc | agent | qemu vnc display | extra forwards host:guest
vm_table() {
  case "$1" in
    kde)   echo "6G 4 12223 13392 15992 13452 60 -" ;;
    gnome) echo "6G 4 12224 13393 15993 13453 61 13395:3390" ;;   # 3390: GNOME desktop sharing when remote login owns 3389
    xfce)  echo "4G 4 12225 13394 15994 13454 62 -" ;;
    *) return 1 ;;
  esac
}

select_vm() {
  VM="$1"
  read -r MEM CPUS SSH_PORT RDP_PORT VNC_PORT AGENT_PORT VNC_DISPLAY EXTRA_FWDS < <(vm_table "$VM") \
    || die "unknown vm '$VM' (kde | gnome | xfce)"
  DIR="$VMROOT/linux-$VM"
  DISK="$DIR/disk.qcow2"
  SEED="$DIR/seed.iso"
  RUN="$DIR/run"; LOGS="$DIR/logs"
  QMP_SOCK="$RUN/qmp.sock"; QEMU_PID="$RUN/qemu.pid"
  KNOWN_HOSTS="$DIR/known_hosts"
  SSH_KEY="$SECRETS/linux-${VM}_ed25519"
  PW_FILE="$SECRETS/$VM-$USERNAME-password.txt"
  VNCPW_FILE="$SECRETS/$VM-vnc-password.txt"
  INSTALLED="$DIR/installed"
}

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
ssh_run() { local o; mapfile -t o < <(ssh_opts); ssh "${o[@]}" "$USERNAME@127.0.0.1" "$@"; }
scp_to() { local o; mapfile -t o < <(ssh_opts | sed 's/^-p$/-P/'); scp -q "${o[@]}" "$@"; }

wait_ssh() {
  local timeout="$1" t=0
  while [ "$t" -lt "$timeout" ]; do
    ssh_run true </dev/null 2>/dev/null && return 0
    sleep 5; t=$((t + 5))
  done
  return 1
}

mem_check() {
  local avail_kb need_gb
  avail_kb="$(awk '/MemAvailable/{print $2}' /proc/meminfo)"
  need_gb="${MEM%G}"
  if [ $(( avail_kb / 1048576 - need_gb )) -lt "$MIN_FREE_GB" ]; then
    die "only $(( avail_kb / 1048576 )) GB available; starting this ${MEM} VM would leave < ${MIN_FREE_GB} GB free"
  fi
}

hostfwds() {
  local f="hostfwd=tcp:127.0.0.1:$SSH_PORT-:22"
  f+=",hostfwd=tcp:127.0.0.1:$RDP_PORT-:3389,hostfwd=udp:127.0.0.1:$RDP_PORT-:3389"
  f+=",hostfwd=tcp:127.0.0.1:$VNC_PORT-:5900,hostfwd=tcp:127.0.0.1:$AGENT_PORT-:5950"
  local p
  [ "$EXTRA_FWDS" = - ] || for p in ${EXTRA_FWDS//,/ }; do f+=",hostfwd=tcp:127.0.0.1:${p%%:*}-:${p##*:}"; done
  echo "$f"
}

start_vm() { # [install]
  local mode="${1:-normal}"
  is_running && { log "already running (pid $(qemu_pid))"; return 0; }
  [ -f "$DISK" ] || die "no disk at $DISK; run: $0 $VM create"
  mem_check
  mkdir -p "$RUN" "$LOGS"; rm -f "$QMP_SOCK"
  local args=(
    -name "rws-linux-$VM,process=rws-linux-$VM"
    -machine q35,accel=kvm -cpu host -smp "$CPUS" -m "$MEM"
    -drive "file=$DISK,if=virtio,format=qcow2,cache=writeback,discard=unmap"
    -netdev "user,id=n0,hostname=rws-$VM,$(hostfwds)" -device virtio-net-pci,netdev=n0
    -device virtio-vga,xres=1920,yres=1080
    -device qemu-xhci,id=xhci -device usb-tablet,bus=xhci.0 -device usb-kbd,bus=xhci.0
    -audiodev none,id=snd0 -device ich9-intel-hda -device hda-duplex,audiodev=snd0
    -device virtio-rng-pci
    -chardev socket,id=qga0,path="$RUN/qga.sock",server=on,wait=off
    -device virtio-serial -device virtserialport,chardev=qga0,name=org.qemu.guest_agent.0
    -display none -vnc "127.0.0.1:$VNC_DISPLAY"
    -qmp "unix:$QMP_SOCK,server=on,wait=off"
    -chardev "file,id=ser0,path=$LOGS/serial.log,append=on" -serial chardev:ser0
    -daemonize -pidfile "$QEMU_PID" -D "$LOGS/qemu.log"
  )
  [ "$mode" = install ] && args+=(-drive "file=$SEED,if=virtio,format=raw,readonly=on")
  echo "--- $(date -Is) start ($mode)" >>"$LOGS/qemu.log"
  qemu-system-x86_64 "${args[@]}" 2>>"$LOGS/qemu.log" 9>&- || die "qemu failed to start; see $LOGS/qemu.log"
  log "started (pid $(qemu_pid), $MEM, $CPUS vCPU); console VNC 127.0.0.1:$((5900 + VNC_DISPLAY)), SSH $SSH_PORT, RDP $RDP_PORT, VNC $VNC_PORT, agent $AGENT_PORT"
}

stop_vm() {
  is_running || { log "not running"; return 0; }
  local pid t=0; pid="$(qemu_pid)"
  log "shutting down (timeout ${STOP_TIMEOUT}s)"
  ssh_run 'sudo systemctl poweroff' </dev/null >/dev/null 2>&1 || qmp powerdown || true
  while kill -0 "$pid" 2>/dev/null && [ "$t" -lt "$STOP_TIMEOUT" ]; do sleep 2; t=$((t + 2)); done
  if kill -0 "$pid" 2>/dev/null; then
    log "still running after ${STOP_TIMEOUT}s; hard stop"
    qmp quit || kill "$pid" || true
    sleep 2; kill -0 "$pid" 2>/dev/null && kill -9 "$pid" || true
  fi
  rm -f "$QEMU_PID"
  log "stopped"
}

require_stopped() { ! is_running || die "the VM is running; run: $0 $VM stop"; }

gen_password() { # 20 chars, alphanumeric plus one symbol: safe for RDP/PAM/shell configs
  python3 -I -c '
import secrets, string
a = string.ascii_letters + string.digits
while True:
    s = "".join(secrets.choice(a) for _ in range(19))
    if any(c.isupper() for c in s) and any(c.islower() for c in s) and any(c.isdigit() for c in s):
        break
i = secrets.randbelow(18) + 1
print(s[:i] + secrets.choice("-_.") + s[i:])'
}

ensure_secrets() {
  mkdir -p "$SECRETS"; chmod 700 "$SECRETS"
  if [ ! -s "$PW_FILE" ]; then (umask 077; gen_password >"$PW_FILE"); log "generated password -> $PW_FILE"; fi
  if [ ! -s "$VNCPW_FILE" ]; then  # RFB VncAuth uses at most 8 characters
    (umask 077; python3 -I -c 'import secrets,string;a=string.ascii_letters+string.digits;print("".join(secrets.choice(a) for _ in range(8)))' >"$VNCPW_FILE")
  fi
  chmod 600 "$PW_FILE" "$VNCPW_FILE"
  if [ ! -f "$SSH_KEY" ]; then (umask 077; ssh-keygen -q -t ed25519 -N '' -C "$USERNAME@rws-$VM" -f "$SSH_KEY"); fi
  chmod 600 "$SSH_KEY"
}

build_seed() {
  local stage="$DIR/seed-stage" ud hash
  rm -rf "$stage"; (umask 077; mkdir -p "$stage")
  # The hash is computed from stdin: the password never appears on a command line.
  hash="$(openssl passwd -6 -stdin <"$PW_FILE")"
  ud="$(<"$TPL/user-data.in")"
  ud="${ud//@@VM@@/$VM}"; ud="${ud//@@USER@@/$USERNAME}"; ud="${ud//@@HASH@@/$hash}"
  ud="${ud//@@PUBKEY@@/$(<"$SSH_KEY.pub")}"
  ud="${ud//@@PROVISION_B64@@/$(base64 -w0 "$TPL/provision.sh")}"
  (umask 077; printf '%s\n' "$ud" >"$stage/user-data"
   printf 'instance-id: rws-%s-%s\nlocal-hostname: rws-%s\n' "$VM" "$(date +%s)" "$VM" >"$stage/meta-data")
  rm -f "$SEED"
  (umask 077; genisoimage -quiet -J -r -V cidata -o "$SEED" "$stage/user-data" "$stage/meta-data")
  chmod 600 "$SEED"; rm -rf "$stage"
}

ensure_base_image() {
  mkdir -p "$IMAGES"
  local sums="$IMAGES/SHA256SUMS" name; name="$(basename "$BASE_IMG")"
  if [ ! -f "$BASE_IMG" ]; then
    log "downloading $name"
    curl -fsSL -o "$BASE_IMG.part" "$BASE_URL/$name" && mv "$BASE_IMG.part" "$BASE_IMG"
  fi
  curl -fsSL -o "$sums" "$BASE_URL/SHA256SUMS" 2>/dev/null || true
  if [ -s "$sums" ] && grep -q "$name" "$sums"; then
    if ! (cd "$IMAGES" && grep " \*\?$name\$" SHA256SUMS | sed 's/ \*/  /' | sha256sum -c --quiet 2>/dev/null); then
      log "checksum differs from the current published image (base image was updated upstream); keeping ours"
    fi
  fi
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
  log "snapshot $name saved"
}

snapshot_revert() { require_stopped; qemu-img snapshot -a "$1" "$DISK"; log "reverted to $1"; }

cmd_create() {
  local force="${1:-}"
  mkdir -p "$DIR"; exec 9>"$DIR/.create.lock"
  flock -n 9 || die "another create is running"
  if [ -f "$INSTALLED" ] && [ "$force" != --force ]; then
    log "already installed ($INSTALLED); use 'create --force' to reinstall from scratch"; return 0
  fi
  [ -w /dev/kvm ] || die "no write access to /dev/kvm"
  for t in qemu-system-x86_64 qemu-img genisoimage openssl python3 ssh ssh-keygen curl; do
    command -v "$t" >/dev/null || die "missing tool: $t"
  done
  local t0=$SECONDS
  # Resume: provisioning already finished (and powered off) but the post-install steps did not run.
  if [ "$force" != --force ] && [ -f "$DISK" ] && grep -aq 'RWS: provisioning' "$LOGS/serial.log" 2>/dev/null \
     && { is_running || grep -aq 'RWS-PROVISION-DONE' "$LOGS/serial.log"; }; then
    if is_running; then
      log "resuming: waiting for provisioning to finish and the VM to power off"
      while is_running; do
        grep -aq 'RWS-PROVISION-FAILED' "$LOGS/serial.log" && die "provisioning failed; see $LOGS/serial.log"
        sleep 10
      done
    fi
    grep -aq 'RWS-PROVISION-DONE' "$LOGS/serial.log" || die "VM powered off without finishing; see $LOGS/serial.log"
    log "resuming after provisioning"
    finish_create "$t0"; return 0
  fi
  is_running && stop_vm
  mkdir -p "$LOGS" "$RUN"; rm -f "$INSTALLED"
  ensure_secrets
  ensure_base_image
  build_seed
  rm -f "$DISK"
  qemu-img create -q -f qcow2 -F qcow2 -b "$BASE_IMG" "$DISK" 40G
  rm -f "$KNOWN_HOSTS"; : >"$LOGS/serial.log"
  start_vm install
  log "provisioning; progress: $LOGS/serial.log, console: $LOGS/install-latest.png (timeout ${INSTALL_TIMEOUT}s)"
  local seen=0 lines
  while is_running; do
    [ $((SECONDS - t0)) -lt "$INSTALL_TIMEOUT" ] || die "provisioning timed out; see $LOGS/serial.log"
    qmp screendump "$LOGS/install-latest.png" 2>/dev/null || true
    # An empty log is normal before cloud-init starts. grep exits 1 on no matches under pipefail.
    lines="$(awk '/^RWS:/ { n++ } END { print n+0 }' "$LOGS/serial.log")"
    if [ "$lines" -gt "$seen" ]; then grep -a '^RWS:' "$LOGS/serial.log" | tail -n +$((seen + 1)) | tr -d '\r' >&2; seen=$lines; fi
    grep -aq 'RWS-PROVISION-FAILED' "$LOGS/serial.log" && die "provisioning failed; see $LOGS/serial.log"
    sleep 15
  done
  grep -aq 'RWS-PROVISION-DONE' "$LOGS/serial.log" || die "VM powered off without finishing; see $LOGS/serial.log"
  finish_create "$t0"
}

finish_create() {
  local t0="$1"
  rm -f "$SEED"; rm -f "$QEMU_PID"
  touch "$INSTALLED"
  snapshot_save clean --force
  start_vm
  wait_ssh 600 || die "SSH did not come up"
  wait_session 300 || log "warning: no graphical session yet"
  log "create finished in $(( (SECONDS - t0) / 60 )) min"
}

session_info() { # prints "<type> <state> <desktop>" of the test user's graphical session
  ssh_run 'for s in $(loginctl list-sessions --no-legend | awk "{print \$1}"); do
      eval "$(loginctl show-session "$s" -p Type -p State -p Name -p Desktop -p Class | sed "s/=\(.*\)/=\"\1\"/")"
      [ "$Class" = user ] && [ "$Type" != tty ] && [ "$Type" != unspecified ] && echo "$Type $State ${Desktop:-?} session=$s"
    done; true' </dev/null 2>/dev/null
}

wait_session() {
  local timeout="$1" t=0
  while [ "$t" -lt "$timeout" ]; do
    session_info | grep active >/dev/null && return 0
    sleep 5; t=$((t + 5))
  done
  return 1
}

cmd_status() {
  if is_running; then
    echo "running: pid $(qemu_pid) ($(qmp status 2>/dev/null || echo '?'))"
    if ssh_run true </dev/null 2>/dev/null; then
      echo "ssh: up (127.0.0.1:$SSH_PORT)"; echo "graphical session: $(session_info || true)"
    else echo "ssh: not answering"; fi
  else
    echo "stopped"
  fi
  [ -f "$INSTALLED" ] && echo "installed: yes" || echo "installed: no (run create)"
  cmd_ports
  [ -f "$DISK" ] && echo "snapshots: $(qemu-img snapshot -l -U "$DISK" 2>/dev/null | awk 'NR>2{print $2}' | tr '\n' ' ')"
  echo "dir: $DIR"
}

cmd_ports() {
  echo "ports: SSH 127.0.0.1:$SSH_PORT  RDP 127.0.0.1:$RDP_PORT  VNC 127.0.0.1:$VNC_PORT  agent 127.0.0.1:$AGENT_PORT (guest 5950)  console VNC 127.0.0.1:$((5900 + VNC_DISPLAY))  extra: $EXTRA_FWDS"
}

cmd_info() {
  cat <<EOF
vm:        $VM (rws-$VM), $MEM RAM, $CPUS vCPU, $DIR
user:      $USERNAME (passwordless sudo; SSH key only)   password file: $PW_FILE
ssh:       $0 $VM ssh   (127.0.0.1:$SSH_PORT, key $SSH_KEY)
$(cmd_ports)
vnc pw:    $VNCPW_FILE (8 chars, VncAuth servers in the VM)
qmp:       $QMP_SOCK
EOF
}

cmd_access() {
  local script="$TPL/access-$VM.sh"
  [ -f "$script" ] || die "no $script"
  is_running || die "not running"
  wait_session 120 || die "no active graphical session"
  scp_to "$script" "$USERNAME@127.0.0.1:/tmp/remotewm-access.sh"
  # Secrets travel on stdin only (line 1: user password, line 2: VNC password).
  local out="$LOGS/access.log" pid clicked=0
  { cat "$PW_FILE"; cat "$VNCPW_FILE"; } | ssh_run "bash /tmp/remotewm-access.sh '$USERNAME'; rc=\$?; rm -f /tmp/remotewm-access.sh; exit \$rc" >"$out" 2>&1 &
  pid=$!
  while kill -0 "$pid" 2>/dev/null; do
    # GNOME autologin: the first keyring write opens gnome-shell's "Choose password for new keyring" dialog.
    # Answer it like an ordinary user, with real input: blank password, Continue, "Store unencrypted" Continue.
    if [ "$clicked" = 0 ] && grep -q KEYRING-PROMPT-EXPECTED "$out"; then
      sleep 5; qmp screendump "$LOGS/access-keyring-1.png" || true
      qmp click 1065 676; sleep 2; qmp screendump "$LOGS/access-keyring-2.png" || true
      qmp click 1065 636; clicked=1
      log "answered the new-keyring dialog (screens: $LOGS/access-keyring-*.png)"
    fi
    sleep 1
  done
  cat "$out"; wait "$pid"
}

cmd_agent() {
  local bin="${1:-/mnt/data/RemoteWM/build/linuxvm/bin}"
  [ -x "$bin/remotewm-seamless-agent" ] || die "no $bin/remotewm-seamless-agent"
  is_running || die "not running"
  ssh_run 'mkdir -p ~/.local/lib/remotewm' </dev/null
  # Upload beside the running binary and rename over it (a running executable cannot be overwritten in place).
  scp_to "$bin/remotewm-seamless-agent" "$USERNAME@127.0.0.1:.local/lib/remotewm/remotewm-seamless-agent.new"
  scp_to "$TPL/agent-session.sh" "$USERNAME@127.0.0.1:.local/lib/remotewm/"
  ssh_run 'cd ~/.local/lib/remotewm && mv -f remotewm-seamless-agent.new remotewm-seamless-agent && bash ./agent-session.sh install' </dev/null
}

cmd_ready() {
  local out="$VMROOT/LINUX-READY" v
  {
    echo "RemoteWM Linux desktop test VMs (written $(date -Is)). Control: $ROOT/scripts/linuxvm.sh <vm> start|stop|status|ssh|info"
    echo "Docs: $ROOT/docs/testing/linux-vms.md   Test user: $USERNAME (passwordless sudo, SSH key only)"
    echo "Host test client: $ROOT/tests/vm/linux/remotewm-vms.sh up|shell|status (state /mnt/data/RemoteWM/vm/remotewm-host-client)"
    echo "Second client in the GNOME VM: $ROOT/tests/vm/linux/client-in-vm.sh gnome up|shell|status"
    for v in kde gnome xfce; do
      select_vm "$v"
      echo
      echo "[$v] $(is_running && echo running || echo stopped); $MEM RAM; dir $DIR"
      case "$v" in
        kde) echo "  serves: RDP=KRdp 6.6 (needs H.264: unusable with Ubuntu FreeRDP), VNC=Krfb (portal consent after each login), agent on XWayland" ;;
        gnome) echo "  serves: RDP=gnome-remote-desktop desktop sharing, 13395=grd remote login (GDM), VNC unused, agent on XWayland; 2nd RemoteWM client in ~/remotewm" ;;
        xfce) echo "  serves: RDP=xrdp (new session), VNC=x11vnc (console :0), agent on Xorg :0" ;;
      esac
      echo "  SSH   127.0.0.1:$SSH_PORT  key $SSH_KEY"
      echo "  RDP   127.0.0.1:$RDP_PORT  user $USERNAME  password file $PW_FILE"
      echo "  VNC   127.0.0.1:$VNC_PORT  password file $VNCPW_FILE"
      echo "  agent 127.0.0.1:$AGENT_PORT (remotewm-seamless-agent relay, guest port 5950)"
      [ "$EXTRA_FWDS" = - ] || echo "  extra $EXTRA_FWDS (host:guest)"
      echo "  console VNC 127.0.0.1:$((5900 + VNC_DISPLAY)), QMP $QMP_SOCK"
      [ -f "$DISK" ] && echo "  snapshots: $(qemu-img snapshot -l -U "$DISK" 2>/dev/null | awk 'NR>2{print $2}' | tr '\n' ' ')"
    done
  } >"$out"
  VM=; log "wrote $out"
}

[ $# -ge 1 ] || usage 2
case "$1" in
  ready) cmd_ready; exit 0 ;;
  -h|--help|help) usage 0 ;;
esac
select_vm "$1"; shift
verb="${1:-status}"; [ $# -gt 0 ] && shift
case "$verb" in
  create) cmd_create "$@" ;;
  start) start_vm normal; wait_ssh 300 && log "ssh up" ;;
  stop) stop_vm ;;
  status) cmd_status ;;
  info) cmd_info ;;
  ssh) if [ $# -eq 0 ]; then local_o=(); mapfile -t local_o < <(ssh_opts); exec ssh "${local_o[@]}" -t "$USERNAME@127.0.0.1"; else ssh_run "$@"; fi ;;
  screenshot) [ $# -eq 1 ] || usage 2; is_running || die "not running"; qmp screendump "$1"; log "wrote $1" ;;
  input) is_running || die "not running"; qmp "$@" ;;
  snapshot) [ $# -ge 1 ] || usage 2; snapshot_save "$@" ;;
  revert) [ $# -eq 1 ] || usage 2; snapshot_revert "$1" ;;
  snapshots) qemu-img snapshot -l -U "$DISK" ;;
  access) cmd_access ;;
  session) session_info ;;
  agent) cmd_agent "$@" ;;
  *) usage 2 ;;
esac
