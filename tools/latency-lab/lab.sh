#!/bin/bash
# Latency lab orchestrator. Runs INSIDE the remotewm-latency-lab container (scripts/latency.sh starts it with
# --cap-add NET_ADMIN in its own network namespace). Everything (remote servers, probe, clients under test,
# remotewm-core/remotewm-shell, harness) lives in this one namespace; client<->server traffic is TCP over `lo`, which is
# where the netem network profiles are applied (X11, core and worker IPC are Unix sockets and are not delayed).
#
# Environment (all optional):
#   OUT        result directory (default /out)
#   LAB_BIN    probe/harness/clockcheck binaries   REMOTEWM_BIN  remotewm-core, remotewm-shell, workers, remotewm, agent
#   PROFILES   "loopback lan wifi-good wifi-bad"   SERVERS "vnc xrdp vnc4k vnc-agent stream"
#              (stream: the vnc desktop plus remotewm-companion with the RemoteWM native stream, ADR 0013; needs the
#              remotewm-stream build and the lab image built FROM remotewm-stream, see scripts/latency.sh)
#   CLIENTS    "local vncviewer xfreerdp remotewm-tiles remotewm-desktop"   SCENARIOS "key motion full anim burst"
#   SAMPLES    per cell (default 500)   ANIM_S (default 20)   REPEAT (runs per cell, default 1)
#   CELLS_FILTER  extended regex on "profile/server/client/scenario" to run a subset
set -u
OUT=${OUT:-/out}
LAB_BIN=${LAB_BIN:?}
REMOTEWM_BIN=${REMOTEWM_BIN:?}
PROFILES=${PROFILES:-"loopback lan wifi-good wifi-bad"}
SERVERS=${SERVERS:-"vnc xrdp vnc4k vnc-agent"}
CLIENTS=${CLIENTS:-"local vncviewer xfreerdp remotewm-tiles remotewm-desktop"}
SCENARIOS=${SCENARIOS:-"key motion full anim burst"}
SAMPLES=${SAMPLES:-500}
ANIM_S=${ANIM_S:-20}
REPEAT=${REPEAT:-1}
CELLS_FILTER=${CELLS_FILTER:-.}
RUN=/run/lab
CDISP=:50          # client display (the "local desktop" of the user)
VDISP=51           # Xvnc display number
mkdir -p "$OUT" "$RUN"
chmod 777 "$RUN"   # not sticky: fs.protected_regular would stop root from reopening the probe user's files
log() { echo "[lab $(date +%T)] $*" | tee -a "$OUT/lab.log" >&2; }

# ---------------------------------------------------------------- lab-only credential (never on a command line)
PWFILE=$RUN/pw
if [ ! -s "$PWFILE" ]; then
  umask 077; head -c 12 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$PWFILE"; umask 022
fi
id rws >/dev/null 2>&1 || useradd -m -s /bin/bash rws
printf 'rws:%s\n' "$(cat "$PWFILE")" | chpasswd

# ---------------------------------------------------------------- network profiles (netem on lo)
net_profile() {
  tc qdisc del dev lo root 2>/dev/null
  case "$1" in
    loopback) ip link set lo mtu 65536 ;;
    lan)       ip link set lo mtu 1500; tc qdisc add dev lo root netem delay 0.2ms 0.05ms distribution normal rate 1gbit limit 10000 ;;
    wifi-good) ip link set lo mtu 1500; tc qdisc add dev lo root netem delay 1.5ms 1ms distribution normal loss 0.1% rate 300mbit limit 10000 ;;
    wifi-bad)  ip link set lo mtu 1500; tc qdisc add dev lo root netem delay 5ms 4ms distribution normal loss 1% rate 50mbit limit 10000 ;;
    *) log "unknown profile $1"; return 1 ;;
  esac
  # lo does GSO/TSO: without this a 64 KiB super-packet would be delayed/lost as one unit
  command -v ethtool >/dev/null && ethtool -K lo tso off gso off gro off >/dev/null 2>&1
  tc qdisc show dev lo | tee -a "$OUT/lab.log" >&2
}
ping_rtt() { # small-packet RTT through the profile, as a sanity check of what netem does
  ping -c 50 -i 0.02 -q 127.0.0.1 2>/dev/null | tail -1
}

# ---------------------------------------------------------------- processes
declare -A PIDS
start() { # start <name> <cmd...>   (own session so the whole group can be killed)
  local name=$1; shift
  setsid "$@" >>"$OUT/proc-$name.log" 2>&1 < /dev/null &
  PIDS[$name]=$!
}
stop() {
  local name pid
  for name in "$@"; do
    pid=${PIDS[$name]:-}
    [ -n "$pid" ] || continue
    kill -TERM -- "-$pid" 2>/dev/null; kill -TERM "$pid" 2>/dev/null
    for _ in $(seq 1 30); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
    kill -KILL -- "-$pid" 2>/dev/null
    unset "PIDS[$name]"
  done
}
wait_sock() { for _ in $(seq 1 100); do [ -S "/tmp/.X11-unix/X${1#:}" ] && return 0; sleep 0.1; done; return 1; }
wait_port() { for _ in $(seq 1 100); do (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null && return 0; sleep 0.1; done; return 1; }

# ---------------------------------------------------------------- probe supervision
# Each remote display runs a supervisor loop that (re)starts the probe in the mode named in $RUN/<disp>.mode.
probe_loop() { # probe_loop <display> <logdir-file>  (run as the display owner)
  local d=$1 tag=${1#:}
  while :; do
    local mode geom
    mode=$(cat "$RUN/probe-$tag.mode" 2>/dev/null || echo key)
    geom=$(cat "$RUN/probe-$tag.geom" 2>/dev/null || true)
    DISPLAY=$d "$LAB_BIN/remotewm-latency-probe" --mode "$mode" --log "$RUN/probe-$tag.log" --layout "$RUN/probe-$tag.layout" \
        ${geom:+--geometry "$geom"} --title "remotewm-latency-probe"
    sleep 0.2
  done
}
export -f probe_loop
export RUN LAB_BIN
set_probe() { # set_probe <display> <mode> [geometry]
  local tag=${1#:}
  echo "$2" > "$RUN/probe-$tag.mode"; echo "${3:-}" > "$RUN/probe-$tag.geom"
  rm -f "$RUN/probe-$tag.layout"; : > "$RUN/probe-$tag.log"; chmod 666 "$RUN/probe-$tag.log" "$RUN/probe-$tag.mode" "$RUN/probe-$tag.geom"
  pkill -f "remotewm-latency-probe.*probe-$tag.log" 2>/dev/null
  for _ in $(seq 1 100); do [ -s "$RUN/probe-$tag.layout" ] && return 0; sleep 0.1; done
  log "probe on $1 did not come up (no session yet?)"; return 1
}

# ---------------------------------------------------------------- remote servers
SERVER_DISP=   # display the probe runs on for the current server
server_up() {
  case "$1" in
    vnc|vnc4k|vnc-agent|stream)
      local geom=1920x1080; [ "$1" = vnc4k ] && geom=3840x2160
      rm -f /tmp/.X$VDISP-lock /tmp/.X11-unix/X$VDISP
      start xvnc runuser -u rws -- Xvnc :$VDISP -geometry $geom -depth 24 -rfbport 5901 -localhost=1 \
          -SecurityTypes None -AlwaysShared=1 -AcceptSetDesktopSize=0 -desktop LATENCY-LAB
      wait_sock :$VDISP || { log "Xvnc failed"; return 1; }
      start wm-$VDISP runuser -u rws -- env DISPLAY=:$VDISP openbox
      SERVER_DISP=:$VDISP
      if [ "$1" = vnc-agent ]; then
        start agent runuser -u rws -- env DISPLAY=:$VDISP "$REMOTEWM_BIN/remotewm-seamless-agent" --listen-tcp 5951
        wait_port 5951 || log "seamless agent not listening"
      fi
      if [ "$1" = stream ]; then
        # The endpoint's companion with the native stream of this display (one remotewm-stream-host per session).
        mkdir -p "$RUN/companion-state"; chown remotewm "$RUN/companion-state"
        printf '{"name":"lab-host","listen_address":"127.0.0.1","port":47810,"stream":{"enabled":true,"display":":%s","max_fps":%s}}\n' \
            "$VDISP" "${STREAM_MAX_FPS:-60}" > "$RUN/companion.json"; chmod 644 "$RUN/companion.json"
        start companion runuser -u rws -- "$REMOTEWM_BIN/remotewm-companion" run --config "$RUN/companion.json" --state-dir "$RUN/companion-state"
        wait_port 47810 || log "companion not listening"
      fi
      echo key > "$RUN/probe-$VDISP.mode"; echo "" > "$RUN/probe-$VDISP.geom"
      start probe-$VDISP runuser -u rws -- bash -c "probe_loop :$VDISP"
      wait_port 5901 ;;
    xrdp)
      mkdir -p /run/dbus /run/xrdp /var/run/xrdp; rm -f /run/dbus/pid /run/xrdp/*.pid /var/run/xrdp*.pid
      dbus-daemon --system --fork 2>/dev/null || true
      if [ ! -f /etc/xrdp/lab-cert.pem ]; then
        openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj '/CN=latency-lab' \
            -keyout /etc/xrdp/lab-key.pem -out /etc/xrdp/lab-cert.pem 2>/dev/null
        chmod 644 /etc/xrdp/lab-cert.pem /etc/xrdp/lab-key.pem
        sed -i -e 's/^security_layer=.*/security_layer=tls/' -e 's#^certificate=.*#certificate=/etc/xrdp/lab-cert.pem#' \
               -e 's#^key_file=.*#key_file=/etc/xrdp/lab-key.pem#' -e 's/^autorun=.*/autorun=Xorg/' /etc/xrdp/xrdp.ini
        sed -i -e 's/^EnableSyslog=.*/EnableSyslog=false/' /etc/xrdp/xrdp.ini /etc/xrdp/sesman.ini
        # the session: openbox + the probe supervisor on whatever display sesman assigned
        cat > /etc/xrdp/startwm.sh <<'EOS'
#!/bin/bash
echo "$DISPLAY" > /run/lab/xrdp-display
openbox &
exec bash -c "probe_loop $DISPLAY"
EOS
        chmod 755 /etc/xrdp/startwm.sh
      fi
      # sesman starts the session with a clean environment: hand the probe loop over through a file
      declare -f probe_loop > /run/lab/probe_loop.sh
      sed -i 's#^exec bash -c "probe_loop $DISPLAY"#. /run/lab/probe_loop.sh; RUN=/run/lab LAB_BIN='"$LAB_BIN"'; export RUN LAB_BIN; probe_loop "$DISPLAY"#' /etc/xrdp/startwm.sh
      echo key > "$RUN/probe-xrdp.mode"
      start sesman xrdp-sesman --nodaemon
      sleep 1
      start xrdp xrdp --nodaemon
      wait_port 3389 ;;
    *) log "unknown server $1"; return 1 ;;
  esac
}
server_down() {
  stop agent companion probe-$VDISP wm-$VDISP xvnc xrdp sesman
  pkill -f remotewm-stream-host 2>/dev/null
  pkill -f remotewm-latency-probe 2>/dev/null; pkill -u rws 2>/dev/null; sleep 0.5
}
server_port() { case "$1" in xrdp) echo 3389 ;; *) echo 5901 ;; esac; }
server_proto() { case "$1" in xrdp) echo rdp ;; *) echo vnc ;; esac; }
# The probe display of the current server (xrdp: assigned by sesman at the first login).
probe_tag() {
  case "$1" in
    xrdp) local d; d=$(cat "$RUN/xrdp-display" 2>/dev/null); echo "${d#:}" ;;
    *) echo $VDISP ;;
  esac
}

# ---------------------------------------------------------------- clients under test
client_screen() { case "$1" in vnc4k) echo 4480x2520 ;; *) echo 2560x1440 ;; esac; }
client_up() { # client_up <client> <server>
  local c=$1 s=$2 port; port=$(server_port "$s")
  rm -f /tmp/.X50-lock /tmp/.X11-unix/X50
  start xvfb-client Xvfb $CDISP -screen 0 "$(client_screen "$s")x24" -nolisten tcp -noreset
  wait_sock $CDISP || return 1
  local size=1920x1080; [ "$s" = vnc4k ] && size=3840x2160
  case "$c" in
    local)
      echo key > "$RUN/probe-50.mode"; echo "" > "$RUN/probe-50.geom"
      [ "$s" = vnc-agent ] && echo 800x600+100+100 > "$RUN/probe-50.geom"
      [ "$s" = vnc4k ] && echo 3840x2160+0+0 > "$RUN/probe-50.geom"
      [ "$s" = vnc ] || [ "$s" = xrdp ] && echo 1920x1080+0+0 > "$RUN/probe-50.geom"
      start probe-50 bash -c "probe_loop $CDISP" ;;
    vncviewer)
      start vncviewer env DISPLAY=$CDISP HOME=$RUN/home-vnc xtigervncviewer 127.0.0.1::$port \
          -Shared=1 -PointerEventInterval=0 -RemoteResize=0 -AcceptClipboard=0 -SendClipboard=0 -SendPrimary=0 -geometry +0+0 ;;
    xfreerdp)
      mkdir -p "$RUN/home-rdp"
      # credentials via stdin (/from-stdin:force), never on the command line
      ( printf '%s\n' "$(cat "$PWFILE")" ) > "$RUN/rdp-stdin"
      start xfreerdp bash -c "exec env DISPLAY=$CDISP HOME=$RUN/home-rdp xfreerdp3 /v:127.0.0.1:$port /u:remotewm /from-stdin:force \
          /cert:ignore /size:$size /bpp:32 -clipboard /log-level:INFO -grab-keyboard +gfx < $RUN/rdp-stdin" ;;
    remotewm-tiles|remotewm-desktop)
      local st=$RUN/remotewm-$c; rm -rf "$st"; mkdir -p "$st/data" "$st/rt"; chmod 700 "$st/rt"
      export REMOTEWM_RUNTIME_DIR=$st/rt XDG_RUNTIME_DIR=$st/rt HOME=$st XDG_CONFIG_HOME=$st/config
      start remotewm-core env ${REMOTEWM_CORE_ENV:-} "$REMOTEWM_BIN/remotewm-core" --data-dir "$st/data" --vault-sealer insecure-dev-file
      for _ in $(seq 1 100); do "$REMOTEWM_BIN/remotewm" status >/dev/null 2>&1 && break; sleep 0.1; done
      local extra=()
      if [ "$(server_proto "$s")" = vnc ]; then
        extra=(--mode console-mirror --trust-zone lab --allow-unencrypted --option vnc.allow_none=1)
        [ "$s" = vnc-agent ] && extra=(--mode console-mirror --trust-zone lab --allow-unencrypted --option vnc.allow_none=1,seamless_agent=tcp:5951)
      else
        extra=(--mode session --username rws --trust-zone lab)
      fi
      if [ "$s" = stream ]; then  # enrol the endpoint's companion with scope stream; VNC stays the fallback
        local code; code=$(runuser -u rws -- "$REMOTEWM_BIN/remotewm-companion" enrol-code --scopes health,stream --config "$RUN/companion.json" \
            --state-dir "$RUN/companion-state" 2>/dev/null | sed -n -E 's/.*valid [0-9]+ s\): ([^ ]+).*/\1/p')
        printf '%s\n' "$code" | "$REMOTEWM_BIN/remotewm" companion enrol 127.0.0.1:47810 --code-stdin --scopes health,stream --name lab-host \
            >>"$OUT/proc-remotewm-cli.log" 2>&1 || log "companion enrol failed"
        extra+=(--companion lab-host)
      fi
      "$REMOTEWM_BIN/remotewm" endpoint add --name lab --protocol "$(server_proto "$s")" --host 127.0.0.1 --port "$port" --slot 1 --os linux "${extra[@]}" >>"$OUT/proc-remotewm-cli.log" 2>&1
      [ "$(server_proto "$s")" = rdp ] && "$REMOTEWM_BIN/remotewm" credential set lab --password-stdin < "$PWFILE" >>"$OUT/proc-remotewm-cli.log" 2>&1
      "$REMOTEWM_BIN/remotewm" endpoint connect lab >>"$OUT/proc-remotewm-cli.log" 2>&1 || log "remotewm endpoint connect returned $?"
      [ "$s" = stream ] && { sleep 2; "$REMOTEWM_BIN/remotewm" endpoint show lab >>"$OUT/proc-remotewm-cli.log" 2>&1; }
      local mode=tiles; [ "$c" = remotewm-desktop ] && mode=desktop
      # identity review (RDP TLS, trust on first use) is answered through the shell's script interface
      start remotewm-shell env DISPLAY=$CDISP QT_QPA_PLATFORM=xcb LANG=C.UTF-8 ${REMOTEWM_SHELL_ENV:-} "$REMOTEWM_BIN/remotewm-shell" --mode $mode \
          --size "$(client_screen "$s")" --config "$st/shell.json" ${REMOTEWM_SHELL_ARGS:-}
      if [ "$(server_proto "$s")" = rdp ]; then
        # first connection to the self-signed lab server: click the blocking overlay (= review), then T (trust)
        local sw=$(client_screen "$s"); sleep 5
        DISPLAY=$CDISP xdotool mousemove $(( ${sw%x*} / 2 )) $(( ${sw#*x} / 2 + 15 )) click 1; sleep 1.5
        DISPLAY=$CDISP xdotool key t; sleep 4
      fi
      unset REMOTEWM_RUNTIME_DIR XDG_RUNTIME_DIR ;;
  esac
  sleep "${CLIENT_SETTLE_S:-3}"
}
client_down() {
  stop vncviewer xfreerdp remotewm-shell remotewm-core probe-50 xvfb-client
  pkill -f "remotewm-(vnc|rdp|stream)-worker" 2>/dev/null; pkill -f probe-50.log 2>/dev/null; sleep 0.3
}
client_ok_for_server() { # which client/server pairs make sense
  case "$1/$2" in
    local/xrdp) return 1 ;; local/*) return 0 ;;
    xfreerdp/xrdp|remotewm-tiles/xrdp) return 0 ;;
    vncviewer/vnc|vncviewer/vnc4k|vncviewer/vnc-agent|remotewm-tiles/vnc|remotewm-tiles/vnc4k|remotewm-tiles/stream) return 0 ;;
    remotewm-desktop/vnc-agent) return 0 ;;
    *) return 1 ;;
  esac
}
scenario_ok() { # full-screen change is only meaningful on the 4K and 1080p servers; vnc4k only runs full + key
  case "$1/$2" in
    vnc4k/key|vnc4k/full) return 0 ;; vnc4k/*) return 1 ;;
    *) return 0 ;;
  esac
}

cpu_snapshot() { awk '/^cpu /{print $2+$3+$4+$6+$7+$8, $5}' /proc/stat; }

run_cell() { # run_cell <profile> <server> <client> <scenario> <rep>
  local p=$1 s=$2 c=$3 sc=$4 r=$5 dir="$OUT/cells/$1/$2/$3/$4/r$5"
  mkdir -p "$dir"
  local tag disp
  if [ "$c" = local ]; then tag=50; else tag=$(probe_tag "$s"); fi
  [ -n "$tag" ] || { for _ in $(seq 1 150); do tag=$(probe_tag "$s"); [ -n "$tag" ] && break; sleep 0.2; done; }
  [ -n "$tag" ] || { log "no probe display for $s"; echo '{"error":"no probe display"}' > "$dir/meta.json"; return 1; }
  disp=:$tag
  local mode=$sc; [ "$sc" = burst ] && mode=key
  local geom=""
  [ "$s" = vnc-agent ] && geom=800x600+100+100
  [ "$c" = local ] && geom=$(cat "$RUN/probe-50.geom")
  set_probe "$disp" "$mode" "$geom" || true
  local click=(); case "$c" in remotewm-*) click=(--click) ;; esac
  local before after l1 l2; before=$(cpu_snapshot); l1=$(cut -d' ' -f1-3 /proc/loadavg)
  local t0; t0=$(date +%s.%N)
  DISPLAY=$CDISP timeout 900 "$LAB_BIN/remotewm-latency-harness" --scenario "$sc" --layout "$RUN/probe-$tag.layout" \
      --out "$dir/samples.csv" --meta "$dir/harness.json" --samples "$SAMPLES" --anim-s "$ANIM_S" "${click[@]}" \
      2> "$dir/harness.log"
  local rc=$?
  after=$(cpu_snapshot); l2=$(cut -d' ' -f1-3 /proc/loadavg)
  cp "$RUN/probe-$tag.log" "$dir/probe.log" 2>/dev/null
  read -r b1 i1 <<<"$before"; read -r b2 i2 <<<"$after"
  local busy; busy=$(awk -v b1="$b1" -v i1="$i1" -v b2="$b2" -v i2="$i2" 'BEGIN{d=(b2-b1)+(i2-i1); printf "%.3f", (d>0?(b2-b1)/d:0)}')
  printf '{"profile":"%s","server":"%s","client":"%s","scenario":"%s","rep":%s,"harness_rc":%d,"loadavg_before":"%s","loadavg_after":"%s","host_cpu_busy":%s,"started":%s,"duration_s":%s,"nproc":%s}\n' \
      "$p" "$s" "$c" "$sc" "$r" "$rc" "$l1" "$l2" "$busy" "$t0" "$(awk -v a="$t0" -v b="$(date +%s.%N)" 'BEGIN{printf "%.1f", b-a}')" "$(nproc)" > "$dir/meta.json"
  log "cell $p/$s/$c/$sc r$r rc=$rc load $l1 -> $l2 cpu_busy $busy $(tail -1 "$dir/harness.log")"
}

# ---------------------------------------------------------------- main
[ "${LAB_SOURCE_ONLY:-0}" = 1 ] && return 0
trap 'client_down; server_down; tc qdisc del dev lo root 2>/dev/null' EXIT
log "lab start: profiles=[$PROFILES] servers=[$SERVERS] clients=[$CLIENTS] scenarios=[$SCENARIOS] samples=$SAMPLES"
{ echo "kernel $(uname -r)"; nproc; cat /proc/loadavg; } > "$OUT/env.txt"
for p in $PROFILES; do
  net_profile "$p" || continue
  echo "$p $(ping_rtt)" >> "$OUT/ping.txt"
  for s in $SERVERS; do
    srv_up=0
    for c in $CLIENTS; do
      client_ok_for_server "$c" "$s" || continue
      # the local baseline has no network: run it once, under the first profile only
      if [ "$c" = local ] && [ "$p" != "$(echo $PROFILES | cut -d' ' -f1)" ]; then continue; fi
      want=0
      for sc in $SCENARIOS; do scenario_ok "$s" "$sc" && [[ "$p/$s/$c/$sc" =~ $CELLS_FILTER ]] && want=1; done
      [ $want = 1 ] || continue
      if [ $srv_up = 0 ] && [ "$c" != local ]; then server_up "$s" || { log "server $s failed"; break; }; srv_up=1; fi
      log "client $c on $s ($p)"
      client_up "$c" "$s" || { log "client $c failed"; client_down; continue; }
      for sc in $SCENARIOS; do
        scenario_ok "$s" "$sc" || continue
        [[ "$p/$s/$c/$sc" =~ $CELLS_FILTER ]] || continue
        for r in $(seq 1 "$REPEAT"); do run_cell "$p" "$s" "$c" "$sc" "$r"; done
      done
      client_down
    done
    [ $srv_up = 1 ] && server_down
  done
done
log "lab done"
