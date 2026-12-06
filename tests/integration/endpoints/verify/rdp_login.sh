#!/bin/bash
# Runs INSIDE the remotewm-endpoints image (see scripts/endpoints.sh verify):
# logs in with xfreerdp3 under Xvfb, screenshots the client window and checks
# that the expected desktop colour is on screen and that the picture changes.
#   rdp_login.sh HOST PORT USER PASSWORD SEC(tls|nla) EXPECT_COLOUR OUT.png
set -u
HOST=$1; PORT=$2; USR=$3; PW=$4; SEC=$5; COLOUR=$6; OUT=$7
FREERDP=$(command -v xfreerdp3 || command -v xfreerdp) || { echo "FAIL no xfreerdp"; exit 1; }
export HOME=/tmp/rdpverify DISPLAY=:9; mkdir -p "$HOME"
Xvfb :9 -screen 0 1920x1080x24 -nolisten tcp >/dev/null 2>&1 &
for _ in $(seq 1 50); do [ -S /tmp/.X11-unix/X9 ] && break; sleep 0.1; done
"$FREERDP" "/v:$HOST:$PORT" "/u:$USR" "/p:$PW" /cert:ignore "/sec:$SEC" /size:1280x800 /bpp:32 \
    -clipboard /log-level:WARN >"$HOME/freerdp.log" 2>&1 &
CPID=$!
shot() { xwd -root -silent -display :9 2>/dev/null | convert xwd:- "$1" 2>/dev/null; }
frac() { # fraction (per mille) of pixels within fuzz of the expected colour
  convert "$1" -fuzz 4% -fill white -opaque "$COLOUR" -fill black +opaque white \
          -format '%[fx:int(mean*1000)]' info: 2>/dev/null; }
ok=0; f=0
for _ in $(seq 1 30); do
  sleep 1
  kill -0 "$CPID" 2>/dev/null || break
  shot "$OUT" || continue
  f=$(frac "$OUT"); [ "${f:-0}" -ge 300 ] && { ok=1; break; }
done
if [ "$ok" = 1 ]; then
  cp "$OUT" "$HOME/first.png"; sleep 2.2; shot "$OUT"   # keep the later (fully drawn) frame
  if cmp -s "$OUT" "$HOME/first.png"; then live=no; ok=0; else live=yes; fi
  convert "$OUT" -trim +repage "$OUT" 2>/dev/null
  size=$(convert "$OUT" -format '%wx%h' info:)
  [ "$ok" = 1 ] && echo "OK   $HOST:$PORT login user=$USR sec=$SEC client=$(basename "$FREERDP") desktop_colour=$COLOUR coverage=${f}permille changed_after_2s=$live screenshot=$OUT ($size)"
fi
if [ "$ok" != 1 ]; then
  echo "FAIL $HOST:$PORT login user=$USR sec=$SEC colour_coverage=${f}permille client_alive=$(kill -0 "$CPID" 2>/dev/null && echo yes || echo no)"
  tail -15 "$HOME/freerdp.log" | sed 's/^/     /'
fi
kill "$CPID" 2>/dev/null; sleep 0.3; pkill Xvfb 2>/dev/null
[ "$ok" = 1 ]
