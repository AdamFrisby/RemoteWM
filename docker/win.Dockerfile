# Windows controller cross-build tools (ADR 0016): CMake / Ninja / ccache, the build host's protoc 3.21.12 (same version
# as the cross-built protobuf runtime), perl / make / nasm / patch for the third-party builds, the shared libraries
# Qt's Linux host tools (moc, rcc, qmlcachegen, qsb) need, and Wine to run the cross-built unit tests.
# The toolchain, Qt and the third-party prefix are NOT baked in: scripts/winsdk.sh puts them in a mounted SDK directory
# (default /mnt/data/RemoteWM/win-sdk/v1), which keeps this image small and the SDK cacheable on its own in CI.
# Build:  docker build -t remotewm-win -f docker/win.Dockerfile docker      (scripts/winsdk.sh image)
FROM ubuntu:26.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates curl git cmake ninja-build ccache pkg-config gcc libc6-dev make perl patch file python3 python3-venv \
      xz-utils zip unzip nasm protobuf-compiler \
      libgl1 libegl1 libopengl0 libfontconfig1 libfreetype6 libxkbcommon0 libglib2.0-0t64 libdbus-1-3 libx11-6 \
      libx11-xcb1 libxcb1 \
      wine64 \
    && rm -rf /var/lib/apt/lists/* \
    && (command -v wine || ln -s "$(command -v wine64)" /usr/local/bin/wine) && wine --version && protoc --version
ENV WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
WORKDIR /src
