# Windows controller cross-build tools (ADR 0016). A thin layer over remotewm-dev (cmake, ninja, ccache, protoc 3.21.12,
# python3, perl): nasm (libjpeg-turbo, FFmpeg), Wine (runs the cross-built unit tests), xz / unzip / venv (SDK fetch).
# The toolchain, Qt and the third-party prefix are NOT baked in: scripts/winsdk.sh puts them in a mounted SDK directory
# (default /mnt/data/RemoteWM/win-sdk/v1), which keeps this image small and the SDK cacheable on its own in CI.
# Build:  docker build -t remotewm-win -f docker/win.Dockerfile docker     (needs the remotewm-dev image)
ARG BASE=remotewm-dev
FROM ${BASE}
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends nasm xz-utils unzip python3-venv wine64 \
    && rm -rf /var/lib/apt/lists/* \
    && (command -v wine || ln -s "$(command -v wine64)" /usr/local/bin/wine) && wine --version
ENV WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
