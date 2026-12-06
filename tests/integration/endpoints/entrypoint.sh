#!/bin/bash
# Entrypoint for the RemoteWM test endpoint image.  Usage: entrypoint.sh <mode>
#   vnc-linux | vnc-tls | vnc-none | rdp-xrdp | rdp-shadow
# Anything else is exec'd verbatim (used by the verification scripts).
set -u
D=/opt/remotewm-endpoints
PASSWORD="${REMOTEWM_PASSWORD:-rwstest1}"
MODE="${1:-}"

as_rws() { runuser -u rws -- env HOME=/home/rws USER=rws "$@"; }

prep_x() {
  mkdir -p /tmp/.X11-unix /tmp/.ICE-unix; chmod 1777 /tmp/.X11-unix /tmp/.ICE-unix
  # `docker restart` keeps the container filesystem: a lock left by the previous X server would make the new
  # one refuse to start ("Server is already active for display 1"). Nothing else runs at this point.
  rm -f /tmp/.X1-lock /tmp/.X11-unix/X1
  mkdir -p /home/rws/.vnc /shared; chown -R rws:rws /home/rws; chmod 755 /shared
}

wait_display() { for _ in $(seq 1 100); do [ -S "/tmp/.X11-unix/X${1#:}" ] && return 0; sleep 0.1; done; return 1; }

# Seamless window agent (ADR 0009) for the desktop on :1, if the binary is mounted at /opt/remotewm-seamless
# (build/seamless/bin, see docker-compose.yml). The agent binds container loopback :5951; the test-only
# forwarder exposes it as container port 5950, which compose publishes on the host's 127.0.0.1 only.
start_seamless() {
  local agent=/opt/remotewm-seamless/remotewm-seamless-agent
  [ -x "$agent" ] || { echo "seamless agent not mounted at $agent (build it: see README); skipping" >&2; return 0; }
  as_rws env DISPLAY=:1 bash -c "sleep 2; while :; do '$agent' --listen-tcp 5951; sleep 1; done" &
  python3 "$D/seamless-forward.py" 5950 5951 &
}

run_xvnc() {  # run_xvnc <geometry> <colour> <label> <xvnc security args...>
  local geom="$1" colour="$2" label="$3"; shift 3
  prep_x
  printf '%s\n' "$PASSWORD" | vncpasswd -f > /home/rws/.vnc/passwd
  chown rws:rws /home/rws/.vnc/passwd; chmod 600 /home/rws/.vnc/passwd
  as_rws Xvnc :1 -geometry "$geom" -depth 24 -rfbport 5901 -localhost=0 \
      -AcceptSetDesktopSize=1 -AlwaysShared=1 \
      -BlacklistThreshold=1000000 -BlacklistTimeout=1 -desktop "$label" \
      -PasswordFile /home/rws/.vnc/passwd "$@" &
  local xpid=$!
  wait_display :1 || { echo "Xvnc did not start" >&2; exit 1; }
  as_rws env DISPLAY=:1 "$D/desktop.sh" "$colour" "$label" &
  start_seamless
  wait "$xpid"
}

case "$MODE" in
  vnc-linux)
    run_xvnc 1920x1080 '#1f4e79' 'LINUX-A (VNC)' -SecurityTypes VncAuth ;;
  vnc-tls)
    mkdir -p /home/rws/.vnc /shared
    openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj '/CN=vnc-tls.remotewm.test' \
        -addext 'subjectAltName=DNS:vnc-tls,DNS:localhost,IP:127.0.0.1' \
        -keyout /home/rws/.vnc/key.pem -out /home/rws/.vnc/cert.pem 2>/dev/null
    cp /home/rws/.vnc/cert.pem /shared/vnc-tls-cert.pem 2>/dev/null || true
    run_xvnc 1920x1080 '#5b2a86' 'LINUX-B (VNC/TLS)' -SecurityTypes X509Vnc,TLSVnc \
        -X509Cert /home/rws/.vnc/cert.pem -X509Key /home/rws/.vnc/key.pem ;;
  vnc-none)
    run_xvnc 1280x800 '#2e6b34' 'LAB (VNC none)' -SecurityTypes None ;;
  rdp-xrdp)
    prep_x
    mkdir -p /run/dbus /run/xrdp /var/log/xrdp /var/run/xrdp
    rm -f /run/dbus/pid /run/xrdp/*.pid /var/run/xrdp*.pid
    dbus-daemon --system --fork 2>/dev/null || true
    # Self-signed TLS certificate readable by the (possibly unprivileged) xrdp process.
    openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj '/CN=rdp-xrdp.remotewm.test' \
        -keyout /etc/xrdp/remotewm-key.pem -out /etc/xrdp/remotewm-cert.pem 2>/dev/null
    chmod 644 /etc/xrdp/remotewm-cert.pem /etc/xrdp/remotewm-key.pem
    python3 "$D/xrdp-config.py"
    cat > /etc/xrdp/startwm.sh <<'EOS'
#!/bin/bash
# RemoteWM test session: no display manager / desktop environment, just openbox + xterms.
export LANG=C.UTF-8
if command -v dbus-launch >/dev/null; then eval "$(dbus-launch --sh-syntax)"; fi
exec /opt/remotewm-endpoints/desktop.sh '#8a3b12' 'LINUX-C (RDP)'
EOS
    chmod 755 /etc/xrdp/startwm.sh
    echo "rws:$PASSWORD" | chpasswd
    touch /var/log/xrdp.log /var/log/xrdp-sesman.log
    tail -n0 -F /var/log/xrdp.log /var/log/xrdp-sesman.log &
    xrdp-sesman --nodaemon &
    sleep 1
    xrdp --nodaemon &
    wait -n %2 %3 2>/dev/null || wait -n; echo "xrdp or sesman exited" >&2; exit 1 ;;
  rdp-shadow)
    prep_x
    as_rws Xvfb :1 -screen 0 1600x900x24 -nolisten tcp -noreset ${REMOTEWM_SHADOW_XVFB_ARGS:-} &
    wait_display :1 || exit 1
    as_rws env DISPLAY=:1 "$D/desktop.sh" '#0f6a6a' 'LINUX-D (RDP shadow)' &
    start_seamless
    sleep 1
    as_rws winpr-hash -u rws -p "$PASSWORD" -f sam > /home/rws/shadow.sam
    chown rws:rws /home/rws/shadow.sam
    exec runuser -u rws -- env HOME=/home/rws USER=rws DISPLAY=:1 \
        freerdp-shadow-cli /port:3389 /sam-file:/home/rws/shadow.sam -sec-tls -sec-rdp ${REMOTEWM_SHADOW_ARGS:-} ;;
  *)
    exec "$@" ;;
esac
