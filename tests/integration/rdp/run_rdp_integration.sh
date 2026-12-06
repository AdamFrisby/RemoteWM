#!/usr/bin/env bash
# Starts Xvfb + freerdp-shadow-cli (NLA, throwaway SAM user) and runs the engine integration
# tests against it. Usage: run_rdp_integration.sh <test-binary> [gtest args...]
# Everything lives in a temp dir; no root needed. REMOTEWM_RDP_KEEP=1 keeps logs.
set -u
BIN="$1"; shift
for tool in Xvfb freerdp-shadow-cli winpr-hash xdotool xev; do
  command -v "$tool" >/dev/null || { echo "SKIP: $tool not available"; exit 77; }
done
TMP="$(mktemp -d /tmp/remotewm-rdp-it.XXXXXX)"
export REMOTEWM_RUNTIME_DIR="$TMP/remotewm"
export HOME="$TMP/home" XDG_CONFIG_HOME="$TMP/home/.config" XDG_RUNTIME_DIR="$TMP/run"
mkdir -p "$HOME" "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
PIDS=()
cleanup() {
  for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done
  wait 2>/dev/null
  if [ "${REMOTEWM_RDP_KEEP:-0}" = 1 ]; then echo "logs kept in $TMP"; else rm -rf "$TMP"; fi
}
trap cleanup EXIT

USERNAME=rwstest
PASSWORD="it-$(head -c 9 /dev/urandom | base64 | tr -dc 'A-Za-z0-9')"
winpr-hash -u "$USERNAME" -p "$PASSWORD" -f sam > "$TMP/sam" || { echo "winpr-hash failed"; exit 1; }

start_x() {
  for _ in 1 2 3 4 5; do
    DNUM=$((100 + RANDOM % 400))
    [ -e "/tmp/.X11-unix/X$DNUM" ] && continue
    Xvfb ":$DNUM" -screen 0 1024x768x24 -nolisten tcp >"$TMP/xvfb.log" 2>&1 &
    XPID=$!
    for _ in $(seq 1 50); do
      [ -e "/tmp/.X11-unix/X$DNUM" ] && { PIDS+=("$XPID"); export DISPLAY=":$DNUM"; return 0; }
      kill -0 "$XPID" 2>/dev/null || break
      sleep 0.1
    done
  done
  return 1
}
start_x || { echo "could not start Xvfb"; cat "$TMP/xvfb.log"; exit 1; }
[ -x "${REMOTEWM_X11_SOLID_ROOT:-}" ] || { echo "REMOTEWM_X11_SOLID_ROOT helper not set"; exit 1; }
"$REMOTEWM_X11_SOLID_ROOT" 3366cc
stdbuf -oL xev -geometry 300x200+40+40 >"$TMP/xev.log" 2>&1 &
PIDS+=($!)

start_server() {
  for _ in 1 2 3 4 5; do
    PORT=$((20000 + RANDOM % 20000))
    freerdp-shadow-cli "/port:$PORT" /bind-address:127.0.0.1 "/sam-file:$TMP/sam" /sec:nla \
        >"$TMP/shadow.log" 2>&1 &
    SPID=$!
    for _ in $(seq 1 60); do
      if (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null; then return 0; fi
      kill -0 "$SPID" 2>/dev/null || break
      sleep 0.1
    done
    kill "$SPID" 2>/dev/null
  done
  return 1
}
start_server || { echo "could not start freerdp-shadow-cli"; cat "$TMP/shadow.log"; exit 1; }
PIDS+=("$SPID")
sleep 0.5

export REMOTEWM_RDP_TEST_HOST=127.0.0.1 REMOTEWM_RDP_TEST_PORT="$PORT" REMOTEWM_RDP_TEST_USER="$USERNAME" \
       REMOTEWM_RDP_TEST_PASSWORD="$PASSWORD" REMOTEWM_RDP_TEST_SERVER_PID="$SPID" REMOTEWM_RDP_TEST_XEV_LOG="$TMP/xev.log"
"$BIN" "$@"
RC=$?
if [ $RC -ne 0 ]; then echo "---- shadow server log (tail) ----"; tail -40 "$TMP/shadow.log"; fi
exit $RC
