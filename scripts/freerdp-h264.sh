#!/usr/bin/env bash
# FreeRDP 3 with H.264 (RDPGFX AVC420/AVC444) for remotewm-rdp-worker, built from source next to (not instead of)
# the distro FreeRDP. Ubuntu 26.04's FreeRDP 3.33.1 is built without any H.264 decoder, which KRdp requires.
#
# Route (see third_party/manifest.lock and workers/rdp/README.md "H.264"):
#   * FreeRDP 3.33.1 (Apache-2.0) is compiled with WITH_OPENH264=ON + WITH_OPENH264_LOADING=ON: it is compiled
#     against OpenH264's BSD-2 headers only and dlopen()s libopenh264.so.8 at runtime. No H.264 code is linked.
#   * The decoder is Cisco's prebuilt OpenH264 binary, fetched by the USER (`cisco` below). Only Cisco's binary
#     carries Cisco's AVC patent licence; it must not be redistributed by us. A from-source libopenh264 (BSD,
#     NO patent licence) is built only as a compile-time SDK and is never installed into the runtime prefix.
#   * FreeRDP carries one RemoteWM patch (third_party/patches/freerdp-3.33.1/): OpenH264 rejects the H.264 level 6.1
#     that KRdp's x264 signals, so the SPS level is clamped to 5.2 before decoding.
#   * No FFmpeg, no GPL code.
#
#   scripts/freerdp-h264.sh image          build docker image remotewm-freerdp-h264 (FROM remotewm-dev, extra -dev packages)
#   scripts/freerdp-h264.sh fetch          download + sha256-verify FreeRDP and OpenH264 sources
#   scripts/freerdp-h264.sh build          OpenH264 SDK + FreeRDP into $REMOTEWM_FREERDP_H264_ROOT/prefix
#   scripts/freerdp-h264.sh cisco          download Cisco's libopenh264 binary into prefix/lib (user action)
#   scripts/freerdp-h264.sh worker <dir> [cmake args...]
#                                          configure+build the RDP worker in <dir> against the prefix
#   scripts/freerdp-h264.sh run <cmd...>   run a command in remotewm-freerdp-h264 with the prefix mounted
#   scripts/freerdp-h264.sh all            image fetch build cisco
# Environment: REMOTEWM_FREERDP_H264_ROOT (default /mnt/data/RemoteWM/freerdp-h264), REMOTEWM_JOBS (default 8).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
R="${REMOTEWM_FREERDP_H264_ROOT:-/mnt/data/RemoteWM/freerdp-h264}"
JOBS="${REMOTEWM_JOBS:-8}"
IMAGE=remotewm-freerdp-h264

FREERDP_VERSION=3.33.1
FREERDP_SHA256=6b6da1e7217f924b033da6896e70eb4c4a447c3900d03c0d10179062f0a7d495
OPENH264_VERSION=2.6.0
OPENH264_SHA256=558544ad358283a7ab2930d69a9ceddf913f4a51ee9bf1bfb9e377322af81a69
OPENH264_SOMAJOR=8
CISCO_URL="https://ciscobinary.openh264.org/libopenh264-${OPENH264_VERSION}-linux64.${OPENH264_SOMAJOR}.so.bz2"
CISCO_SHA256=27ab53323c110b76214c1c72222f459d17febbcd1e252136cadc292b0308d75b # the .bz2 (2026-12-06)
CISCO_MD5=1859c0aaf825429cbf36f1f496c5e08c # the .so, as in Cisco's .signed.md5.txt

in_image() {
  mkdir -p "$R"
  REMOTEWM_DEV_IMAGE="$IMAGE" REMOTEWM_DOCKER_ARGS="${REMOTEWM_DOCKER_ARGS:-} -v $R:$R" "$ROOT/scripts/dev.sh" "$@"
}

fetch_one() { # url file sha256
  local url="$1" out="$2" sum="$3"
  if [ ! -f "$out" ]; then curl -fsSL --retry 3 -o "$out.part" "$url" && mv "$out.part" "$out"; fi
  echo "$sum  $out" | sha256sum -c - >/dev/null || { echo "sha256 mismatch: $out" >&2; exit 1; }
}

cmd="${1:-}"; shift || true
case "$cmd" in
  image)
    docker build -t "$IMAGE" -f "$ROOT/docker/freerdp-h264.Dockerfile" "$ROOT/docker" ;;
  fetch)
    mkdir -p "$R/src"
    fetch_one "https://github.com/FreeRDP/FreeRDP/archive/refs/tags/${FREERDP_VERSION}.tar.gz" \
      "$R/src/FreeRDP-${FREERDP_VERSION}.tar.gz" "$FREERDP_SHA256"
    fetch_one "https://github.com/cisco/openh264/archive/refs/tags/v${OPENH264_VERSION}.tar.gz" \
      "$R/src/openh264-${OPENH264_VERSION}.tar.gz" "$OPENH264_SHA256"
    [ -d "$R/src/openh264-${OPENH264_VERSION}" ] || tar -C "$R/src" -xzf "$R/src/openh264-${OPENH264_VERSION}.tar.gz"
    # FreeRDP is always re-extracted so the tree is exactly upstream + third_party/patches/freerdp-<version>/.
    rm -rf "$R/src/FreeRDP-${FREERDP_VERSION}"
    tar -C "$R/src" -xzf "$R/src/FreeRDP-${FREERDP_VERSION}.tar.gz"
    for p in "$ROOT"/third_party/patches/freerdp-"${FREERDP_VERSION}"/*.patch; do
      [ -f "$p" ] || continue
      echo "applying $(basename "$p")"; patch -d "$R/src/FreeRDP-${FREERDP_VERSION}" -p1 --quiet <"$p"
    done ;;
  build)
    in_image bash -euo pipefail -c '
      R="$1"; J="$2"; FV="$3"; OV="$4"
      # 1. OpenH264 compile-time SDK (headers + a library for FreeRDP'"'"'s find_library). Never shipped.
      rm -rf "$R/build/openh264"; mkdir -p "$R/build"; cp -a "$R/src/openh264-$OV" "$R/build/openh264"
      make -C "$R/build/openh264" -j"$J" OS=linux ARCH=x86_64 PREFIX="$R/openh264-sdk" install-shared >/dev/null
      # 2. FreeRDP client libraries only (no X11/SDL/Wayland clients, no server/shadow/proxy).
      cmake -S "$R/src/FreeRDP-$FV" -B "$R/build/freerdp" -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER_LAUNCHER=ccache \
        -DCMAKE_INSTALL_PREFIX="$R/prefix" -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_INSTALL_RPATH="\$ORIGIN" -DCMAKE_SKIP_INSTALL_RPATH=OFF \
        -DOPENH264_ROOT="$R/openh264-sdk" -DWITH_OPENH264=ON -DWITH_OPENH264_LOADING=ON \
        -DWITH_FFMPEG=OFF -DWITH_DSP_FFMPEG=OFF -DWITH_VIDEO_FFMPEG=OFF -DWITH_SWSCALE=OFF \
        -DWITH_CLIENT=ON -DWITH_CLIENT_COMMON=ON -DWITH_CLIENT_CHANNELS=ON \
        -DWITH_CLIENT_SDL=OFF -DWITH_X11=OFF -DWITH_WAYLAND=OFF -DWITH_CAIRO=OFF \
        -DWITH_SERVER=OFF -DWITH_SHADOW=OFF -DWITH_PROXY=OFF -DWITH_PLATFORM_SERVER=OFF -DWITH_SAMPLE=OFF \
        -DWITH_CUPS=OFF -DWITH_PCSC=OFF -DWITH_SMARTCARD_EMULATE=OFF -DWITH_PKCS11=OFF -DCHANNEL_URBDRC=OFF \
        -DWITH_ALSA=OFF -DWITH_PULSE=OFF -DWITH_OSS=OFF \
        -DWITH_FUSE=ON -DWITH_ICU=ON -DWITH_KRB5=ON -DWITH_AAD=ON -DWITH_OPUS=ON -DWITH_JPEG=ON \
        -DWITH_MANPAGES=OFF -DBUILD_TESTING=OFF -DWITH_WINPR_TOOLS=OFF \
        -DWITH_INSTALL_CLIENT_DESKTOP_FILES=OFF >"$R/build/freerdp-configure.log"
      cmake --build "$R/build/freerdp" -j"$J" >"$R/build/freerdp-build.log"
      rm -rf "$R/prefix"; cmake --install "$R/build/freerdp" >"$R/build/freerdp-install.log"
      ' _ "$R" "$JOBS" "$FREERDP_VERSION" "$OPENH264_VERSION"
    echo "FreeRDP ${FREERDP_VERSION} (H.264 via runtime-loaded OpenH264) installed in $R/prefix"
    grep -o 'WITH_GFX_H264=[A-Z]*\|WITH_OPENH264[A-Z_]*=[A-Z]*' "$R/build/freerdp/CMakeCache.txt" | sort -u || true ;;
  cisco)
    cat <<EOF
OpenH264 Video Codec provided by Cisco Systems, Inc.
Downloading Cisco's prebuilt binary ${CISCO_URL}
This binary is licensed to YOU by Cisco (BSD-2 + Cisco's H.264/AVC patent licence); it is not part of RemoteWM
and must not be redistributed with it. See http://www.openh264.org/BINARY_LICENSE.txt
EOF
    mkdir -p "$R/cisco" "$R/prefix/lib"
    f="$R/cisco/libopenh264-${OPENH264_VERSION}-linux64.${OPENH264_SOMAJOR}.so"
    [ -f "$f.bz2" ] || curl -fsSL --retry 3 -o "$f.bz2" "$CISCO_URL"
    [ -f "$f.signed.md5.txt" ] || curl -fsSL --retry 3 -o "$f.signed.md5.txt" \
      "https://ciscobinary.openh264.org/libopenh264-${OPENH264_VERSION}-linux64.${OPENH264_SOMAJOR}.so.signed.md5.txt"
    echo "$CISCO_SHA256  $f.bz2" | sha256sum -c - >/dev/null || { echo "sha256 mismatch: $f.bz2" >&2; exit 1; }
    bzip2 -dkf "$f.bz2"
    echo "$CISCO_MD5  $f" | md5sum -c - >/dev/null || { echo "md5 mismatch: $f" >&2; exit 1; }
    grep -qi "$CISCO_MD5" "$f.signed.md5.txt" || { echo "md5 not in Cisco's signed list" >&2; exit 1; }
    install -m 0644 "$f" "$R/prefix/lib/libopenh264.so.${OPENH264_SOMAJOR}"
    echo "installed $R/prefix/lib/libopenh264.so.${OPENH264_SOMAJOR} (found by FreeRDP via \$ORIGIN)" ;;
  worker)
    dir="${1:?build dir}"; shift || true
    in_image cmake -S "$ROOT" -B "$dir" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DREMOTEWM_FREERDP_PREFIX="$R/prefix" \
      -DREMOTEWM_MODULES="libs/base;schemas/proto;libs/ipc;libs/frame;libs/vault;libs/input;workers/rdp;tests" "$@"
    in_image cmake --build "$dir" -j"$JOBS" ;;
  run)
    in_image "$@" ;;
  all)
    "$0" image; "$0" fetch; "$0" build; "$0" cisco ;;
  *)
    sed -n '2,24p' "$0"; exit 2 ;;
esac
