# remotewm-deb: remotewm-dev plus the tools CPack's DEB generator and packaging/linux/check-deb.sh use
# (dpkg-shlibdeps needs `file`; desktop-file-validate, appstreamcli, systemd-analyze validate the desktop
# integration). Built by scripts/package-deb.sh on demand.
#   docker build -t remotewm-deb -f docker/deb.Dockerfile docker
FROM remotewm-dev
RUN apt-get update && apt-get install -y --no-install-recommends \
      file dpkg-dev fakeroot desktop-file-utils appstream systemd \
    && rm -rf /var/lib/apt/lists/*
