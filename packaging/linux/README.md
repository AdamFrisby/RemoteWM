# Linux packaging

Primary target: Ubuntu/Kubuntu-class on Wayland (design 35.1). Native `.deb` first; RPM/AppImage later.
Flatpak is deliberately not the only channel (global input and shell integration are constrained).

| File | Install location |
|---|---|
| `remotewm-shell.desktop` | `/usr/share/applications/` |
| `autostart/remotewm-shell.desktop` | `/etc/xdg/autostart/` (optional) |
| `systemd/remotewm-core.service` | `/usr/lib/systemd/user/` |
| `session/remotewm-shell.desktop` | `/usr/share/wayland-sessions/` (appliance mode, requires `cage`) |
| `remotewm-shell-session` | `/usr/bin/` |

Status: unpackaged drafts; no `.deb` is built yet and none of this has been tested on a display manager.
