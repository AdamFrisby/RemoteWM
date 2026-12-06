#!/bin/bash
# Hop attribution for one client (docs/performance/latency.md, "Where the time goes"). Runs INSIDE the lab
# container like lab.sh and reuses its functions:
#   trace.sh <client> <server> <scenario> [samples]       e.g. trace.sh remotewm-tiles vnc key 150
# Records, next to the usual harness samples and probe log:
#   wire.pcap     tcpdump of the client<->server TCP traffic on lo (when the server's update leaves / arrives)
#   strace.*      syscall timestamps of the RemoteWM processes (worker, core, shell) for the IPC/render hops
#   clock.txt     CLOCK_REALTIME - CLOCK_MONOTONIC (pcap and strace stamps are realtime)
# strace slows the traced processes a little (tens of microseconds per traced syscall); the per-hop split
# is what this run is for, the headline numbers come from the untraced matrix.
set -u
C=$1 S=$2 SC=$3 N=${4:-150}
LAB_SOURCE_ONLY=1 . /lab/lab.sh
DIR=$OUT/trace/$C-$S-$SC
mkdir -p "$DIR"
net_profile "${PROFILE:-loopback}" >/dev/null 2>&1
server_up "$S"
client_up "$C" "$S"
tag=$(probe_tag "$S"); [ "$C" = local ] && tag=50
mode=$SC; [ "$SC" = burst ] && mode=key
geom=""; [ "$S" = vnc-agent ] && geom=800x600+100+100
set_probe ":$tag" "$mode" "$geom"
port=$(server_port "$S"); [ "$C" = remotewm-desktop ] && port=5951
python3 -c 'import time; print(time.clock_gettime_ns(time.CLOCK_REALTIME) - time.clock_gettime_ns(time.CLOCK_MONOTONIC))' > "$DIR/clock.txt"
tcpdump -i lo -n -s 200 --time-stamp-precision=nano -w "$DIR/wire.pcap" "tcp port $port" >/dev/null 2>&1 &
TD=$!
ST=()
if [[ $C == remotewm-* ]]; then
  for p in remotewm-vnc-worker remotewm-rdp-worker remotewm-core remotewm-shell; do
    pid=$(pgrep -f "bin/$p" | head -1); [ -n "$pid" ] || continue
    strace -f -ttt -qq -e trace=sendmsg,recvmsg,read,write,readv,writev,recvfrom,sendto -e signal=none \
        -p "$pid" -o "$DIR/strace.$p" 2>/dev/null &
    ST+=($!)
  done
fi
sleep 1
click=(); [[ $C == remotewm-* ]] && click=(--click)
DISPLAY=$CDISP "$LAB_BIN/remotewm-latency-harness" --scenario "$SC" --layout "$RUN/probe-$tag.layout" --out "$DIR/samples.csv" \
    --meta "$DIR/harness.json" --samples "$N" --anim-s 10 "${click[@]}" 2> "$DIR/harness.log"
python3 -c 'import time; print(time.clock_gettime_ns(time.CLOCK_REALTIME) - time.clock_gettime_ns(time.CLOCK_MONOTONIC))' >> "$DIR/clock.txt"
cp "$RUN/probe-$tag.log" "$DIR/probe.log"
kill "${ST[@]}" 2>/dev/null; sleep 0.5; kill $TD; wait $TD 2>/dev/null
client_down; server_down
tc qdisc del dev lo root 2>/dev/null
echo "trace: $DIR"
