#!/usr/bin/env bash
# End-to-end demo against the dockerised test endpoints (tests/integration/endpoints).
#   scripts/demo.sh up      build, start endpoints + rws-core (isolated demo state), add + connect endpoints
#   scripts/demo.sh shell   launch rws-shell on your desktop attached to the demo core
#   scripts/demo.sh down    stop the demo core (endpoints: scripts/endpoints.sh down)
# Demo state is isolated from your real profile: its own data dir, runtime dir and an
# UNPROTECTED dev vault sealer. Never use --vault-sealer insecure-dev-file for real credentials.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$(readlink -f "$ROOT/build")/all"       # real path: build/ may be a symlink to another drive
BIN="$BUILD/bin"
STATE="$(readlink -f "$ROOT/build")/demo"
export RWS_RUNTIME_DIR="/tmp/rws-demo-$(id -u)"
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

case "${1:-up}" in
  up)
    build
    "$ROOT/scripts/endpoints.sh" up
    mkdir -p "$STATE/data" "$RWS_RUNTIME_DIR"; chmod 700 "$RWS_RUNTIME_DIR"
    if ! rws status >/dev/null 2>&1; then
      nohup "$BIN/rws-core" --data-dir "$STATE/data" --vault-sealer insecure-dev-file >"$STATE/core.log" 2>&1 &
      for _ in $(seq 1 50); do rws status >/dev/null 2>&1 && break; sleep 0.1; done
    fi
    add linux-a vnc 15901 1 --mode console-mirror --trust-zone personal --allow-unencrypted --option seamless_agent=tcp:15951
    add linux-b vnc 15902 2 --mode console-mirror --trust-zone work --option seamless_agent=tcp:15952
    add lab     vnc 15903 3 --mode console-mirror --trust-zone lab --allow-unencrypted --option vnc.allow_none=1,seamless_agent=tcp:15953
    add linux-c rdp 13389 4 --mode session --username rws --trust-zone work
    add rdp-shadow rdp 13390 5 --mode current-session-share --username rws --trust-zone personal --option seamless_agent=tcp:15960
    for e in linux-a linux-b lab linux-c rdp-shadow; do rws endpoint connect "$e" || true; done
    sleep 2; rws endpoint list
    echo; echo "Self-signed test certificates need a one-time identity review in the shell (trust on first use)."
    echo "Next: scripts/demo.sh shell      (Leader = Ctrl+Space; then 1-5 focus, Tab overview, : palette, X seamless windows)"
    ;;
  shell) exec "$BIN/rws-shell" "${@:2}" ;;
  status) rws status; rws endpoint list ;;
  down) pkill -u "$(id -u)" -f "$BIN/rws-core" || true ;;
  *) echo "usage: $0 up|shell|status|down" >&2; exit 2 ;;
esac
