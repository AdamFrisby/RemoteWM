#!/usr/bin/env bash
# Build the Linux controller .deb (packaging/linux) inside the remotewm-dev image (Ubuntu 26.04).
#   scripts/package-deb.sh [build-dir]      default build dir: build/deb (build/ may point at a roomier disk)
# Output: <build-dir>/remotewm_<version>-<release>_<arch>.deb, then a contents / dependency / lintian-style check.
#   REMOTEWM_DEB_RELEASE=2 scripts/package-deb.sh      Debian revision (default 1)
#   REMOTEWM_DEB_JOBS=8                                 parallel build jobs (default 8)
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$(realpath -m "${1:-$ROOT/build/deb}")"  # absolute: it is also the container's working directory
JOBS="${REMOTEWM_DEB_JOBS:-8}"
# Compile in remotewm-dev; package and check in remotewm-deb (remotewm-dev + file, desktop-file-utils, appstream).
if ! docker image inspect remotewm-deb >/dev/null 2>&1 || [ "${REMOTEWM_DEB_REBUILD_IMAGE:-0}" = 1 ]; then
  docker build -q -t remotewm-deb -f "$ROOT/docker/deb.Dockerfile" "$ROOT/docker" >/dev/null
fi
# The controller and what it links; no endpoint hosts or developer tools.
MODULES="libs/base;libs/domain;libs/frame;schemas/proto;libs/ipc;libs/layout;libs/input;libs/desktop;libs/storage;libs/vault;libs/network;libs/wol;libs/clipboard;libs/audio;libs/projection;libs/transfer;libs/seamless;libs/session;libs/telemetry;libs/platform;libs/render;libs/stream;workers/vnc;workers/rdp;workers/stream;apps/core;apps/cli;apps/companion;apps/shell;packaging/linux"
"$ROOT/scripts/dev.sh" cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DREMOTEWM_WERROR=ON -DCMAKE_INSTALL_PREFIX=/usr -DREMOTEWM_MODULES="$MODULES" \
  -DREMOTEWM_SHELL_WAYLAND=ON -DCMAKE_SKIP_INSTALL_ALL_DEPENDENCY=ON -DREMOTEWM_DEB_RELEASE="${REMOTEWM_DEB_RELEASE:-1}" \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache
# Only what the package installs (the test targets stay configured, unbuilt).
TARGETS=(remotewm-core remotewm-shell remotewm remotewm-rdp-worker remotewm-vnc-worker)
"$ROOT/scripts/dev.sh" cmake --build "$BUILD" -j "$JOBS" --target "${TARGETS[@]}"
rm -f "$BUILD"/remotewm_*.deb
REMOTEWM_DEV_IMAGE=remotewm-deb REMOTEWM_WORKDIR="$BUILD" "$ROOT/scripts/dev.sh" cpack -G DEB --config "$BUILD/CPackConfig.cmake" -B "$BUILD"
DEB="$(ls -t "$BUILD"/remotewm_*.deb | head -1)"
REMOTEWM_DEV_IMAGE=remotewm-deb "$ROOT/scripts/dev.sh" "$ROOT/packaging/linux/check-deb.sh" "$DEB"
echo "$DEB"
