#!/usr/bin/env bash
# ADR 0015 on the KDE VM: KDE Plasma 6 (Wayland) as a tier-1 endpoint, end to end.
#   tests/vm/linux/kde-tier1.sh deploy      copy remotewm-wayland-agent, remotewm-companion, remotewm-stream-host (+ the
#                                            protocol / LGPL FFmpeg libraries) to ~/.local/lib/remotewm-kde in the VM, run
#                                            `remotewm-wayland-agent install` (desktop files + user unit), configure and
#                                            (re)start the companion (user unit, linger), add the QMP port forwards
#   tests/vm/linux/kde-tier1.sh up [SCOPES]  isolated remotewm-core on the host (remotewm-stream image, host network),
#                                            enrolled with the VM's companion (code over SSH, on stdin), endpoint "kde"
#   tests/vm/linux/kde-tier1.sh shot NAME 'SCRIPT' [shell args]  offscreen remotewm-shell (desktop mode) -> $SHOTS/NAME.png
#   tests/vm/linux/kde-tier1.sh shot-stdin NAME [shell args] < steps   (secrets typed with `text` stay off argv)
#   tests/vm/linux/kde-tier1.sh remotewm <cli args> | down
# Ports (127.0.0.1 on the host): companion 13461 -> guest 47810, stream UDP 47812 (same number on both sides).
# Second client: REMOTEWM_KT_INSTANCE=b (own core, own enrolment, own name/colour).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
BIN="${REMOTEWM_BIN:-/mnt/data/RemoteWM/build/kde-stream/bin}"
FFMPEG_LIB="${REMOTEWM_FFMPEG_LIB:-/mnt/data/RemoteWM/stream/ffmpeg-lgpl/lib}"
INST="kde${REMOTEWM_KT_INSTANCE:+-$REMOTEWM_KT_INSTANCE}"
STATE="/mnt/data/RemoteWM/vm/kde-tier1-$INST"
SHOTS="${REMOTEWM_KT_SHOTS:-/mnt/data/RemoteWM/vm/shots}"
COMPANION_PORT=13461
STREAM_PORT=47812
CORE="rwm-kde-core-$INST"
VMDIR=/mnt/data/RemoteWM/vm/linux-kde
vm() { "$ROOT/scripts/linuxvm.sh" kde ssh "$@"; }
vmcp() { # local files... -> guest dir (last argument)
  local dest="${*: -1}" files=("${@:1:$#-1}")
  scp -q -i /mnt/data/RemoteWM/vm/secrets/linux-kde_ed25519 -P 12223 -o IdentitiesOnly=yes -o BatchMode=yes \
    -o UserKnownHostsFile="$VMDIR/known_hosts" -o LogLevel=ERROR "${files[@]}" "rws@127.0.0.1:$dest"
}
qmp() { python3 -I "$ROOT/tests/vm/linux/qmp.py" "$VMDIR/run/qmp.sock" "$@"; }
in_ct() {
  docker run --rm -i --network host -u "$(id -u):$(id -g)" -e HOME="$STATE/home" -e REMOTEWM_RUNTIME_DIR="$STATE/run" \
    -e QT_QPA_PLATFORM=offscreen -e LANG=C.UTF-8 -v "$ROOT:$ROOT" -v /mnt/data/RemoteWM:/mnt/data/RemoteWM -w "$ROOT" remotewm-stream "$@"
}
in_core() { docker exec -i -e QT_QPA_PLATFORM=offscreen -e LANG=C.UTF-8 -w "$ROOT" "$CORE" "$@"; }
remotewm() { if docker ps --format '{{.Names}}' | grep -qx "$CORE"; then in_core "$BIN/remotewm" "$@"; else in_ct "$BIN/remotewm" "$@"; fi; }

case "${1:-}" in
  deploy)
    D=.local/lib/remotewm-kde
    vm "mkdir -p $D/bin $D/lib; systemctl --user stop remotewm-wayland-agent remotewm-companion 2>/dev/null; true"
    vmcp "$BIN/remotewm-wayland-agent" "$BIN/remotewm-companion" "$BIN/remotewm-stream-host" "$D/bin/"
    vmcp "$BIN/../lib/libremotewm-kwin-protocols.so" "$FFMPEG_LIB"/libavcodec.so.62 "$FFMPEG_LIB"/libavutil.so.60 \
      "$FFMPEG_LIB"/libswresample.so.6 "$D/lib/"
    vm "set -e; cd $D/bin; ./remotewm-wayland-agent install --no-start >/dev/null
      mkdir -p ~/.config/remotewm-companion
      cat > ~/.config/remotewm-companion/config.json <<EOF
{ \"name\": \"rws-kde\", \"listen_address\": \"0.0.0.0\", \"port\": 47810, \"allowed_endpoints\": [],
  \"seamless\": { \"agent_unix_socket\": \"/run/user/\$(id -u)/remotewm-seamless.sock\" },
  \"stream\": { \"enabled\": true, \"display\": \"wayland\", \"udp_port\": $STREAM_PORT, \"codec\": \"tiles-zstd\",
              \"max_sessions\": 2, \"host_path\": \"\$HOME/$D/bin/remotewm-stream-host\" } }
EOF
      cat > ~/.config/systemd/user/remotewm-companion.service <<EOF
[Unit]
Description=RemoteWM endpoint companion (KDE VM test install)
After=network-online.target
[Service]
Type=exec
ExecStart=\$HOME/$D/bin/remotewm-companion run
Environment=LD_LIBRARY_PATH=\$HOME/$D/lib
Restart=on-failure
RestartSec=5
NoNewPrivileges=yes
UMask=0077
[Install]
WantedBy=default.target
EOF
      loginctl enable-linger \$(id -un); systemctl --user daemon-reload
      systemctl --user enable --now remotewm-companion remotewm-wayland-agent >/dev/null 2>&1
      systemctl --user restart remotewm-companion remotewm-wayland-agent
      sleep 2; systemctl --user is-active remotewm-companion remotewm-wayland-agent"
    qmp hmp "hostfwd_add tcp:127.0.0.1:$COMPANION_PORT-:47810" >/dev/null 2>&1 || true
    qmp hmp "hostfwd_add udp:127.0.0.1:$STREAM_PORT-:$STREAM_PORT" >/dev/null 2>&1 || true
    ;;
  up)
    scopes="${2:-health,seamless,stream,unlock}"
    mkdir -p "$STATE/data" "$STATE/run" "$STATE/home" "$SHOTS"; chmod 700 "$STATE" "$STATE/run"
    if ! docker ps --format '{{.Names}}' | grep -qx "$CORE"; then
      docker run -d --rm --name "$CORE" --network host -u "$(id -u):$(id -g)" -e HOME="$STATE/home" \
        -e REMOTEWM_RUNTIME_DIR="$STATE/run" -e LANG=C.UTF-8 -v "$ROOT:$ROOT" -v /mnt/data/RemoteWM:/mnt/data/RemoteWM remotewm-stream \
        "$BIN/remotewm-core" --data-dir "$STATE/data" --vault-sealer insecure-dev-file >/dev/null
      for _ in $(seq 1 50); do remotewm status >/dev/null 2>&1 && break; sleep 0.2; done
    fi
    remotewm client set-name "${REMOTEWM_KT_NAME:-host-kde}" >/dev/null
    remotewm client set-color "${REMOTEWM_KT_COLOR:-#4fb3ff}" >/dev/null
    if ! remotewm companion list 2>/dev/null | grep -q "kde-companion"; then
      vm "~/.local/lib/remotewm-kde/bin/remotewm-companion enrol-code --scopes $scopes" </dev/null 2>/dev/null |
        sed -n -E 's/.*[Cc]ode[^:]*: *([0-9a-f-]{8,}).*/\1/p' | head -1 |
        remotewm companion enrol "127.0.0.1:$COMPANION_PORT" --code-stdin --name kde-companion --scopes "$scopes"
    fi
    if ! remotewm endpoint show kde >/dev/null 2>&1; then
      # The VNC profile (Krfb in the VM) is only the fallback; the companion's scopes select agent + stream.
      remotewm endpoint add --name kde --protocol vnc --host 127.0.0.1 --port 15992 --allow-unencrypted --slot 1 \
        --os linux --color '#1d99f3' --companion kde-companion >/dev/null
    fi
    remotewm endpoint connect kde >/dev/null || true
    sleep 4; remotewm endpoint show kde | sed -n '1,40p'
    ;;
  shot) # NAME SCRIPT [extra shell args]
    name=$2; script=$3; shift 3
    in_core "$BIN/remotewm-shell" --mode desktop --size 1920x1080 --screenshot "$SHOTS/$name.png" \
      --after-ms "${REMOTEWM_KT_AFTER_MS:-2500}" --script "$script" "$@" 2>&1 | grep "^STATE" | cut -c1-60000 || true
    echo "$SHOTS/$name.png" ;;
  shot-stdin) # NAME [extra shell args]
    name=$2; shift 2
    in_core "$BIN/remotewm-shell" --mode desktop --size 1920x1080 --screenshot "$SHOTS/$name.png" \
      --after-ms "${REMOTEWM_KT_AFTER_MS:-2500}" --script - "$@" 2>&1 | grep "^STATE" | cut -c1-60000 || true
    echo "$SHOTS/$name.png" ;;
  remotewm) remotewm "${@:2}" ;;
  down) docker stop "$CORE" >/dev/null 2>&1 || true ;;
  *) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
