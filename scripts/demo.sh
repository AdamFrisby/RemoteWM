#!/usr/bin/env bash
# End-to-end demo against the dockerised test endpoints (tests/integration/endpoints).
#   scripts/demo.sh up       build, start endpoints + rws-core (isolated demo state), add + connect endpoints
#   scripts/demo.sh shell    launch rws-shell on your desktop attached to the demo core; arguments are passed on,
#                            e.g. `scripts/demo.sh shell --mode desktop` (the window manager of ADR 0010)
#   scripts/demo.sh status | rws <cli args...> | down       (endpoints: scripts/endpoints.sh down)
#
# A SECOND, independent client ("desk", its own rws-core, state, runtime directory, client name and colour)
# attached to the same endpoints, to see desktop mode with two controllers on one set of windows:
#   scripts/demo.sh up2 | shell2 [--mode desktop ...] | status2 | rws2 <cli args...> | down2
#
# Demo state is isolated from your real profile: its own data dir, runtime dir and an
# UNPROTECTED dev vault sealer. Never use --vault-sealer insecure-dev-file for real credentials.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$(readlink -f "$ROOT/build")/all"       # real path: build/ may be a symlink to another drive
BIN="$BUILD/bin"

CMD="${1:-up}"
case "$CMD" in
  *2) N=2; CMD="${CMD%2}"; CLIENT_NAME="${RWS_DEMO_CLIENT2_NAME:-desk}"; CLIENT_COLOR="${RWS_DEMO_CLIENT2_COLOR:-#e0a030}" ;;
  *)  N=;  CLIENT_NAME="${RWS_DEMO_CLIENT_NAME:-laptop}"; CLIENT_COLOR="${RWS_DEMO_CLIENT_COLOR:-#4fb3ff}" ;;
esac
STATE="$(readlink -f "$ROOT/build")/demo$N"
export RWS_RUNTIME_DIR="/tmp/rws-demo$N-$(id -u)"   # sockets only
rws() { "$BIN/rws" "$@"; }

build() {
  "$ROOT/scripts/dev.sh" bash -c "cmake -S '$ROOT' -B '$BUILD' -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DCMAKE_CXX_COMPILER_LAUNCHER=ccache >/dev/null && cmake --build '$BUILD'" | tail -n 2
}

add() { # name proto port slot [extra endpoint-add flags...]
  local name=$1 proto=$2 port=$3 slot=$4; shift 4
  if ! rws endpoint show "$name" >/dev/null 2>&1; then
    rws endpoint add --name "$name" --protocol "$proto" --host 127.0.0.1 --port "$port" --slot "$slot" --os linux "$@"
    printf 'rwstest1\n' | rws credential set "$name" --password-stdin
  fi
}

case "$CMD" in
  up)
    [ -n "$N" ] && [ -x "$BIN/rws-core" ] || build     # the second client reuses the first one's build
    "$ROOT/scripts/endpoints.sh" up
    mkdir -p "$STATE/data" "$RWS_RUNTIME_DIR"; chmod 700 "$RWS_RUNTIME_DIR"
    if ! rws status >/dev/null 2>&1; then
      nohup "$BIN/rws-core" --data-dir "$STATE/data" --vault-sealer insecure-dev-file >"$STATE/core.log" 2>&1 &
      for _ in $(seq 1 50); do rws status >/dev/null 2>&1 && break; sleep 0.1; done
    fi
    # Desktop mode (ADR 0010): how this controller appears to the other clients of an endpoint.
    rws client set-name "$CLIENT_NAME" >/dev/null; rws client set-color "$CLIENT_COLOR" >/dev/null
    add linux-a vnc 15901 1 --mode console-mirror --trust-zone personal --allow-unencrypted --option seamless_agent=tcp:15951
    add linux-b vnc 15902 2 --mode console-mirror --trust-zone work --option seamless_agent=tcp:15952
    add lab     vnc 15903 3 --mode console-mirror --trust-zone lab --allow-unencrypted --option vnc.allow_none=1,seamless_agent=tcp:15953
    add linux-c rdp 13389 4 --mode session --username rws --trust-zone work
    add rdp-shadow rdp 13390 5 --mode current-session-share --username rws --trust-zone personal --option seamless_agent=tcp:15960
    for e in linux-a linux-b lab linux-c rdp-shadow; do rws endpoint connect "$e" || true; done
    sleep 2; rws endpoint list
    echo; echo "Self-signed test certificates need a one-time identity review in the shell (trust on first use)."
    echo "Next: scripts/demo.sh shell$N                  (Leader = Ctrl+Space; then 1-5 focus, Tab overview, : palette, X seamless windows)"
    echo "      scripts/demo.sh shell$N --mode desktop   (window manager for the remote application windows; Leader Shift+D switches)"
    ;;
  shell) exec "$BIN/rws-shell" "${@:2}" ;;
  rws) rws "${@:2}" ;;
  status) rws status; rws client show; rws endpoint list ;;
  down) pkill -u "$(id -u)" -f "$BIN/rws-core --data-dir $STATE/data" || true ;;
  *) echo "usage: $0 up|shell|status|rws|down  (second client: up2|shell2|status2|rws2|down2)" >&2; exit 2 ;;
esac
