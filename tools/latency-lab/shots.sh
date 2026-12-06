#!/bin/bash
# Pointer screenshots (docs/performance/latency.md): which cursor a client shows over a remote surface.
# Runs INSIDE the lab container like lab.sh:   shots.sh <client> <server> <name>
# The remote root window gets the "hand2" cursor, the probe window its solid green square; the client display
# is captured with the pointer composited in (remotewm-latency-cursorshot), once over each.
set -u
C=$1 S=$2 NAME=$3
LAB_SOURCE_ONLY=1 . /lab/lab.sh
mkdir -p "$OUT/shots"
server_up "$S"
client_up "$C" "$S"
tag=$(probe_tag "$S")
for _ in $(seq 1 50); do [ -n "$tag" ] && break; sleep 0.2; tag=$(probe_tag "$S"); done
geom=600x400+600+300
set_probe ":$tag" key "$geom"
xauth=; [ "$S" = xrdp ] && xauth=/home/rws/.Xauthority
runuser -u rws -- env DISPLAY=":$tag" ${xauth:+XAUTHORITY=$xauth} xsetroot -cursor_name hand2
sleep 2
# find where the remote screen is on the client display (the harness does the same with the magenta frame)
DISPLAY=$CDISP timeout 60 "$LAB_BIN/remotewm-latency-harness" --scenario key --samples 1 --layout "$RUN/probe-$tag.layout" \
    --out "$OUT/shots/$NAME.cal.csv" --meta "$OUT/shots/$NAME.cal.json" $([[ $C == remotewm-* ]] && echo --click) 2>/dev/null
read -r px py sx <<<"$(python3 -c "import json; j=json.load(open('$OUT/shots/$NAME.cal.json')); print(int(j['probe_x']), int(j['probe_y']), j['scale_x'])")"
# probe window is at remote (600,300) size 600x400: px,py are its client coordinates
shot() { # shot <suffix> <client x> <client y>
  DISPLAY=$CDISP xdotool mousemove "$2" "$3"; sleep 1.5
  DISPLAY=$CDISP "$LAB_BIN/remotewm-latency-cursorshot" "$OUT/shots/$NAME-$1.ppm" $(( $2 - 160 )) $(( $3 - 110 )) 320 220 2>>"$OUT/shots/$NAME.log"
  convert "$OUT/shots/$NAME-$1.ppm" -scale 200% "$OUT/shots/$NAME-$1.png" && rm -f "$OUT/shots/$NAME-$1.ppm"
}
shot probe $(( px + 300 )) $(( py + 200 ))
shot root $(( px - 120 )) $(( py + 200 ))
client_down; server_down
echo "shots: $OUT/shots/$NAME-*.png"
