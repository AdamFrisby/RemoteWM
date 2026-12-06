# Test endpoints for RemoteWM: real VNC (TigerVNC Xvnc) and RDP (xrdp, freerdp-shadow) servers.
# Slim Ubuntu 26.04 image (independent of remotewm-dev so it builds fast and stays small).
# Also carries xfreerdp3 + python3 so the verification scripts can run inside it.
FROM ubuntu:26.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      tigervnc-standalone-server tigervnc-common tigervnc-tools \
      xrdp xvfb openbox xterm x11-apps x11-utils x11-xserver-utils xauth \
      dbus dbus-x11 xfonts-base fonts-dejavu-core xkb-data x11-xkb-utils \
      freerdp3-x11 freerdp3-shadow-x11 winpr3-utils \
      openssl ca-certificates python3 imagemagick procps netcat-openbsd \
      libxcb1 libxcb-composite0 libxcb-damage0 libxcb-xfixes0 libxcb-shm0 libxcb-xtest0 zlib1g \
      libfuse3-4 fuse3 \
    && rm -rf /var/lib/apt/lists/*
# libfuse3 + fusermount3: the seamless agent's lazy drops (protocol v4, ADR 0012) mount a read-only FUSE view of an
# incoming transfer. Inside an unprivileged container /dev/fuse is absent, so the agent reports no "lazy_tree" and
# drops staged copies instead; the library must still be present for the agent binary to start.
RUN useradd -m -s /bin/bash rws && echo 'rws:rwstest1' | chpasswd
# Launcher entries for the seamless agent's app catalogue (protocol v3 list_apps / launch, ADR 0010): the X11
# sample apps have no desktop entries of their own. xterm's entries (debian-xterm, debian-uxterm) come with the
# package but name an icon that only exists as XPM, which the agent does not read: give it a PNG.
COPY applications/ /usr/share/applications/
RUN set -e; d=/usr/share/icons/hicolor/48x48/apps; mkdir -p "$d" /usr/share/icons/hicolor/128x128/apps; \
    im=$(command -v magick || command -v convert); \
    "$im" -size 48x48 xc:none -fill white -stroke '#204060' -strokewidth 3 -draw 'circle 24,24 24,4' \
          -draw 'line 24,24 24,10' -draw 'line 24,24 34,28' "$d/remotewm-xclock.png"; \
    "$im" -size 48x48 xc:none -fill white -stroke black -strokewidth 2 -draw 'ellipse 13,24 10,16 0,360' \
          -draw 'ellipse 35,24 10,16 0,360' -fill black -draw 'circle 16,26 16,22' -draw 'circle 38,26 38,22' "$d/remotewm-xeyes.png"; \
    "$im" -size 128x128 xc:'#3a3f4b' -fill '#d0ffd0' -draw 'rectangle 14,12 114,40' -fill '#f0a030' \
          -draw 'rectangle 14,54 40,78' -draw 'rectangle 51,54 77,78' -draw 'rectangle 88,54 114,78' \
          -draw 'rectangle 14,90 40,114' -draw 'rectangle 51,90 77,114' -draw 'rectangle 88,90 114,114' \
          /usr/share/icons/hicolor/128x128/apps/remotewm-xcalc.png; \
    [ -e "$d/mini.xterm.png" ] || ln -s xterm-color.png "$d/mini.xterm.png"
COPY entrypoint.sh desktop.sh xrdp-config.py seamless-forward.py /opt/remotewm-endpoints/
RUN chmod 755 /opt/remotewm-endpoints/*.sh
ENTRYPOINT ["/opt/remotewm-endpoints/entrypoint.sh"]
