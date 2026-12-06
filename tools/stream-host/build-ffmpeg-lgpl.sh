#!/usr/bin/env bash
# Builds an LGPL-2.1-or-later-only FFmpeg (shared libs) for the native-stream prototype (ADR 0013).
# Run inside the remotewm-stream image:  REMOTEWM_DEV_IMAGE=remotewm-stream scripts/dev.sh tools/stream-host/build-ffmpeg-lgpl.sh
# Only what the prototype uses: VAAPI H.264/HEVC/AV1 encoders, the native H.264/HEVC/AV1(-via-hwaccel) decoders with
# VAAPI hwaccels, and the OpenH264 (BSD) software encoder wrapper. --enable-gpl / --enable-nonfree are never passed;
# the script fails if the resulting configuration reports anything but LGPL.
set -euo pipefail
VER="${FFMPEG_VERSION:-8.0.1}"
BASE="${REMOTEWM_STREAM_DIR:-/mnt/data/RemoteWM/stream}"
SRC="$BASE/src/ffmpeg-$VER"
PREFIX="$BASE/ffmpeg-lgpl"
mkdir -p "$BASE/src"
if [ ! -d "$SRC" ]; then
  curl -fsSL -o "$BASE/src/ffmpeg-$VER.tar.xz" "https://ffmpeg.org/releases/ffmpeg-$VER.tar.xz"
  tar -C "$BASE/src" -xf "$BASE/src/ffmpeg-$VER.tar.xz"
fi
cd "$SRC"
./configure --prefix="$PREFIX" --enable-shared --disable-static --disable-programs --disable-doc \
  --disable-gpl --disable-nonfree --disable-everything --disable-autodetect \
  --enable-vaapi --enable-libdrm --enable-libopenh264 \
  --enable-encoder=h264_vaapi,hevc_vaapi,av1_vaapi,libopenh264 \
  --enable-decoder=h264,hevc,av1 \
  --enable-hwaccel=h264_vaapi,hevc_vaapi,av1_vaapi \
  --enable-parser=h264,hevc,av1 --enable-bsf=h264_metadata,extract_extradata
grep -q 'LGPL version 2.1 or later' ffbuild/config.log 2>/dev/null || ./configure --help >/dev/null
lic=$(grep -E '^#define CONFIG_THIS_YEAR|FFMPEG_LICENSE' config.h | grep LICENSE || true)
echo "$lic"
echo "$lic" | grep -q 'LGPL version 2.1 or later' || { echo "refusing: FFmpeg licence is not LGPL-only: $lic" >&2; exit 1; }
make -j"$(nproc)" >/dev/null
make install >/dev/null
echo "installed LGPL FFmpeg $VER into $PREFIX"
