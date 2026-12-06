#!/usr/bin/env bash
# Client side for the ADR 0014 Windows tests: remotewm-core / shell / CLI in a long-lived remotewm-stream container.
# Used for the ADR 0014 verification (docs/testing/windows-vm.md "Host service"): paths are this default build layout (REMOTEWM_BIN, REMOTEWM_UNLOCK_CLIENT override).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
U="${REMOTEWM_UNLOCK_CLIENT:-/mnt/data/RemoteWM/build/unlock-client}"
BIN="${REMOTEWM_BIN:-/mnt/data/RemoteWM/build/unlock-wtb/bin}"
C=rwm-unlock-client
ex() { docker exec -u "$(id -u):$(id -g)" -e HOME=$ROOT/.cache/home -e REMOTEWM_RUNTIME_DIR=$U/rt -e QT_QPA_PLATFORM=offscreen -i $C bash -c "$*"; }
case "$1" in
  container)
    docker rm -f $C >/dev/null 2>&1 || true
    REMOTEWM_DEV_IMAGE=remotewm-stream REMOTEWM_DOCKER_ARGS="-d --name $C --network host -v /mnt/data/RemoteWM/stream:/mnt/data/RemoteWM/stream" \
      $ROOT/scripts/dev.sh sleep infinity >/dev/null ;;
  core)
    ex "nohup $BIN/remotewm-core --data-dir $U/data --vault-sealer insecure-dev-file >>$U/core.log 2>&1 & for i in \$(seq 1 50); do $BIN/remotewm status >/dev/null 2>&1 && break; sleep 0.1; done; $BIN/remotewm status | head -3" ;;
  cli) shift; ex "$BIN/remotewm $(printf '%q ' "$@")" ;;
  enrol) # code on stdin
    ex "$BIN/remotewm companion enrol 127.0.0.1:13543 --code-stdin --name win11u --scopes ${2:-health,seamless,stream,unlock}" ;;
  shot) # NAME SCRIPT [after-ms]
    ex "$BIN/remotewm-shell --mode desktop --size 1600x1000 --screenshot $U/shots/$2.png --after-ms ${4:-2500} --script $(printf '%q' "$3") 2>&1 | grep '^STATE' | cut -c1-400" || true
    echo $U/shots/$2.png ;;
  shotin) # NAME [after-ms]; script steps on stdin (secrets never on a command line)
    ex "$BIN/remotewm-shell --mode desktop --size 1600x1000 --screenshot $U/shots/$2.png --after-ms ${3:-2500} --script - 2>&1 | grep '^STATE' | cut -c1-300" || true
    echo $U/shots/$2.png ;;
  sh) shift; ex "$*" ;;
esac
