#!/usr/bin/env bash
# Native x64 Windows developer build. Run from an MSYS2 CLANG64 shell.
set -euo pipefail
if [[ ${MSYSTEM:-} != CLANG64 ]]; then
  echo "Open an MSYS2 CLANG64 shell first." >&2
  exit 1
fi
cd "$(dirname "$0")/.."
build=build/windows-native
case ${1:-build} in
  deps)
    pacman -S --needed mingw-w64-clang-x86_64-{clang,cmake,ninja,pkgconf,qt6-base,qt6-declarative,protobuf,nlohmann-json,libsodium,openssl,sqlite,zlib,gtest,lz4,zstd,freerdp}
    ;;
  build)
    modules=(
      libs/base libs/domain libs/frame schemas/proto libs/ipc libs/layout libs/input
      libs/desktop libs/storage libs/vault libs/network libs/wol libs/clipboard
      libs/audio libs/projection libs/transfer libs/seamless libs/session libs/render
      libs/stream workers/vnc workers/rdp workers/stream apps/core apps/cli
      apps/companion apps/shell
    )
    cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_FIND_PACKAGE_PREFER_CONFIG=ON \
      "-DREMOTEWM_MODULES=$(IFS=';'; echo "${modules[*]}")"
    cmake --build "$build" --parallel "${JOBS:-4}" --target remotewm-core remotewm-shell \
      remotewm remotewm-vnc-worker remotewm-rdp-worker remotewm-stream-worker
    ;;
  test)
    cmake --build "$build" --parallel "${JOBS:-4}" --target remotewm_base_tests remotewm_cli_tests \
      remotewm_ipc_tests remotewm_identity_tests
    ctest --test-dir "$build" --output-on-failure --no-tests=error -R '^remotewm_(base|cli|ipc|identity)_tests$'
    ;;
  run)
    if ! "$build/bin/remotewm.exe" status >/dev/null 2>&1; then
      "$build/bin/remotewm-core.exe" &
    fi
    exec "$build/bin/remotewm-shell.exe" "${@:2}"
    ;;
  *) echo "Usage: bash scripts/windows-native.sh [deps|build|test|run]" >&2; exit 2 ;;
esac
