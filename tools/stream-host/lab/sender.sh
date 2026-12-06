#!/usr/bin/env bash
# Runs INSIDE the lab sender container: one X server (TigerVNC Xvnc :1) serving three remoting stacks at once -
# Xvnc's own RFB server, freerdp-shadow-cli (RDP, NLA) and remotewm-stream-host (started separately by lab.sh) -
# plus remotewm-stream-probe, so every protocol is measured against the same desktop and the same app.
set -euo pipefail
GEOM="${1:-1920x1080}"
K=/mnt/data/RemoteWM/stream/keys
B=/mnt/data/RemoteWM/build/stream/bin
export HOME=/mnt/data/RemoteWM/stream/lab/home
mkdir -p "$HOME/.vnc"
umask 077
vncpasswd -f < "$K/lab-password" > "$HOME/.vnc/passwd"
# NTLM hash for the shadow server's SAM file, computed from the file (the password never reaches argv).
NT=$(iconv -f utf-8 -t utf-16le < "$K/lab-password" | openssl dgst -md4 -provider legacy -provider default | awk '{print $2}')
echo "remotewm:::$NT:::" > "$HOME/shadow.sam"   # winpr-hash -f sam format
Xvnc :1 -geometry "$GEOM" -depth 24 -rfbport 5901 -localhost=0 -SecurityTypes VncAuth -PasswordFile "$HOME/.vnc/passwd" \
     -AlwaysShared=1 -AcceptSetDesktopSize=0 -desktop remotewm-stream-lab >"$HOME/xvnc.log" 2>&1 &
for _ in $(seq 1 100); do [ -S /tmp/.X11-unix/X1 ] && break; sleep 0.1; done
DISPLAY=:1 "$B/remotewm-stream-probe" :1 >"$HOME/probe.log" 2>&1 &
DISPLAY=:1 freerdp-shadow-cli /port:3389 /sam-file:"$HOME/shadow.sam" -sec-tls -sec-rdp >"$HOME/shadow.log" 2>&1 &
echo "sender up: Xvnc :1 $GEOM (5901), freerdp-shadow (3389), probe"
wait -n
