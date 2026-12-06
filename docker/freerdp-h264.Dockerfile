# remotewm-freerdp-h264: the shared remotewm-dev image plus the extra -dev packages needed to build FreeRDP 3 from
# source with H.264 (OpenH264, loaded at runtime). It does NOT contain FreeRDP itself: the build runs through
# scripts/freerdp-h264.sh into a prefix on the host (default /mnt/data/RemoteWM/freerdp-h264/prefix), so this
# image stays small and remotewm-dev is never modified. Ubuntu 26.04 like remotewm-dev, so the prefix runs on the host.
#
#   scripts/freerdp-h264.sh image      # docker build -t remotewm-freerdp-h264 -f docker/freerdp-h264.Dockerfile docker
ARG BASE=remotewm-dev
FROM ${BASE}
# Runtime counterparts of all of these are already on an Ubuntu 26.04 host with freerdp3 installed.
# nasm: OpenH264's assembly (only for the optional from-source library used to compile against).
RUN apt-get update && apt-get install -y --no-install-recommends \
      libicu-dev libkrb5-dev libopus-dev libwebp-dev libsoxr-dev libcjson-dev nasm \
    && rm -rf /var/lib/apt/lists/*
