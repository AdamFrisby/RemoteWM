# Linux packaging

Primary target: Ubuntu/Kubuntu-class on Wayland (design 35.1). Native `.deb` first; RPM/AppImage later.
Flatpak is deliberately not the only channel (global input and shell integration are constrained).

| File | Install location |
|---|---|
| `rws-shell.desktop` | `/usr/share/applications/` |
| `autostart/rws-shell.desktop` | `/etc/xdg/autostart/` (optional) |
| `systemd/rws-core.service` | `/usr/lib/systemd/user/` |
| `session/rws-shell.desktop` | `/usr/share/wayland-sessions/` (appliance mode, requires `cage`) |
| `rws-shell-session` | `/usr/bin/` |

Status: unpackaged drafts; no `.deb` is built yet and none of this has been tested on a display manager.
