#!/usr/bin/env bash
# Runs remotewm-seamless-agent inside the test user's graphical session of a RemoteWM Linux test VM.
#   agent-session.sh install   (over SSH, by scripts/linuxvm.sh <vm> agent) write + start the user units
#   agent-session.sh env       print the X display/auth the agent will use
#   agent-session.sh status | logs | stop
#
# The agent binds guest 127.0.0.1:5951 only (by design); a socat relay publishes it on guest port 5950, which
# QEMU forwards to host 127.0.0.1:1345x. This is a TEST FIXTURE: the agent is unauthenticated, and only the host's
# loopback can reach the forwarded port (user-mode networking). Real deployments use the companion's mTLS tunnel.
#
# The X display comes from the session: on XFCE the Xorg server (:0), on Plasma/GNOME Wayland XWayland
# (KWin and Mutter export DISPLAY/XAUTHORITY into the systemd user environment).
set -euo pipefail
LIB="$HOME/.local/lib/remotewm"
UNITS="$HOME/.config/systemd/user"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=$XDG_RUNTIME_DIR/bus}"

session_env() { # DISPLAY / XAUTHORITY of the graphical session
  local env d a s
  # An X11 console session (XFCE): its seat0 session names the display. xrdp sessions of the same user can
  # overwrite DISPLAY in the systemd user environment, so this comes first.
  for s in $(loginctl list-sessions --no-legend | awk -v u="$(id -un)" '$3==u && $4=="seat0"{print $1}'); do
    if [ "$(loginctl show-session "$s" -p Type --value)" = x11 ]; then
      d="$(loginctl show-session "$s" -p Display --value)"; a="$HOME/.Xauthority"
      [ -n "$d" ] && { echo "DISPLAY=$d"; echo "XAUTHORITY=$a"; return; }
    fi
  done
  env="$(systemctl --user show-environment 2>/dev/null || true)"
  d="$(sed -n 's/^DISPLAY=//p' <<<"$env")"; a="$(sed -n 's/^XAUTHORITY=//p' <<<"$env")"
  if [ -z "$d" ]; then # fall back to the session leader's environment
    local pid
    for pid in $(pgrep -u "$(id -u)" -f 'xfce4-session|plasmashell|gnome-shell' || true); do
      d="$(tr '\0' '\n' </proc/"$pid"/environ | sed -n 's/^DISPLAY=//p')"
      a="$(tr '\0' '\n' </proc/"$pid"/environ | sed -n 's/^XAUTHORITY=//p')"
      [ -n "$d" ] && break
    done
  fi
  [ -z "$a" ] && [ -f "$HOME/.Xauthority" ] && a="$HOME/.Xauthority"
  echo "DISPLAY=$d"; echo "XAUTHORITY=$a"
}

case "${1:-install}" in
  install)
    # Before the RemoteWM rename the fixture was rws-seamless-agent in ~/.local/lib/rws: stop and remove it once (it
    # holds guest ports 5950/5951).
    if [ -e "$UNITS/rws-seamless-agent.service" ] || [ -d "$HOME/.local/lib/rws" ]; then
      systemctl --user disable --now rws-seamless-agent.service rws-seamless-relay.service 2>/dev/null || true
      rm -f "$UNITS/rws-seamless-agent.service" "$UNITS/rws-seamless-relay.service" \
        "$HOME/.config/autostart/rws-seamless-agent.desktop"
      rm -rf "$HOME/.local/lib/rws"
    fi
    mkdir -p "$UNITS"
    chmod 755 "$LIB/remotewm-seamless-agent"
    session_env >"$LIB/agent.env"
    cat >"$UNITS/remotewm-seamless-agent.service" <<EOF
[Unit]
Description=RemoteWM seamless window agent (test fixture, loopback only)
After=graphical-session.target

[Service]
EnvironmentFile=$LIB/agent.env
ExecStart=$LIB/remotewm-seamless-agent --listen-tcp 5951
Restart=always
RestartSec=2
EOF
    cat >"$UNITS/remotewm-seamless-relay.service" <<'EOF'
[Unit]
Description=RemoteWM test fixture: relay guest port 5950 to the loopback-bound seamless agent

[Service]
ExecStart=/usr/bin/socat TCP-LISTEN:5950,fork,reuseaddr TCP:127.0.0.1:5951
Restart=always
EOF
    # Re-read the session environment and (re)start on every graphical login.
    mkdir -p "$HOME/.config/autostart"
    cat >"$HOME/.config/autostart/remotewm-seamless-agent.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=RemoteWM seamless agent (test)
Exec=$LIB/agent-session.sh autostart
X-GNOME-Autostart-enabled=true
NoDisplay=true
EOF
    "$0" restart
    ;;
  restart)
    session_env >"$LIB/agent.env"
    systemctl --user daemon-reload
    systemctl --user restart remotewm-seamless-agent.service remotewm-seamless-relay.service
    sleep 1; "$0" status
    ;;
  autostart) # from the XDG autostart entry (Plasma/GNOME run it through systemd's xdg-autostart-generator, which
             # mangles shell code in Exec=, so the guard lives here): not in xrdp sessions, after the session is up.
    [ -n "${XRDP_SESSION:-}" ] && exit 0
    sleep 3; exec "$0" restart ;;
  env) session_env ;;
  status) cat "$LIB/agent.env"; systemctl --user --no-pager status remotewm-seamless-agent.service remotewm-seamless-relay.service | grep -E 'Active|Main PID|seamless' || true ;;
  logs) journalctl --user -u remotewm-seamless-agent.service --no-pager -n "${2:-50}" ;;
  stop) systemctl --user stop remotewm-seamless-agent.service remotewm-seamless-relay.service ;;
  *) echo "usage: $0 install|restart|autostart|env|status|logs|stop" >&2; exit 2 ;;
esac
