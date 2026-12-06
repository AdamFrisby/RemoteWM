# Latency lab image (docs/performance/latency.md, scripts/latency.sh).
# Based on remotewm-dev: same Ubuntu as the host build, so the RemoteWM binaries built there run here unchanged, and it
# already carries Xvfb, Xvnc (TigerVNC), xrdp + xorgxrdp, FreeRDP 3 (xfreerdp3, freerdp-shadow-cli), openbox,
# iproute2 (tc netem). Adds the native VNC viewer and the analysis stack.
ARG BASE=remotewm-dev
FROM ${BASE}
USER root
RUN apt-get update && for p in tigervnc-viewer python3-numpy python3-matplotlib sysstat strace ethtool; do \
      apt-get install -y --no-install-recommends "$p" || echo "SKIPPED: $p"; done; \
    rm -rf /var/lib/apt/lists/*
