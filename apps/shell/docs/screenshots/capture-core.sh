#!/usr/bin/env bash
# Regenerates the core-*.png screenshots: remotewm-shell (offscreen, software scene graph) attached to the demo core
# that `scripts/demo.sh up` starts against the dockerised endpoints (tests/integration/endpoints).
#
#   scripts/demo.sh up
#   apps/shell/docs/screenshots/capture-core.sh [bin-dir]
#
# Environment:
#   REMOTEWM_RUNTIME_DIR      runtime dir of the demo core (default /tmp/remotewm-demo-<uid>, as scripts/demo.sh)
#   IDENTITY=first|changed|none   how the TLS-VNC / RDP identities are accepted (default first: a fresh demo state;
#                        "changed" types REPLACE for endpoints whose containers were recreated since they were pinned)
#   COMPANION=host:port  a running remotewm-companion with a projection provider (e.g. the Xvnc virtual output); with
#   COMPANION_CODE_FILE  a file holding a one-time code from `remotewm-companion enrol-code --scopes health,projection`
#                        the projection screenshots are taken as well (enrol -> list desktops -> publish -> stop).
#   E2E=path.png         also write the five-endpoint overview there (docs/architecture/e2e-demo-five-endpoints.png)
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
BIN="${1:-$(readlink -f "$ROOT/build")/all/bin}"
OUT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export REMOTEWM_RUNTIME_DIR="${REMOTEWM_RUNTIME_DIR:-/tmp/remotewm-demo-$(id -u)}"
export QT_QPA_PLATFORM=offscreen
IDENTITY="${IDENTITY:-first}"
shell() { # name script [args...]: final frame -> $OUT/name.png, STATE lines -> stdout
  local name=$1 script=$2; shift 2
  "$BIN/remotewm-shell" --mode tiles --size 1920x1080 --screenshot "$OUT/$name.png" --after-ms 2500 --script "$script" "$@" 2>&1 | grep '^STATE' | cut -c1-400
}

# ---- server identity review (§15.7): nothing is shown or sent until the identity is accepted ----
if [ "$IDENTITY" != none ]; then
  accept="key T"; [ "$IDENTITY" = changed ] && accept="text REPLACE; key Return"
  steps=""
  for e in linux-b linux-c rdp-shadow; do
    steps="$steps cmd identity.review endpointId=$e; wait 2500;"
    [ "$e" = linux-c ] && steps="$steps shot $OUT/core-identity-review.png;"
    steps="$steps $accept; wait 2500;"
  done
  shell core-identity-accepted "$steps wait 2500"
fi

# ---- five endpoints, one focused ----
shell core-workspace "leader; key 1; wait 800"
[ -n "${E2E:-}" ] && cp "$OUT/core-workspace.png" "$E2E"

# ---- per-window seamless surfaces: two overlapping remote windows, each whole in its own local window ----
# The local windows are created while the remote ones are apart; then the remote clock is moved over the label
# window. core-seamless-desktop.png is the same moment as the desktop tile shows it (one covers the other).
others="linux-b lab linux-c rdp-shadow"   # only linux-a's windows, so that nothing local hides them
for e in $others; do "$BIN/remotewm" endpoint disconnect "$e" >/dev/null 2>&1; done; sleep 1
shell core-seamless-desktop "leader; key X; wait 2500; window linux-a/xclock move 380 70 220 220; wait 2000; \
  activate linux-a/LINUX-A; wait 1200; shot $OUT/core-seamless-real.png; state seamless; leader; key X; wait 1500; leader; key 1; leader; key Return; wait 1200" | grep -o '"pixelSource":"[a-z]*"' | sort | uniq -c
shell core-seamless-restored "leader; key X; wait 2000; window linux-a/xclock move 1659 60 220 220; wait 1500; leader; key X; wait 800" >/dev/null
rm -f "$OUT/core-seamless-restored.png"
for e in $others; do "$BIN/remotewm" endpoint connect "$e" >/dev/null 2>&1; done; sleep 8

# ---- audio (§17): VNC cannot play audio and says so; RDP follows focus; mute all ----
shell core-audio-tmp "leader; key 1; wait 300; cmd audio.pin.toggle; wait 600; leader; key 4; wait 500; cmd audio.mute_all; wait 800; \
  cmd session.inspect; wait 600; shot $OUT/core-audio.png; cmd audio.mute_all; wait 400" >/dev/null
rm -f "$OUT/core-audio-tmp.png"

# ---- clipboard (§16): a local copy pasted into another trust zone needs an explicit yes ----
shell core-clipboard-confirm "clip copied-on-the-controller; wait 500; leader; key 2; wait 400; leader; key V; wait 1500; state clipboard"
"$BIN/remotewm" clipboard clear >/dev/null 2>&1

# ---- add / edit endpoint: RDP gateway + drive redirection ----
tabs() { local n=$1 out=""; while [ "$n" -gt 0 ]; do out="$out key Tab;"; n=$((n - 1)); done; printf '%s' "$out"; }
shell core-endpoint-edit "cmd endpoint.edit endpointId=linux-c; wait 600; $(tabs 10) type rdgw.example.com; $(tabs 5) key Right; wait 300"

# ---- projection (UC-113): enrol the endpoint's companion, list its desktops, publish one as a screen ----
if [ -n "${COMPANION:-}" ] && [ -r "${COMPANION_CODE_FILE:-/nonexistent}" ]; then
  shell core-enrol "cmd session.inspect endpointId=lab; wait 500; key C; wait 600; type $COMPANION; key Tab; type lab-companion; \
    key Tab; key Tab; key Tab; typefile $COMPANION_CODE_FILE; key Return; wait 4000; state enrol"
  shell core-projection-inspector "cmd session.inspect endpointId=lab; wait 500; key Tab; wait 2500; shot $OUT/core-projection-desktops.png; \
    key G; wait 300; key Tab; key Left; shot $OUT/core-projection-publish.png; key Return; wait 6000; state published"
  shell core-projection-live "leader; key 6; wait 600; text hello; wait 1200; state projection"
  shell core-projection-overview "leader; key Space; wait 1000"
  shell core-projection-stopped "leader; key 6; wait 300; cmd projection.stop; wait 2500; cmd session.inspect endpointId=lab; wait 400; key Tab; wait 1200; state stopped"
fi
echo "screenshots in $OUT"
