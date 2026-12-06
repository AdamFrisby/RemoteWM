#!/usr/bin/env bash
# Soak / robustness harness (docs/testing/soak.md): a RemoteWM controller (remotewm-core + an offscreen
# remotewm-shell) against its own docker endpoints for N hours, with injected faults:
#   - network blips: packet loss 100% in the endpoint's network namespace (tc netem, run from the remotewm-dev
#     image with --net container:<endpoint> --cap-add NET_ADMIN), 15 s or 75 s
#   - endpoint reboots (docker restart)
#   - controller suspend / resume: logind PrepareForSleep(true) ... (false) on a private bus
#     (remotewm-fake-login1), with the endpoints made unreachable while "asleep"
#   - agent restarts (the seamless agent inside the endpoint) and protocol worker crashes (SIGKILL)
#   - core crash + restart (what systemd's Restart=on-failure does), with the shell reconnecting
# and records reconnect times, memory / fd growth of core, shell and workers, and stuck states.
#
#   scripts/soak.sh [--hours 2] [--fault-interval 240] [--out DIR] [--bin DIR] [--no-shell] [--keep]
#
# Defaults: binaries from /mnt/data/RemoteWM/build/kdectl/bin (REMOTEWM_SOAK_BIN), results under
# /mnt/data/RemoteWM/soak/<timestamp>/ (summary.md, summary.json, samples.csv, faults.csv, logs).
# Uses its own containers (remotewm-soak-*), ports (127.0.0.1:259xx), state and runtime dir; never touches the
# shared remotewm-endpoints containers. The endpoints' fixed test password is handed to the CLI on stdin.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
exec python3 -I "$ROOT/tests/soak/soak.py" --root "$ROOT" "$@"
