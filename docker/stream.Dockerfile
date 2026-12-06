# remotewm-stream: the remotewm-dev toolchain plus what the native-stream prototype (ADR 0013) needs.
#   docker build -t remotewm-stream -f docker/stream.Dockerfile docker
#   REMOTEWM_DEV_IMAGE=remotewm-stream scripts/dev.sh ...
# Licences (no GPL is linked; see libs/stream/README.md "Dependencies"):
#   libva (MIT), libdrm (MIT), zstd (BSD-3-Clause), lz4 (BSD-2-Clause), OpenH264 (BSD-2-Clause),
#   ngtcp2 + ngtcp2-crypto-ossl (MIT; TLS from OpenSSL 3.5, Apache-2.0), nasm (BSD-2, build tool only).
# FFmpeg is NOT taken from Ubuntu (its libavcodec is configured --enable-gpl): an LGPL-only build is compiled by
# tools/stream-host/build-ffmpeg-lgpl.sh into /mnt/data/RemoteWM/stream/ffmpeg-lgpl (outside the image, so the
# root disk does not grow and the configure line is auditable).
FROM remotewm-dev
RUN apt-get update && apt-get install -y --no-install-recommends \
      libva-dev libdrm-dev vainfo nasm libzstd-dev liblz4-dev libopenh264-dev \
      libngtcp2-dev libngtcp2-crypto-ossl-dev iproute2 \
    && rm -rf /var/lib/apt/lists/*
