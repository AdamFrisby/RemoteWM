#!/usr/bin/env bash
# Private xrdp test stack for the RDP rich-feature integration tests (GPL programs run as
# separate processes, tests only):
#     Xvnc :N  <-- libvnc --  xrdp (TLS, no sesman)  <-- RDP --  test
#                             xrdp-chansrv :N  (cliprdr, rdpsnd, rdpdr; no FUSE needed)
# Optionally a PipeWire + pipewire-pulse + WirePlumber instance with a null sink, so audio that
# the worker plays can be recorded and inspected.
#
# Usage: run_xrdp_stack.sh <command> [args...]      (the command sees the REMOTEWM_XRDP_* variables)
# Needs a writable /run/xrdp (xrdp's compiled-in socket directory). In the dev container:
#     REMOTEWM_DOCKER_ARGS="--tmpfs /run/xrdp:rw,mode=1777" scripts/dev.sh ctest ...
# Exits 77 (ctest SKIP) when the stack cannot be started here. REMOTEWM_RDP_KEEP=1 keeps the logs.
set -u
for tool in Xvnc xrdp xrdp-chansrv vncpasswd openssl; do
  command -v "$tool" >/dev/null || { echo "SKIP: $tool not available"; exit 77; }
done
if ! mkdir -p /run/xrdp/sockdir 2>/dev/null || [ ! -w /run/xrdp/sockdir ]; then
  echo "SKIP: /run/xrdp is not writable (run with REMOTEWM_DOCKER_ARGS=\"--tmpfs /run/xrdp:rw,mode=1777\")"
  exit 77
fi
TMP="$(mktemp -d /tmp/remotewm-xrdp-it.XXXXXX)"
export REMOTEWM_RUNTIME_DIR="$TMP/remotewm"
export HOME="$TMP/home" XDG_CONFIG_HOME="$TMP/home/.config" XDG_DATA_HOME="$TMP/home/.local/share" \
       XDG_STATE_HOME="$TMP/home/.local/state" XDG_RUNTIME_DIR="$TMP/run"
mkdir -p "$HOME" "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME" "$XDG_DATA_HOME" "$XDG_STATE_HOME"; chmod 700 "$XDG_RUNTIME_DIR"
PIDS=()
cleanup() {
  for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done
  sleep 0.2
  for p in "${PIDS[@]}"; do kill -9 "$p" 2>/dev/null; done
  wait 2>/dev/null
  rm -rf "/run/xrdp/sockdir/$(id -u)" 2>/dev/null
  if [ "${REMOTEWM_RDP_KEEP:-0}" = 1 ]; then echo "logs kept in $TMP"; else rm -rf "$TMP"; fi
}
trap cleanup EXIT
port_open() { (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null; }

VNCPASS="v$(head -c 6 /dev/urandom | od -An -tx1 | tr -d ' \n' | head -c 7)"   # VNC passwords are 8 chars max
printf '%s\n' "$VNCPASS" | vncpasswd -f > "$TMP/vncpasswd" 2>/dev/null; chmod 600 "$TMP/vncpasswd"

# REMOTEWM_XRDP_FIXED_SIZE=1: the X server refuses every resize (tests the "server never applies it" path).
ACCEPT_RESIZE=1; [ "${REMOTEWM_XRDP_FIXED_SIZE:-0}" = 1 ] && ACCEPT_RESIZE=0
start_x() {
  for _ in 1 2 3 4 5 6; do
    DNUM=$((100 + RANDOM % 400))
    [ -e "/tmp/.X11-unix/X$DNUM" ] && continue
    port_open $((5900 + DNUM)) && continue
    Xvnc ":$DNUM" -geometry 1024x768 -depth 24 -rfbport $((5900 + DNUM)) -localhost -nolisten tcp \
         -rfbauth "$TMP/vncpasswd" -SecurityTypes VncAuth -AcceptSetDesktopSize=$ACCEPT_RESIZE -AlwaysShared \
         -SendCutText=0 -AcceptCutText=0 -SendPrimary=0 -SetPrimary=0 \
         >"$TMP/xvnc.log" 2>&1 &
    XPID=$!
    for _ in $(seq 1 60); do
      if [ -e "/tmp/.X11-unix/X$DNUM" ] && port_open $((5900 + DNUM)); then PIDS+=("$XPID"); export DISPLAY=":$DNUM"; return 0; fi
      kill -0 "$XPID" 2>/dev/null || break
      sleep 0.1
    done
    kill "$XPID" 2>/dev/null
  done
  return 1
}
# (Xvnc's own VNC clipboard bridge is switched off: it would fetch every new selection eagerly and
#  hide whether OUR clipboard path is lazy. The clipboard under test is xrdp-chansrv's.)
start_x || { echo "SKIP: could not start Xvnc"; cat "$TMP/xvnc.log" 2>/dev/null; exit 77; }
[ -x "${REMOTEWM_X11_SOLID_ROOT:-}" ] && "$REMOTEWM_X11_SOLID_ROOT" 3366cc

# ---- optional audio server: PipeWire + pulse protocol + WirePlumber + a null sink ----
REMOTEWM_XRDP_PULSE=0
if [ "${REMOTEWM_XRDP_NO_PULSE:-0}" != 1 ] && command -v pipewire >/dev/null && command -v wireplumber >/dev/null \
   && command -v dbus-daemon >/dev/null && command -v pw-record >/dev/null; then
  mkdir -p "$XDG_CONFIG_HOME/pipewire/pipewire.conf.d"
  cat > "$XDG_CONFIG_HOME/pipewire/pipewire.conf.d/10-remotewm-null-sink.conf" <<CONF
context.objects = [
  { factory = adapter
    args = {
      factory.name = support.null-audio-sink
      node.name = "remotewm-null-sink"
      node.description = "RemoteWM test sink"
      media.class = Audio/Sink
      object.linger = true
      audio.position = [ FL FR ]
      monitor.channel-volumes = true
    }
  }
]
CONF
  DBUS_ADDR="unix:path=$XDG_RUNTIME_DIR/bus"
  dbus-daemon --session --address="$DBUS_ADDR" --nofork --nopidfile >"$TMP/dbus.log" 2>&1 &
  PIDS+=($!)
  export DBUS_SESSION_BUS_ADDRESS="$DBUS_ADDR"
  for _ in $(seq 1 30); do [ -S "$XDG_RUNTIME_DIR/bus" ] && break; sleep 0.1; done
  pipewire >"$TMP/pipewire.log" 2>&1 &
  PIDS+=($!)
  for _ in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/pipewire-0" ] && break; sleep 0.1; done
  wireplumber >"$TMP/wireplumber.log" 2>&1 &
  PIDS+=($!)
  # The image ships the pulse protocol module but no pipewire-pulse.conf: write a minimal one.
  cat > "$XDG_CONFIG_HOME/pipewire/remotewm-pulse.conf" <<CONF
context.properties = { }
context.spa-libs = {
  audio.convert.* = audioconvert/libspa-audioconvert
  support.*       = support/libspa-support
}
context.modules = [
  { name = libpipewire-module-rt args = { } flags = [ ifexists nofail ] }
  { name = libpipewire-module-protocol-native }
  { name = libpipewire-module-client-node }
  { name = libpipewire-module-adapter }
  { name = libpipewire-module-metadata }
  { name = libpipewire-module-protocol-pulse args = { } }
]
pulse.properties = { server.address = [ "unix:native" ] }
stream.properties = { }
CONF
  pipewire -c "$XDG_CONFIG_HOME/pipewire/remotewm-pulse.conf" >"$TMP/pipewire-pulse.log" 2>&1 &
  PIDS+=($!)
  for _ in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/pulse/native" ] && break; sleep 0.1; done
  if [ -S "$XDG_RUNTIME_DIR/pulse/native" ]; then
    REMOTEWM_XRDP_PULSE=1
    export PULSE_SERVER="unix:$XDG_RUNTIME_DIR/pulse/native"
    sleep 1   # let WirePlumber adopt the sink as default
  else
    echo "note: pipewire-pulse did not come up; audio output tests will be skipped"
  fi
fi
export REMOTEWM_XRDP_PULSE

# ---- xrdp-chansrv (normally started by sesman) ----
mkdir -p "/run/xrdp/sockdir/$(id -u)"; chmod 700 "/run/xrdp/sockdir/$(id -u)"
# chansrv insists on these being set by its launcher
( cd "$HOME" && exec env XRDP_SESSION=1 XRDP_SOCKET_PATH="/run/xrdp/sockdir/$(id -u)" xrdp-chansrv >"$TMP/chansrv.out" 2>&1 ) &
PIDS+=($!)
CHANPID=$!

# ---- xrdp ----
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/key.pem" -out "$TMP/cert.pem" -days 2 \
        -subj "/CN=remotewm-xrdp-it" >/dev/null 2>&1 || { echo "SKIP: openssl failed"; exit 77; }
start_xrdp() {
  for _ in 1 2 3 4 5; do
    PORT=$((20000 + RANDOM % 20000))
    port_open "$PORT" && continue
    cat > "$TMP/xrdp.ini" <<INI
[Globals]
ini_version=1
fork=false
port=tcp://127.0.0.1:$PORT
tcp_nodelay=true
tcp_keepalive=true
security_layer=tls
crypt_level=high
certificate=$TMP/cert.pem
key_file=$TMP/key.pem
ssl_protocols=TLSv1.2, TLSv1.3
autorun=remotewmvnc
allow_channels=true
allow_multimon=true
bitmap_cache=true
bitmap_compression=true
bulk_compression=true
max_bpp=32
new_cursors=true
use_fastpath=both
hidelogwindow=true
require_credentials=false
enable_token_login=false

[Logging]
LogFile=$TMP/xrdp.log
LogLevel=INFO
EnableSyslog=false

[Channels]
rdpdr=true
rdpsnd=true
drdynvc=true
cliprdr=true
rail=false
xrdpvr=false

[remotewmvnc]
name=remotewmvnc
lib=libvnc.so
ip=127.0.0.1
port=$((5900 + DNUM))
username=na
password=$VNCPASS
chansrvport=/run/xrdp/sockdir/$(id -u)/xrdp_chansrv_socket_$DNUM
INI
    xrdp --nodaemon --config "$TMP/xrdp.ini" >"$TMP/xrdp.out" 2>&1 &
    SPID=$!
    for _ in $(seq 1 60); do
      if port_open "$PORT"; then return 0; fi
      kill -0 "$SPID" 2>/dev/null || break
      sleep 0.1
    done
    kill "$SPID" 2>/dev/null
  done
  return 1
}
start_xrdp || { echo "SKIP: could not start xrdp"; cat "$TMP/xrdp.out" "$TMP/xrdp.log" 2>/dev/null | tail -20; exit 77; }
PIDS+=("$SPID")
sleep 0.5
kill -0 "$CHANPID" 2>/dev/null || { echo "SKIP: xrdp-chansrv exited"; cat "$TMP/chansrv.out"; find "$TMP" -name 'xrdp-chansrv*.log' -exec tail -20 {} \; ; exit 77; }

export REMOTEWM_XRDP_HOST=127.0.0.1 REMOTEWM_XRDP_PORT="$PORT" REMOTEWM_XRDP_USER=rws REMOTEWM_XRDP_PASSWORD=unused \
       REMOTEWM_XRDP_DISPLAY="$DISPLAY" REMOTEWM_XRDP_DISPLAY_NUM="$DNUM" REMOTEWM_XRDP_TMP="$TMP" \
       REMOTEWM_XRDP_AUDIO_SOCKET="/run/xrdp/sockdir/$(id -u)/xrdp_chansrv_audio_out_socket_$DNUM"
"$@"
RC=$?
if [ $RC -ne 0 ] && [ $RC -ne 77 ]; then
  echo "---- xrdp log (tail) ----"; tail -40 "$TMP/xrdp.log" 2>/dev/null
  echo "---- chansrv log (tail) ----"; find "$TMP" -name 'xrdp-chansrv*.log' -exec tail -40 {} \; 2>/dev/null; tail -5 "$TMP/chansrv.out" 2>/dev/null
fi
exit $RC
