#!/usr/bin/env bash
# GNOME (Wayland) built-in remote access via gnome-remote-desktop, run as the test user over SSH by
# `scripts/linuxvm.sh gnome access`. stdin: line 1 = the RDP password (the user's password), line 2 = unused.
#  * Desktop sharing (user daemon): shares the logged-in Wayland session; guest port 3389 (host 13393).
#    Credentials live in the user's keyring (libsecret). With autologin the keyring does not exist / is not
#    unlocked by PAM: the first secret write makes gnome-shell ask for a password for a NEW keyring. The host side
#    of `linuxvm.sh gnome access` answers that dialog with real input like an ordinary autologin user would: blank
#    password -> "Store passwords unencrypted?" -> Continue (so it is readable after an unattended reboot).
#  * Remote login (system daemon, headless GDM login sessions): guest port 3390 (host 13395), credentials in the
#    daemon's own store under /var/lib/gnome-remote-desktop (no keyring).
# Note (GNOME 50.2): `grdctl rdp set-credentials` with NO arguments segfaults when stdin is not a terminal;
# `grdctl rdp set-credentials USER` reads the password from stdin and works.
set -euo pipefail
U="${1:-$USER}"
IFS= read -r pw || { echo "no password on stdin" >&2; exit 1; }
export XDG_RUNTIME_DIR="/run/user/$(id -u)" DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$(id -u)/bus"

mkcert() { # dir owner
  local d=$1
  [ -f "$d/rdp-tls.key" ] && return 0
  openssl req -x509 -newkey rsa:3072 -nodes -keyout "$d/rdp-tls.key" -out "$d/rdp-tls.crt" -days 3650 \
    -subj "/CN=rws-gnome.rws.test" -addext "subjectAltName=DNS:rws-gnome,DNS:localhost,IP:127.0.0.1" 2>/dev/null
}

# --- desktop sharing (what Settings > System > Remote Desktop > Desktop Sharing does)
d="$HOME/.local/share/gnome-remote-desktop"; mkdir -p "$d"; mkcert "$d"
grdctl rdp set-tls-key "$d/rdp-tls.key" 2>/dev/null
grdctl rdp set-tls-cert "$d/rdp-tls.crt" 2>/dev/null
grdctl rdp set-port 3389
grdctl rdp disable-port-negotiation
grdctl rdp disable-view-only
[ -d "$HOME/.local/share/keyrings" ] || echo "KEYRING-PROMPT-EXPECTED"
printf '%s\n' "$pw" | timeout 120 grdctl rdp set-credentials "$U"
grdctl rdp enable
systemctl --user enable --now gnome-remote-desktop.service 2>/dev/null
systemctl --user restart gnome-remote-desktop.service

# --- remote login (Settings > System > Remote Desktop > Remote Login; needs admin)
sd=/var/lib/gnome-remote-desktop/.local/share/gnome-remote-desktop
sudo install -d -o gnome-remote-desktop -g gnome-remote-desktop "$sd"
if ! sudo test -f "$sd/rdp-tls.key"; then
  tmp="$(mktemp -d)"; mkcert "$tmp"
  sudo install -o gnome-remote-desktop -g gnome-remote-desktop -m 0600 "$tmp/rdp-tls.key" "$sd/rdp-tls.key"
  sudo install -o gnome-remote-desktop -g gnome-remote-desktop -m 0644 "$tmp/rdp-tls.crt" "$sd/rdp-tls.crt"
  rm -rf "$tmp"
fi
sudo grdctl --system rdp set-tls-key "$sd/rdp-tls.key" 2>/dev/null
sudo grdctl --system rdp set-tls-cert "$sd/rdp-tls.crt" 2>/dev/null
sudo grdctl --system rdp set-port 3390
printf '%s\n' "$pw" | sudo grdctl --system rdp set-credentials "$U"
unset pw
sudo grdctl --system rdp enable
sudo systemctl enable --now gnome-remote-desktop.service 2>/dev/null
sudo systemctl restart gnome-remote-desktop.service
sleep 3
echo "--- desktop sharing (user)"; grdctl status 2>/dev/null | grep -E 'Unit|Status|Port|View|Username|TLS fingerprint'
echo "--- remote login (system)"; sudo grdctl --system status 2>/dev/null | grep -E 'Unit|Status|Port|Username|TLS fingerprint'
ss -ltn | grep -E ':(3389|3390) ' || true
