#!/usr/bin/env bash
# Stream-prototype latency lab: two containers on a private docker network (own names/ports; nothing shared).
#   lab.sh up [WxH]          start remotewm-stream-sender (X + VNC + RDP shadow + probe) and remotewm-stream-client
#   lab.sh host <args...>    (re)start remotewm-stream-host in the sender with these arguments
#   lab.sh netem <profile>   loopback | lan | wifi-good | wifi-bad   (applied to both containers' egress)
#   lab.sh bench <args...>   run remotewm-stream-bench in the client container
#   lab.sh down
set -euo pipefail
NET=remotewm-stream-lab
SND=remotewm-stream-sender
CLI=remotewm-stream-client
IMG=remotewm-stream
ROOT=/home/adam/Projects/RemoteWM
DATA=/mnt/data/RemoteWM
RENDER_GID=$(getent group render | cut -d: -f3)
common=(-u "$(id -u):$(id -g)" --group-add "$RENDER_GID" --device /dev/dri --cap-add NET_ADMIN --shm-size 512m
        -v "$ROOT:$ROOT:ro" -v "$DATA/build/stream:$DATA/build/stream:ro" -v "$DATA/stream:$DATA/stream" --network "$NET"
        -e HOME="$DATA/stream/lab/home" --init)
case "${1:-}" in
  up)
    GEOM="${2:-1920x1080}"
    mkdir -p "$DATA/stream/lab/home" "$DATA/stream/results"
    docker network inspect "$NET" >/dev/null 2>&1 || docker network create "$NET" >/dev/null
    docker rm -f "$SND" "$CLI" >/dev/null 2>&1 || true
    docker run -d --name "$SND" --hostname sender "${common[@]}" "$IMG" "$ROOT/tools/stream-host/lab/sender.sh" "$GEOM" >/dev/null
    docker run -d --name "$CLI" --hostname client --pid "container:$SND" "${common[@]}" "$IMG" sleep infinity >/dev/null
    sleep 3
    docker logs "$SND" 2>&1 | tail -2 ;;
  host)
    shift
    docker exec "$SND" pkill -f remotewm-stream-host >/dev/null 2>&1 || true
    sleep 0.3
    docker exec -d "$SND" bash -c "exec $DATA/build/stream/bin/remotewm-stream-host --display :1 $* >$DATA/stream/lab/home/host.log 2>&1"
    sleep 1
    docker exec "$SND" tail -3 "$DATA/stream/lab/home/host.log" ;;
  netem)
    p="${2:-loopback}"
    for c in "$SND" "$CLI"; do
      docker exec -u 0 "$c" tc qdisc del dev eth0 root >/dev/null 2>&1 || true
      case "$p" in
        loopback) ;;
        # Same parameters as tools/latency-lab (docs/performance/latency.md), applied to each container's egress, so
        # the delay is one-way per direction exactly as on the latency lab's lo.
        lan)       docker exec -u 0 "$c" tc qdisc add dev eth0 root netem delay 0.2ms 0.05ms distribution normal rate 1gbit limit 10000 ;;
        wifi-good) docker exec -u 0 "$c" tc qdisc add dev eth0 root netem delay 1.5ms 1ms distribution normal loss 0.1% rate 300mbit limit 10000 ;;
        wifi-bad)  docker exec -u 0 "$c" tc qdisc add dev eth0 root netem delay 5ms 4ms distribution normal loss 1% rate 50mbit limit 10000 ;;
        *) echo "unknown profile $p" >&2; exit 2 ;;
      esac
    done
    echo "netem: $p" ;;
  bench)
    shift
    docker exec "$CLI" "$DATA/build/stream/bin/remotewm-stream-bench" "$@" ;;
  pid)
    docker exec "$SND" pgrep -o -f "$2" ;;
  down)
    docker rm -f "$SND" "$CLI" >/dev/null 2>&1 || true
    docker network rm "$NET" >/dev/null 2>&1 || true ;;
  *) sed -n 2,8p "$0"; exit 2 ;;
esac
