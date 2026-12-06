#!/usr/bin/env bash
# XFCE (X11) built-in-style remote access, run as the test user over SSH by `scripts/linuxvm.sh xfce access`.
# stdin: line 1 = the user's login password (unused: xrdp authenticates through PAM against the real account),
#        line 2 = the VNC password (VncAuth, max 8 chars).
#  * xrdp (+ xorgxrdp): a NEW X session per RDP login (not the console), guest port 3389.
#  * x11vnc: shares the autologin console display :0 (what the user sees), guest port 5900, VncAuth.
set -euo pipefail
U="${1:-$USER}"
IFS= read -r _login_pw || true
IFS= read -r vnc_pw || { echo "no VNC password on stdin" >&2; exit 1; }
unset _login_pw

# --- xrdp: the distro default config; PAM checks the account password. TLS with the generated snakeoil cert.
# While the same user is logged in on the console, xfce4-session in the xrdp session finds the console session on
# the shared systemd user D-Bus and exits at once (sesman: "Window manager ... exited quickly"); give the xrdp
# session its own bus. ~/.xsession is only used by xrdp's startwm.sh (lightdm starts xfce.desktop directly).
cat >"$HOME/.xsession" <<'EOF'
unset DBUS_SESSION_BUS_ADDRESS
exec dbus-run-session -- xfce4-session
EOF
sudo systemctl enable --now xrdp.service >/dev/null 2>&1
sudo systemctl is-active xrdp.service >/dev/null && echo "xrdp: active on 3389 ($(xrdp --version 2>/dev/null | head -1))"

# --- x11vnc on the console session.
mkdir -p "$HOME/.vnc" "$HOME/.config/systemd/user" "$HOME/.config/autostart"
umask 077
printf '%s\n' "$vnc_pw" | vncpasswd -f >"$HOME/.vnc/passwd"   # obfuscated VncAuth file; password via stdin only
unset vnc_pw
cat >"$HOME/.config/systemd/user/rws-x11vnc.service" <<'EOF'
[Unit]
Description=x11vnc sharing the XFCE console display (RWS test VM)

[Service]
Environment=DISPLAY=:0
ExecStart=/usr/bin/x11vnc -display :0 -auth %h/.Xauthority -rfbauth %h/.vnc/passwd -rfbport 5900 -forever -shared -xrandr -noxdamage
Restart=always
RestartSec=2
EOF
cat >"$HOME/.config/autostart/rws-x11vnc.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=x11vnc console sharing (RWS test)
Exec=sh -c '[ -n "$XRDP_SESSION" ] || systemctl --user restart rws-x11vnc.service'
NoDisplay=true
EOF
systemctl --user daemon-reload
systemctl --user restart rws-x11vnc.service
sleep 2
systemctl --user is-active rws-x11vnc.service >/dev/null && echo "x11vnc: active on 5900 (console :0, VncAuth)"
ss -ltn | grep -E ':(3389|5900) ' || true
