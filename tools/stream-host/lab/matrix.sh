#!/usr/bin/env bash
# Runs the comparison matrix: stream (transports x codecs), VNC (Xvnc via remotewm-vnc-worker), RDP (freerdp-shadow via
# remotewm-rdp-worker) per netem profile. Results: $OUT/results.jsonl (+ per-cell stream timing logs).
#   matrix.sh [OUT] ; env PROFILES, CELLS, SAMPLES, GEOM
set -uo pipefail
cd "$(dirname "$0")"
OUT="${1:-/mnt/data/RemoteWM/stream/results/$(date +%Y%m%d-%H%M)}"
PROFILES="${PROFILES:-lan loopback wifi-good wifi-bad}"
SAMPLES="${SAMPLES:-60}"
GEOM="${GEOM:-1920x1080}"
K=/mnt/data/RemoteWM/stream/keys
B=/mnt/data/RemoteWM/build/stream/bin
mkdir -p "$OUT"
QUIC_HOST="--transport quic --cert $K/host.crt --key $K/host.key --peer-fingerprint $(cat $K/client.fp)"
QUIC_CLI="--pin $(cat $K/host.fp) --opt stream.transport=quic --opt stream.cert=$K/client.crt --opt stream.key=$K/client.key"
pace() { case "$1" in loopback) echo 4000;; lan) echo 900;; wifi-good) echo 280;; wifi-bad) echo 45;; esac; }
# name | host args | bench args
CELLS_DEFAULT=(
  "udp-tiles-lz4|--transport udp --psk-file $K/psk --codec tiles-lz4|--secret-file $K/psk --opt stream.codec=tiles-lz4"
  "udp-tiles-zstd|--transport udp --psk-file $K/psk --codec tiles-zstd|--secret-file $K/psk --opt stream.codec=tiles-zstd"
  "udp-h264-vaapi|--transport udp --psk-file $K/psk --codec h264 --bitrate-kbps 60000 --vbv-frames 2|--secret-file $K/psk --opt stream.codec=h264"
  "udp-h264-openh264|--transport udp --psk-file $K/psk --codec h264 --sw --bitrate-kbps 30000|--secret-file $K/psk --opt stream.codec=h264 --opt stream.hw_decode=false"
  "quic-tiles-zstd|$QUIC_HOST --codec tiles-zstd|$QUIC_CLI --opt stream.codec=tiles-zstd"
  "quic-h264-vaapi|$QUIC_HOST --codec h264 --bitrate-kbps 60000 --vbv-frames 2|$QUIC_CLI --opt stream.codec=h264"
  "quic-bbr-tiles-zstd|$QUIC_HOST --cc bbr --codec tiles-zstd|$QUIC_CLI --opt stream.cc=bbr --opt stream.codec=tiles-zstd"
  "quic-streams-tiles-zstd|$QUIC_HOST --video-streams --codec tiles-zstd|$QUIC_CLI --opt stream.video_streams=true --opt stream.codec=tiles-zstd"
  "vnc|-|--worker $B/remotewm-vnc-worker --port 5901 --secret-file $K/lab-password --allow-unencrypted"
  "rdp|-|--worker $B/remotewm-rdp-worker --port 3389 --username rws --secret-file $K/lab-password"
)
if [ -n "${CELLS:-}" ]; then
  sel=(); for c in "${CELLS_DEFAULT[@]}"; do for want in $CELLS; do [ "${c%%|*}" = "$want" ] && sel+=("$c"); done; done
else sel=("${CELLS_DEFAULT[@]}"); fi
./lab.sh up "$GEOM" >/dev/null
for prof in $PROFILES; do
  ./lab.sh netem "$prof" >/dev/null
  for cell in "${sel[@]}"; do
    IFS='|' read -r name hostargs benchargs <<<"$cell"
    port=47700; worker=""
    watch=()
    if [ "$hostargs" != "-" ]; then
      extra=""; [[ $hostargs == *"--transport udp"* ]] && extra="--pace-mbps $(pace "$prof")"
      ./lab.sh host --listen 0.0.0.0:47700 $hostargs $extra >/dev/null
      sleep 0.5
      worker="--worker $B/remotewm-stream-worker --port 47700 --opt stream.timing_log=$OUT/timing-$name-$prof.jsonl"
      watch=(--watch "sender=$(./lab.sh pid remotewm-stream-host)")
    else
      docker exec remotewm-stream-sender pkill -f remotewm-stream-host >/dev/null 2>&1 || true
      case $name in rdp) watch=(--watch "sender=$(./lab.sh pid freerdp-shadow)");; esac
    fi
    watch+=(--watch "xvnc=$(./lab.sh pid Xvnc)")   # the X server (VNC: also the encoder)
    load=$(cut -d' ' -f1 /proc/loadavg)
    echo "== $prof $name (load $load)"
    timeout 300 ./lab.sh bench --host sender $worker $benchargs --samples "$SAMPLES" --label "$name|$prof|$GEOM|load=$load" \
        --out "$OUT/results.jsonl" "${watch[@]}" 2>"$OUT/bench-$name-$prof.log" | cut -c1-160
  done
done
./lab.sh netem loopback >/dev/null
echo "results in $OUT"
