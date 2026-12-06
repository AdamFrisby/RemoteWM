#!/usr/bin/env bash
# ADR 0014 on the Linux test VMs: an isolated remotewm-core (+ offscreen remotewm-shell) in the remotewm-stream image
# (host network), enrolled with a VM's remotewm-companion, showing the VM's console through the RemoteWM stream
# (lock screen, greeter through remotewm-greeter-helper).
#   tests/vm/linux/unlock-client.sh up [VM] [SCOPES]   core + enrol (code from `remotewm-companion enrol-code` over SSH,
#                                                       passed on stdin) + endpoint "<VM>-stream" + connect
#   tests/vm/linux/unlock-client.sh shot NAME 'SCRIPT' [shell args]   offscreen screenshot -> $SHOTS/NAME.png
#   tests/vm/linux/unlock-client.sh shot-stdin NAME [shell args] < steps   (one step per line; e.g. a password typed with
#                                                       `text` read from its 0600 file by `cat`, never on argv)
#   tests/vm/linux/unlock-client.sh remotewm <cli args> | down
# Defaults: VM xfce, companion 127.0.0.1:13460 (guest 47810), stream UDP 47811 (forward the same number both ways),
# scopes health,stream,unlock. State: /mnt/data/RemoteWM/vm/unlock-client-<VM>. Dev vault sealer: no secrets stored.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
BIN="${REMOTEWM_BIN:-/mnt/data/RemoteWM/build/unlock-linux/bin}"
VM="${2:-xfce}"
[ "${1:-}" = up ] || VM="${REMOTEWM_UC_VM:-xfce}"
INST="$VM${REMOTEWM_UC_INSTANCE:+-$REMOTEWM_UC_INSTANCE}"  # REMOTEWM_UC_INSTANCE=b: a second, independent client
STATE="/mnt/data/RemoteWM/vm/unlock-client-$INST"
SHOTS="${REMOTEWM_UC_SHOTS:-/mnt/data/RemoteWM/vm/shots}"
COMPANION="${REMOTEWM_UC_COMPANION:-127.0.0.1:13460}"
CORE="rwm-unlock-core-$INST"
in_ct() {
  docker run --rm -i --network host -u "$(id -u):$(id -g)" -e HOME="$STATE/home" -e REMOTEWM_RUNTIME_DIR="$STATE/run" \
    -e QT_QPA_PLATFORM=offscreen -e LANG=C.UTF-8 -v "$ROOT:$ROOT" -v /mnt/data/RemoteWM:/mnt/data/RemoteWM -w "$ROOT" remotewm-stream "$@"
}
# Inside the core's container once it runs: shared /dev/shm for the frame rings.
in_core() {
  docker exec -i -e QT_QPA_PLATFORM=offscreen -e LANG=C.UTF-8 -w "$ROOT" "$CORE" "$@"
}
remotewm() { if docker ps --format '{{.Names}}' | grep -qx "$CORE"; then in_core "$BIN/remotewm" "$@"; else in_ct "$BIN/remotewm" "$@"; fi; }

case "${1:-}" in
  up)
    scopes="${3:-health,stream,unlock}"
    mkdir -p "$STATE/data" "$STATE/run" "$STATE/home" "$SHOTS"; chmod 700 "$STATE" "$STATE/run"
    if ! docker ps --format '{{.Names}}' | grep -qx "$CORE"; then
      docker run -d --rm --name "$CORE" --network host -u "$(id -u):$(id -g)" -e HOME="$STATE/home" \
        -e REMOTEWM_RUNTIME_DIR="$STATE/run" -e LANG=C.UTF-8 -v "$ROOT:$ROOT" -v /mnt/data/RemoteWM:/mnt/data/RemoteWM remotewm-stream \
        "$BIN/remotewm-core" --data-dir "$STATE/data" --vault-sealer insecure-dev-file >/dev/null
      for _ in $(seq 1 50); do remotewm status >/dev/null 2>&1 && break; sleep 0.2; done
    fi
    remotewm client set-name "unlock-test${REMOTEWM_UC_INSTANCE:+-$REMOTEWM_UC_INSTANCE}" >/dev/null
    if ! remotewm companion list 2>/dev/null | grep -q "$VM-companion"; then
      "$ROOT/scripts/linuxvm.sh" "$VM" ssh "/usr/local/lib/remotewm/remotewm-companion enrol-code --scopes $scopes" </dev/null 2>/dev/null |
        sed -n -E 's/.*[Cc]ode[^:]*: *([0-9a-f-]{8,}).*/\1/p' | head -1 |
        remotewm companion enrol "$COMPANION" --code-stdin --name "$VM-companion" --scopes "$scopes"
    fi
    if ! remotewm endpoint show "$VM-stream" >/dev/null 2>&1; then
      # The VNC profile (x11vnc on the VM) is only the fallback: the companion's `stream` scope selects the stream.
      remotewm endpoint add --name "$VM-stream" --protocol vnc --host 127.0.0.1 --port "${REMOTEWM_UC_VNC_PORT:-15994}" \
        --allow-unencrypted --slot 1 --os linux --color '#2284f2' --companion "$VM-companion" >/dev/null
    fi
    remotewm endpoint connect "$VM-stream" >/dev/null || true
    sleep 4; remotewm endpoint show "$VM-stream" | sed -n '1,30p'
    ;;
  shot) # NAME SCRIPT [extra shell args]
    name=$2; script=$3; shift 3
    in_core "$BIN/remotewm-shell" --mode desktop --size 1920x1080 --screenshot "$SHOTS/$name.png" \
      --after-ms "${REMOTEWM_UC_AFTER_MS:-2500}" --script "$script" "$@" 2>&1 | grep "^STATE" | cut -c1-600 || true
    echo "$SHOTS/$name.png" ;;
  shot-stdin) # NAME [extra shell args]: script steps on stdin, one per line (keeps typed secrets off command lines)
    name=$2; shift 2
    in_core "$BIN/remotewm-shell" --mode desktop --size 1920x1080 --screenshot "$SHOTS/$name.png" \
      --after-ms "${REMOTEWM_UC_AFTER_MS:-2500}" --script - "$@" 2>&1 | grep "^STATE" | cut -c1-600 || true
    echo "$SHOTS/$name.png" ;;
  remotewm) remotewm "${@:2}" ;;
  down) docker stop "$CORE" >/dev/null 2>&1 || true ;;
  *) sed -n '2,11p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
