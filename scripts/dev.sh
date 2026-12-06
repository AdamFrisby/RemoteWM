#!/usr/bin/env bash
# Run a command inside the remotewm-dev toolchain container with the repo mounted at
# the SAME absolute path as on the host (so build trees work in both places).
#   scripts/dev.sh <command...>            e.g. scripts/dev.sh cmake --build build/dev
#   REMOTEWM_DOCKER_ARGS="--network host" scripts/dev.sh ...
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${REMOTEWM_DEV_IMAGE:-remotewm-dev}"
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  if [ "${REMOTEWM_DEV_BUILD_IMAGE:-0}" = 1 ]; then
    docker build -t "$IMAGE" -f "$ROOT/docker/dev.Dockerfile" "$ROOT/docker"
  else
    echo "remotewm-dev image not present yet; waiting (set REMOTEWM_DEV_BUILD_IMAGE=1 to build it here)..." >&2
    for _ in $(seq 1 180); do docker image inspect "$IMAGE" >/dev/null 2>&1 && break; sleep 5; done
    docker image inspect "$IMAGE" >/dev/null 2>&1 || { echo "image still missing" >&2; exit 97; }
  fi
fi
mkdir -p "$ROOT/.cache/ccache" "$ROOT/.cache/home"
TTY=(); [ -t 0 ] && TTY=(-it)
# build/ may be a symlink to a roomier filesystem (e.g. tmpfs); mount its target at the same path.
EXTRA=()
if [ -L "$ROOT/build" ]; then
  BUILD_TARGET="$(readlink -f "$ROOT/build")"; mkdir -p "$BUILD_TARGET"
  EXTRA+=(-v "$BUILD_TARGET:$BUILD_TARGET")
fi
exec docker run --rm "${TTY[@]}" \
  -u "$(id -u):$(id -g)" \
  -e HOME="$ROOT/.cache/home" -e CCACHE_DIR="$ROOT/.cache/ccache" \
  -e QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-offscreen}" \
  -v "$ROOT:$ROOT" "${EXTRA[@]}" -w "${REMOTEWM_WORKDIR:-$ROOT}" \
  ${REMOTEWM_DOCKER_ARGS:-} \
  "$IMAGE" "$@"
