#!/usr/bin/env bash
# Build rws-host for macOS ON A MAC (nothing here runs on the Linux dev host).
#
#   hosts/rws-host/macos/build.sh [BUILD_DIR] [RelWithDebInfo|Debug|Release]
#
# Needs Xcode (or the Command Line Tools) and Homebrew: brew install cmake ninja protobuf openssl@3 googletest
# Produces BUILD_DIR/bin/rws-host.app (signed with $RWS_MAC_SIGN_IDENTITY, default "-" = ad-hoc), rws_host_tests,
# rws_host_mac_tests and rws-host-probe. Used by .github/workflows/macos-host.yml and VERIFY.md.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
BUILD="${1:-$ROOT/build/mac-host}"
TYPE="${2:-RelWithDebInfo}"
if [ "$(uname -s)" != Darwin ]; then
  echo "build.sh: macOS only (on Linux the portable part builds with the normal tree: target rws_host_mac_tests)" >&2
  exit 2
fi
command -v brew >/dev/null || { echo "build.sh: Homebrew is required (https://brew.sh)" >&2; exit 2; }
SHIM="$ROOT/hosts/rws-host/macos/ci"
case "$ROOT" in *" "*) echo "build.sh: the checkout path must not contain spaces (compiler flags)" >&2; exit 2 ;; esac
cmake -S "$ROOT" -B "$BUILD" -G Ninja \
  -DCMAKE_BUILD_TYPE="$TYPE" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0 \
  -DRWS_MODULES="libs/base;libs/seamless;libs/wol;libs/projection;apps/companion;hosts" \
  -DCMAKE_PREFIX_PATH="$(brew --prefix)" \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" \
  -DCMAKE_CXX_FLAGS="-include $SHIM/darwin_posix_shim.h -isystem $SHIM/include" \
  -DRWS_MAC_SIGN_IDENTITY="${RWS_MAC_SIGN_IDENTITY:--}"
cmake --build "$BUILD" --target rws-host rws_host_tests rws_host_mac_tests rws-host-probe -j "$(sysctl -n hw.logicalcpu)"
echo "built: $BUILD/bin/rws-host.app"
