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
# The container runs as the caller's uid; give it a passwd/group entry when the image has none (e.g. uid
# 1001 on GitHub runners). Tools such as dbus-daemon refuse to start for a uid they cannot look up.
UID_NOW="$(id -u)"; GID_NOW="$(id -g)"
IMAGE_ID="$(docker image inspect -f '{{.Id}}' "$IMAGE" | tr -d ':' | tail -c 17)"
NSS_DIR="$ROOT/.cache/nss/$IMAGE_ID-$UID_NOW-$GID_NOW"
if [ ! -f "$NSS_DIR/passwd" ]; then
  mkdir -p "$NSS_DIR"
  docker run --rm --entrypoint cat "$IMAGE" /etc/passwd >"$NSS_DIR/passwd.tmp"
  docker run --rm --entrypoint cat "$IMAGE" /etc/group >"$NSS_DIR/group.tmp"
  awk -F: -v u="$UID_NOW" '$3 == u { found = 1 } END { exit !found }' "$NSS_DIR/passwd.tmp" ||
    echo "remotewm-dev:x:$UID_NOW:$GID_NOW:remotewm dev:$ROOT/.cache/home:/bin/bash" >>"$NSS_DIR/passwd.tmp"
  awk -F: -v g="$GID_NOW" '$3 == g { found = 1 } END { exit !found }' "$NSS_DIR/group.tmp" ||
    echo "remotewm-dev:x:$GID_NOW:" >>"$NSS_DIR/group.tmp"
  mv "$NSS_DIR/group.tmp" "$NSS_DIR/group"; mv "$NSS_DIR/passwd.tmp" "$NSS_DIR/passwd"
fi
EXTRA+=(-v "$NSS_DIR/passwd:/etc/passwd:ro" -v "$NSS_DIR/group:/etc/group:ro")
exec docker run --rm "${TTY[@]}" \
  -u "$UID_NOW:$GID_NOW" \
  -e HOME="$ROOT/.cache/home" -e CCACHE_DIR="$ROOT/.cache/ccache" \
  -e QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-offscreen}" \
  -v "$ROOT:$ROOT" "${EXTRA[@]}" -w "${REMOTEWM_WORKDIR:-$ROOT}" \
  ${REMOTEWM_DOCKER_ARGS:-} \
  "$IMAGE" "$@"
