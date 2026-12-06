#!/usr/bin/env bash
# Latency lab: reproduce the input-to-photon latency matrix of docs/performance/latency.md with one command.
#
#   scripts/latency.sh                 build (lab image, RemoteWM binaries from HEAD, probe/harness), clock check,
#                                      full matrix, analysis -> /mnt/data/RemoteWM/latency/<date>/
#   scripts/latency.sh quick           LAN + loopback, VNC + xrdp, 200 samples (smoke run, ~20 min)
#   scripts/latency.sh analyze <dir>   re-run the analysis (CSV, JSON, PNG charts) of a result directory
#   scripts/latency.sh clock           only the host<->container CLOCK_MONOTONIC check
#   scripts/latency.sh budget          CI latency budget: loopback+LAN, VNC/xrdp/agent, key/motion/anim, checked
#                                      against tools/latency-lab/budget.json (exit 1 over budget, 2 inconclusive)
# Matrix selection (environment, passed through): PROFILES SERVERS CLIENTS SCENARIOS SAMPLES ANIM_S REPEAT
# CELLS_FILTER (regex on profile/server/client/scenario). REMOTEWM_LATENCY_BIN=<dir with remotewm-core, remotewm-shell, ...>
# measures an existing build instead of building HEAD.
#
# Everything runs in ONE container (remotewm-latency-lab, its own network namespace, NET_ADMIN for tc netem on its
# own `lo` only). It never touches the shared test endpoints, the demo or other containers.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DATA=/mnt/data/RemoteWM
LABSRC="$ROOT/tools/latency-lab"
BUILD="$DATA/build/latency"                 # RemoteWM build tree (real path, never via the build/ symlink)
SRC="$DATA/build/latency-src"               # clean snapshot of HEAD that is measured
LABBIN="$BUILD/lab"
# REMOTEWM_LATENCY_BASE=remotewm-stream builds the lab image on the remotewm-stream image (ngtcp2, OpenH264, libva: needed by
# remotewm-stream-worker for SERVERS=stream); then use an REMOTEWM_LATENCY_BIN build from that image, e.g.
#   REMOTEWM_LATENCY_BASE=remotewm-stream REMOTEWM_LATENCY_BIN=/mnt/data/RemoteWM/build/stream-int/bin SERVERS="vnc xrdp stream" ...
BASE_IMAGE="${REMOTEWM_LATENCY_BASE:-remotewm-dev}"
IMAGE="${REMOTEWM_LATENCY_IMAGE:-remotewm-latency-lab$([ "$BASE_IMAGE" = remotewm-dev ] || echo "-$BASE_IMAGE")}"
FFMPEG_PREFIX=/mnt/data/RemoteWM/stream/ffmpeg-lgpl   # the LGPL-only FFmpeg remotewm-stream-worker links (RUNPATH)
NAME="remotewm-latency-lab-$$"
CMD="${1:-run}"

build_all() {
  docker build -q -t "$IMAGE" --build-arg BASE="$BASE_IMAGE" -f "$LABSRC/Dockerfile" "$LABSRC" >/dev/null
  mkdir -p "$LABBIN"
  "$ROOT/scripts/dev.sh" bash -c "cd '$LABSRC' && \
      gcc -O2 -Wall -Wextra -o '$LABBIN/remotewm-latency-probe' probe.c -lX11 -lXext && \
      gcc -O2 -Wall -Wextra -o '$LABBIN/remotewm-latency-harness' harness.c -lX11 -lXext -lXtst -lXdamage -lXfixes -lm && \
      gcc -O2 -Wall -Wextra -o '$LABBIN/remotewm-latency-clockcheck' clockcheck.c && \
      gcc -O2 -Wall -Wextra -o '$LABBIN/remotewm-latency-cursorshot' cursorshot.c -lX11 -lXfixes"
  if [ -z "${REMOTEWM_LATENCY_BIN:-}" ]; then
    rm -rf "$SRC"; mkdir -p "$SRC"
    git -C "$ROOT" archive HEAD | tar -x -C "$SRC"
    git -C "$ROOT" rev-parse HEAD > "$SRC/.remotewm-commit"
    "$ROOT/scripts/dev.sh" bash -c "cmake -S '$SRC' -B '$BUILD' -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_CXX_COMPILER_LAUNCHER=ccache >/dev/null && nice cmake --build '$BUILD' -j\${REMOTEWM_LATENCY_JOBS:-12} \
        --target remotewm-core remotewm-shell remotewm-vnc-worker remotewm-rdp-worker remotewm remotewm-seamless-agent" | tail -n 2
  fi
}

remotewm_bin() { echo "${REMOTEWM_LATENCY_BIN:-$BUILD/bin}"; }

clock_check() { # $1 = output dir
  local out=$1 sock="$1/clock.sock"
  docker run -d --rm --name "$NAME-clock" -u "$(id -u):$(id -g)" -v "$LABBIN:$LABBIN:ro" -v "$out:$out" \
      "$IMAGE" "$LABBIN/remotewm-latency-clockcheck" serve "$sock" >/dev/null
  for _ in $(seq 1 50); do [ -S "$sock" ] && break; sleep 0.1; done
  local res rc=0
  res=$("$LABBIN/remotewm-latency-clockcheck" probe "$sock" 5000) || rc=$?
  docker rm -f "$NAME-clock" >/dev/null 2>&1 || true
  local tns; tns=$(docker run --rm "$IMAGE" sh -c 'cat /proc/self/timens_offsets 2>/dev/null || echo none')
  printf '{"host_vs_container":%s,"container_timens_offsets":"%s"}\n' "$res" "$(echo "$tns" | tr '\n' ';')" \
      | tee "$out/clock.json"
  return $rc
}

run_lab() { # $1 = output dir
  local out=$1
  local env=() mounts=()
  [ -d "$FFMPEG_PREFIX" ] && mounts+=(-v "$FFMPEG_PREFIX:$FFMPEG_PREFIX:ro")
  for v in STREAM_MAX_FPS PROFILES SERVERS CLIENTS SCENARIOS SAMPLES ANIM_S REPEAT CELLS_FILTER CLIENT_SETTLE_S REMOTEWM_SHELL_ARGS REMOTEWM_SHELL_ENV REMOTEWM_CORE_ENV; do
    [ -n "${!v:-}" ] && env+=(-e "$v=${!v}")
  done
  docker run --rm --name "$NAME" --init --cap-add NET_ADMIN --cap-add SYS_PTRACE --shm-size 2g \
      -v "$LABSRC:/lab:ro" -v "$LABBIN:$LABBIN:ro" -v "$(remotewm_bin):$(remotewm_bin):ro" -v "$out:/out" \
      "${mounts[@]}" -e LAB_BIN="$LABBIN" -e REMOTEWM_BIN="$(remotewm_bin)" -e OUT=/out "${env[@]}" \
      "$IMAGE" bash /lab/lab.sh
  docker run --rm -v "$out:/out" "$IMAGE" chown -R "$(id -u):$(id -g)" /out
}

analyze() { # $1 = output dir
  docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp -v "$LABSRC:/lab:ro" -v "$1:/out" "$IMAGE" \
      python3 /lab/analyze.py /out
}

case "$CMD" in
  run|quick)
    OUT="$DATA/latency/$(date +%Y-%m-%d_%H%M)"; mkdir -p "$OUT"
    if [ "$CMD" = quick ]; then
      export PROFILES="${PROFILES:-lan loopback}" SERVERS="${SERVERS:-vnc xrdp}" SAMPLES="${SAMPLES:-200}"
    fi
    build_all
    { git -C "$ROOT" rev-parse HEAD; cat "$SRC/.remotewm-commit" 2>/dev/null || true; } > "$OUT/commits.txt"
    clock_check "$OUT" || echo "WARNING: clock check failed, see $OUT/clock.json" >&2
    run_lab "$OUT"
    analyze "$OUT"
    echo "results: $OUT" ;;
  budget)  # CI latency budget (tools/latency-lab/budget.json): exit 0 ok, 1 over budget, 2 inconclusive (load)
    OUT="$DATA/latency/budget-$(date +%Y-%m-%d_%H%M)"; mkdir -p "$OUT"
    export PROFILES="${PROFILES:-loopback lan}" SERVERS="${SERVERS:-vnc xrdp vnc-agent}" \
           CLIENTS="${CLIENTS:-vncviewer xfreerdp remotewm-tiles remotewm-desktop}" SCENARIOS="${SCENARIOS:-key motion anim}" \
           SAMPLES="${SAMPLES:-300}" ANIM_S="${ANIM_S:-10}"
    build_all
    run_lab "$OUT"
    analyze "$OUT"
    docker run --rm -u "$(id -u):$(id -g)" -v "$LABSRC:/lab:ro" -v "$OUT:/out" "$IMAGE" python3 /lab/budget.py /out /lab/budget.json \
        | tee "$OUT/budget.txt"
    exit "${PIPESTATUS[0]}" ;;
  analyze) analyze "${2:?result dir}" ;;
  clock) OUT="${2:-$DATA/latency/clock-$(date +%Y%m%d-%H%M%S)}"; mkdir -p "$OUT"; build_all; clock_check "$OUT" ;;
  lab) OUT="${2:?result dir}"; mkdir -p "$OUT"; run_lab "$OUT" ;;   # no build: reuse binaries
  *) echo "usage: $0 [run|quick|budget|analyze <dir>|clock [dir]|lab <dir>]" >&2; exit 2 ;;
esac
