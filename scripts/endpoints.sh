#!/usr/bin/env bash
# Local RDP/VNC test endpoints (docker containers, ports on 127.0.0.1).
#   scripts/endpoints.sh up | down | status | logs <name> | verify | restart [name]
# See tests/integration/endpoints/README.md.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DIR="$ROOT/tests/integration/endpoints"
OUT="${REMOTEWM_ENDPOINTS_OUT:-$ROOT/build/endpoints}"
PW=rwstest1
compose() { docker compose -f "$DIR/docker-compose.yml" "$@"; }

# name|protocol|host port|user|password|security|native size|root colour|seamless agent host port (- = none)
ENDPOINTS=(
  "vnc-linux|VNC|15901|-|$PW|VncAuth|1920x1080|#1f4e79|15951"
  "vnc-tls|VNC|15902|-|$PW|VeNCrypt X509Vnc/TLSVnc (self-signed)|1920x1080|#5b2a86|15952"
  "vnc-none|VNC|15903|-|-|None|1280x800|#2e6b34|15953"
  "rdp-xrdp|RDP|13389|rws|$PW|TLS (xrdp, self-signed; no NLA)|client-chosen|#8a3b12|-"
  "rdp-shadow|RDP|13390|rws|$PW|NLA/CredSSP (freerdp-shadow, SAM file)|1600x900|#0f6a6a|15960"
)

port_open() { (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null; }

wait_ports() {
  local e name port rc=0
  for e in "${ENDPOINTS[@]}"; do
    IFS='|' read -r name _ port _ <<<"$e"
    for _ in $(seq 1 60); do port_open "$port" && break; sleep 0.5; done
    port_open "$port" || { echo "endpoint $name: 127.0.0.1:$port not accepting connections" >&2; rc=1; }
  done
  return $rc
}

table() {
  local e name proto port user pw sec size colour state sport sm
  printf '%-11s %-5s %-16s %-5s %-9s %-10s %-14s %-8s %-22s %s\n' NAME PROTO HOST:PORT USER PASSWORD STATE SIZE COLOUR SEAMLESS-AGENT SECURITY
  for e in "${ENDPOINTS[@]}"; do
    IFS='|' read -r name proto port user pw sec size colour sport <<<"$e"
    if port_open "$port"; then state=listening; else state=DOWN; fi
    if [ "$sport" = - ]; then sm=-; elif port_open "$sport"; then sm="127.0.0.1:$sport"; else sm="127.0.0.1:$sport DOWN"; fi
    printf '%-11s %-5s %-16s %-5s %-9s %-10s %-14s %-8s %-22s %s\n' "$name" "$proto" "127.0.0.1:$port" "$user" "$pw" "$state" "$size" "$colour" "$sm" "$sec"
  done
  echo "(inside docker network 'remotewm-endpoints': <name>:5901 for VNC, <name>:3389 for RDP, <name>:5950 for the seamless agent)"
}

verify() {
  local rc=0
  mkdir -p "$OUT"
  echo "== VNC (stdlib RFB client on the host) =="
  python3 "$DIR/verify/vnc_check.py" 127.0.0.1 15901 --password "$PW" --expect-security vncauth \
      --expect-size 1920x1080 --expect-colour '#1f4e79' --liveness 2 --png "$OUT/vnc-linux.png" || rc=1
  python3 "$DIR/verify/vnc_check.py" 127.0.0.1 15902 --password "$PW" --expect-security vencrypt \
      --expect-size 1920x1080 --expect-colour '#5b2a86' --liveness 2 --png "$OUT/vnc-tls.png" || rc=1
  python3 "$DIR/verify/vnc_check.py" 127.0.0.1 15903 --expect-security none \
      --expect-size 1280x800 --expect-colour '#2e6b34' --liveness 2 --png "$OUT/vnc-none.png" || rc=1
  echo "-- negative: wrong password must be rejected"
  local neg; neg=$(python3 "$DIR/verify/vnc_check.py" 127.0.0.1 15901 --password wrongpw1 || true)
  if [[ $neg == FAIL*"authentication failed"* ]]; then
    echo "OK   127.0.0.1:15901 rejects a wrong password"; else echo "FAIL 127.0.0.1:15901 wrong-password check: $neg"; rc=1; fi
  echo "== RDP (protocol/TLS probe on the host) =="
  python3 "$DIR/verify/rdp_probe.py" 127.0.0.1 13389 --expect tls || rc=1
  python3 "$DIR/verify/rdp_probe.py" 127.0.0.1 13390 --expect nla || rc=1
  echo "== RDP (xfreerdp3 login under Xvfb, host network, screenshot) =="
  local run=(docker run --rm --network host -u "$(id -u):$(id -g)" -v "$DIR/verify:/verify:ro" -v "$OUT:/out"
             --entrypoint /verify/rdp_login.sh remotewm-endpoints)
  "${run[@]}" 127.0.0.1 13389 rws "$PW" tls '#8a3b12' /out/rdp-xrdp.png || rc=1
  "${run[@]}" 127.0.0.1 13390 rws "$PW" nla '#0f6a6a' /out/rdp-shadow.png || rc=1
  echo "-- negative: wrong password must not reach the desktop"
  if "${run[@]}" 127.0.0.1 13390 rws wrongpw1 nla '#0f6a6a' /out/neg.png >/dev/null 2>&1; then
    echo "FAIL 127.0.0.1:13390 accepted a wrong password"; rc=1; else echo "OK   127.0.0.1:13390 rejects a wrong password"; fi
  rm -f "$OUT/neg.png"
  echo "== Seamless window agents (ADR 0009 v2 checks: window list, focus, per-window streams, input, static keyframe, 2nd controller; ADR 0010 v3 checks) =="
  if [ -x "${REMOTEWM_SEAMLESS_BIN:-$ROOT/build/seamless/bin}/remotewm-seamless-agent" ]; then
    # The agent serves up to four controllers at once (one owns input), so the checks run next to a connected
    # demo core; only if every slot is taken do they fall back to a private agent instance in the container (--exec).
    local e name colour sport title
    for e in "${ENDPOINTS[@]}"; do
      IFS='|' read -r name _ _ _ _ _ _ colour sport <<<"$e"
      [ "$sport" = - ] && continue
      case "$name" in
        vnc-linux) title='LINUX-A' ;; vnc-tls) title='LINUX-B' ;; vnc-none) title='LAB' ;; rdp-shadow) title='LINUX-D' ;;
      esac
      python3 "$DIR/verify/seamless_check.py" 127.0.0.1 "$sport" --exec "remotewm-endpoints-$name-1" \
          --expect-title "$title" --expect-title xclock --expect-title xeyes --focus \
          --per-window --stream-title "$title" --stream-colour "$colour" || rc=1
      # Protocol v3 (ADR 0010, desktop mode): handshake with a client identity, presence, window metadata and
      # icons, the launcher catalogue, refusal of unknown ids, host statistics. Needs one free controller slot.
      python3 "$DIR/verify/seamless_v3_check.py" 127.0.0.1 "$sport" --expect-app debian-xterm.desktop \
          --expect-app remotewm-xclock.desktop --expect-app remotewm-xcalc.desktop || rc=1
      # X server prerequisites of per-window capture and input injection.
      local ext; ext=$(docker exec -u rws -e DISPLAY=:1 "remotewm-endpoints-$name-1" xdpyinfo 2>/dev/null | grep -cE '^ +(Composite|DAMAGE|XFIXES|XTEST|MIT-SHM)$' || true)
      if [ "$ext" = 5 ]; then echo "OK   $name X server has Composite, DAMAGE, XFIXES, XTEST, MIT-SHM"
      else echo "FAIL $name X server lacks one of Composite/DAMAGE/XFIXES/XTEST/MIT-SHM ($ext of 5 present)"; rc=1; fi
    done
  else
    echo "SKIP seamless agents: remotewm-seamless-agent not built (build/seamless/bin); endpoints run without it"
  fi
  echo "screenshots: $OUT"
  [ $rc = 0 ] && echo "ALL ENDPOINTS VERIFIED" || echo "VERIFICATION FAILED"
  return $rc
}

case "${1:-}" in
  up)
    docker build -q -t remotewm-endpoints "$DIR" >/dev/null   # one image shared by all services
    compose up -d --remove-orphans
    wait_ports || { table; exit 1; }
    table ;;
  down)    compose down --remove-orphans ;;
  restart) shift; compose restart "$@"; wait_ports; table ;;
  status)  compose ps --format 'table {{.Service}}\t{{.State}}\t{{.Status}}' || true; echo; table ;;
  logs)    [ $# -ge 2 ] || { echo "usage: $0 logs <name>" >&2; exit 2; }; shift; compose logs --tail "${REMOTEWM_LOG_TAIL:-200}" "$@" ;;
  verify)  wait_ports; verify ;;
  *) echo "usage: $0 up | down | status | logs <name> | verify | restart [name]" >&2; exit 2 ;;
esac
