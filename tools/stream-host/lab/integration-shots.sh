#!/usr/bin/env bash
# Screenshots of the RemoteWM native stream (ADR 0013) as a real connection type: remotewm-core enrols a local
# remotewm-companion with scope `stream`, the endpoint's desktop (a private Xvfb with xterms + xclock) is shown by
# remotewm-shell through remotewm-stream-worker, in tiles mode and in Desktop mode. Runs inside the remotewm-stream image:
#
#   REMOTEWM_DEV_IMAGE=remotewm-stream scripts/dev.sh tools/stream-host/lab/integration-shots.sh [BUILD_DIR] [OUT_DIR]
#
# BUILD_DIR defaults to /mnt/data/RemoteWM/build/stream-int, OUT_DIR to /mnt/data/RemoteWM/shots/stream.
# Everything (state, runtime, vault) is throw-away under OUT_DIR/run; the dev vault sealer is used on purpose.
set -euo pipefail
BUILD="${1:-/mnt/data/RemoteWM/build/stream-int}"
OUT="${2:-/mnt/data/RemoteWM/shots/stream}"
BIN="$BUILD/bin"
RUN="$OUT/run"
rm -rf "$RUN"; mkdir -p "$RUN/data" "$RUN/rt" "$RUN/companion-state" "$OUT"
chmod 700 "$RUN/rt"
export REMOTEWM_RUNTIME_DIR="$RUN/rt"
pids=()
cleanup() { for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done; wait 2>/dev/null || true; }
trap cleanup EXIT

# 1. The "remote" desktop (the endpoint): Xvfb :61 with some recognisable content.
Xvfb :61 -screen 0 1280x800x24 -nolisten tcp >/dev/null 2>&1 & pids+=($!)
sleep 1
DISPLAY=:61 xterm -bg '#1e3a5f' -fg white -fa Monospace -fs 11 -geometry 70x18+40+40 -T "remote xterm" \
  -e sh -c 'echo "RemoteWM native stream (ADR 0013)"; echo "this desktop is :61 on the endpoint"; uname -a; exec cat' >/dev/null 2>&1 & pids+=($!)
DISPLAY=:61 xterm -bg '#5f1e1e' -fg white -geometry 50x10+700+420 -T "second xterm" -e top >/dev/null 2>&1 & pids+=($!)
command -v xclock >/dev/null && { DISPLAY=:61 xclock -geometry 160x160+1000+60 -update 1 >/dev/null 2>&1 & pids+=($!); }
command -v xeyes >/dev/null && { DISPLAY=:61 xeyes -geometry 160x100+1000+260 >/dev/null 2>&1 & pids+=($!); }

# 2. Its companion with the stream enabled.
PORT=47911
cat > "$RUN/companion.json" <<EOF
{"name":"stream-endpoint","listen_address":"127.0.0.1","port":$PORT,"stream":{"enabled":true,"display":":61"}}
EOF
"$BIN/remotewm-companion" run --config "$RUN/companion.json" --state-dir "$RUN/companion-state" >"$RUN/companion.log" 2>&1 & pids+=($!)
sleep 1
CODE=$("$BIN/remotewm-companion" enrol-code --scopes health,stream --config "$RUN/companion.json" --state-dir "$RUN/companion-state" \
       | sed -n -E 's/.*valid [0-9]+ s\): ([^ ]+).*/\1/p')

# 3. The controller: remotewm-core + CLI.
"$BIN/remotewm-core" --data-dir "$RUN/data" --vault-sealer insecure-dev-file >"$RUN/core.log" 2>&1 & pids+=($!)
for _ in $(seq 1 50); do "$BIN/remotewm" status >/dev/null 2>&1 && break; sleep 0.1; done
printf '%s\n' "$CODE" | "$BIN/remotewm" companion enrol "127.0.0.1:$PORT" --code-stdin --scopes health,stream --name stream-endpoint
# The profile's own transport (VNC to a port nobody serves) is the fallback; the stream is used first.
"$BIN/remotewm" endpoint add --name streamhost --protocol vnc --host 127.0.0.1 --port 5999 --mode console-mirror --os linux \
  --slot 1 --trust-zone personal --allow-unencrypted --companion stream-endpoint
"$BIN/remotewm" endpoint connect streamhost --wait --timeout 20 || true
sleep 2
"$BIN/remotewm" endpoint show streamhost | tee "$OUT/endpoint-show.txt"

# 4. The controller's display: remotewm-shell in tiles mode, then in Desktop mode.
Xvfb :62 -screen 0 1600x1000x24 -nolisten tcp >/dev/null 2>&1 & pids+=($!)
sleep 1
DISPLAY=:62 QT_QPA_PLATFORM=xcb "$BIN/remotewm-shell" --mode tiles --after-ms 4000 --screenshot "$OUT/stream-tiles.png" >"$RUN/shell-tiles.log" 2>&1 || true
DISPLAY=:62 QT_QPA_PLATFORM=xcb "$BIN/remotewm-shell" --mode desktop --after-ms 4000 --script "cmd desktop.switch.next" --screenshot "$OUT/stream-desktop-mode.png" >"$RUN/shell-desktop.log" 2>&1 || true
DISPLAY=:61 import -window root "$OUT/endpoint-desktop-61.png" 2>/dev/null || true
"$BIN/remotewm" endpoint show streamhost > "$OUT/endpoint-show-after.txt"
ls -la "$OUT"/*.png
