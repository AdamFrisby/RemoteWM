#!/usr/bin/env bash
# Build remotewm-host for macOS ON A MAC (nothing here runs on the Linux dev host).
#
#   hosts/remotewm-host/macos/build.sh [BUILD_DIR] [RelWithDebInfo|Debug|Release]
#
# Needs Xcode (or the Command Line Tools) and Homebrew: brew install cmake ninja protobuf openssl@3 googletest
# Produces BUILD_DIR/bin/remotewm-host.app (signed with $REMOTEWM_MAC_SIGN_IDENTITY, default "-" = ad-hoc), remotewm_host_tests,
# remotewm_host_mac_tests and remotewm-host-probe. Used by .github/workflows/macos-host.yml and VERIFY.md.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
BUILD="${1:-$ROOT/build/mac-host}"
TYPE="${2:-RelWithDebInfo}"
if [ "$(uname -s)" != Darwin ]; then
  echo "build.sh: macOS only (on Linux the portable part builds with the normal tree: target remotewm_host_mac_tests)" >&2
  exit 2
fi
command -v brew >/dev/null || { echo "build.sh: Homebrew is required (https://brew.sh)" >&2; exit 2; }
SHIM="$ROOT/hosts/remotewm-host/macos/ci"
case "$ROOT" in *" "*) echo "build.sh: the checkout path must not contain spaces (compiler flags)" >&2; exit 2 ;; esac
cmake -S "$ROOT" -B "$BUILD" -G Ninja \
  -DCMAKE_BUILD_TYPE="$TYPE" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0 \
  -DREMOTEWM_MODULES="libs/base;libs/seamless;libs/wol;libs/projection;apps/companion;hosts" \
  -DCMAKE_PREFIX_PATH="$(brew --prefix)" \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" \
  -DCMAKE_CXX_FLAGS="-include $SHIM/darwin_posix_shim.h -isystem $SHIM/include" \
  -DREMOTEWM_MAC_SIGN_IDENTITY="${REMOTEWM_MAC_SIGN_IDENTITY:--}"
cmake --build "$BUILD" --target remotewm-host remotewm_host_tests remotewm_host_mac_tests remotewm-host-probe -j "$(sysctl -n hw.logicalcpu)"
echo "built: $BUILD/bin/remotewm-host.app"
