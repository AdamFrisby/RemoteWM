# Test endpoints for RWS: real VNC (TigerVNC Xvnc) and RDP (xrdp, freerdp-shadow) servers.
# Slim Ubuntu 26.04 image (independent of rws-dev so it builds fast and stays small).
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
    && rm -rf /var/lib/apt/lists/*
RUN useradd -m -s /bin/bash rws && echo 'rws:rwstest1' | chpasswd
COPY entrypoint.sh desktop.sh xrdp-config.py seamless-forward.py /opt/rws-endpoints/
RUN chmod 755 /opt/rws-endpoints/*.sh
ENTRYPOINT ["/opt/rws-endpoints/entrypoint.sh"]
