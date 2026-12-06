# RemoteWM development/build/test image. Mirrors the host distro (Ubuntu 26.04) so
# binaries built here run on the host against its runtime libraries.
FROM ubuntu:26.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential g++ cmake ninja-build pkg-config ccache git ca-certificates python3 curl
# Tolerant per-package install: package names drift between releases.
RUN for p in \
      qt6-base-dev qt6-base-private-dev qt6-declarative-dev qt6-declarative-private-dev \
      qt6-shadertools-dev qt6-shader-tools qt6-tools-dev-tools qt6-declarative-dev-tools qt6-wayland \
      qml6-module-qtquick qml6-module-qtquick-controls qml6-module-qtquick-layouts \
      qml6-module-qtquick-window qml6-module-qtquick-templates qml6-module-qtqml \
      qml6-module-qtqml-workerscript qml6-module-qtqml-models qml6-module-qtquick-dialogs \
      qml6-module-qtquick-shapes qml6-module-qtquick-effects qml6-module-qtcore qml6-module-qttest \
      libgl1-mesa-dev libegl1-mesa-dev libvulkan-dev libgl1-mesa-dri mesa-vulkan-drivers \
      freerdp3-dev libwinpr3-dev freerdp3-x11 freerdp3-shadow-x11 \
      libsqlite3-dev sqlite3 protobuf-compiler libprotobuf-dev libsecret-1-dev libsodium-dev libssl-dev \
      libgtest-dev libgmock-dev zlib1g-dev libturbojpeg0-dev libjpeg-dev libxkbcommon-dev \
      libwayland-dev libseccomp-dev libcap-dev libpipewire-0.3-dev libasound2-dev libpulse-dev \
      xvfb tigervnc-standalone-server tigervnc-common tigervnc-tools x11vnc xrdp xorgxrdp \
      openbox xterm x11-apps x11-utils xdotool imagemagick weston dbus-x11 dbus gnome-keyring libsecret-tools \
      iproute2 iputils-ping netcat-openbsd tcpdump socat procps psmisc gdb valgrind clang clang-tidy clang-format \
      libfuzzer-19-dev fonts-dejavu-core fonts-noto-core \
    ; do apt-get install -y --no-install-recommends "$p" || echo "SKIPPED: $p" >> /skipped-packages.txt; done; \
    rm -rf /var/lib/apt/lists/*; cat /skipped-packages.txt 2>/dev/null || true
ENV CCACHE_DIR=/ccache QT_QPA_PLATFORM=offscreen
WORKDIR /src
# Late additions (kept in a separate layer so the big layer above stays cached).
RUN apt-get update && for p in clang-format-21 nlohmann-json3-dev libsystemd-dev openssl xauth xkb-data x11-xkb-utils xfonts-base \
      python3-protobuf lcov zip unzip libqt6svg6 qml6-module-qt-labs-platform qml6-module-qt-labs-settings \
      libx11-dev libxcomposite-dev libxdamage-dev libxfixes-dev libxtst-dev libxext-dev libxcb-ewmh-dev libxcb-icccm4-dev libxcb-composite0-dev libxcb-damage0-dev libxcb-xfixes0-dev libxcb-xtest0-dev libxcb-shm0-dev libxcb-image0-dev libxcb-keysyms1-dev qml6-module-qtquick-particles qml6-module-qt5compat-graphicaleffects libxcb-cursor0 pipewire wireplumber; do \
      apt-get install -y --no-install-recommends "$p" || echo "SKIPPED: $p" >> /skipped-packages.txt; done; \
    rm -rf /var/lib/apt/lists/*
