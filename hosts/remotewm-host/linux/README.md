# remotewm-wayland-agent — KDE Plasma 6 (Wayland) as a tier-1 endpoint (ADR 0015)

The seamless agent for a KDE Plasma 6 Wayland session: the portable remotewm-host engine (`../common`, agent protocol
v1–v3, wire spec of record `libs/seamless/include/remotewm/seamless/protocol.h`) on a KWin backend. On a Linux endpoint
it sits behind `remotewm-companion` exactly like the X11 `remotewm-seamless-agent`: the companion (enrolment, mTLS pins,
scopes, the native stream) tunnels scope `seamless` to the agent's unix socket. Core and shell see an ordinary tier-1
agent.

| Path | What |
|---|---|
| `kwin/…/wayland_client.h` | Wayland connection with KWin's privileged globals: `zkde_screencast_unstable_v1` (window / output / region / virtual-output streams), `org_kde_kwin_fake_input`, outputs, the seat keymap |
| `kwin/…/pipewire_capture.h` | PipeWire consumer of a screencast node: shared-memory buffers only, damage and cursor metadata |
| `kwin/…/kwin_bridge.h` | the KWin script (loaded over `org.kde.KWin /Scripting`) that reports windows / screens over the session bus and runs window commands; screen-lock state; desktop notifications |
| `kwin/…/window_model.h` | KWin state JSON → protocol window model (filtering, frame extents, popups, scale, UUID-derived ids) |
| `kwin/…/key_planner.h` | XKB key planning: keysym → evdev key + Shift / AltGr on the seat's keymap; held-key bookkeeping |
| `agent/kwin_backend.*` | `HostBackend` on the pieces above; `agent/icons.*` theme icons (Qt, SVG); `agent/main.cpp` the program |
| `tools/kwin_probe.cpp` | `remotewm-kwin-probe`: verification tool (captures to PNG, typing, virtual outputs, key→frame latency) |
| `../../../tools/stream-host/kwin_capture.*` | the same KWin capture / input for the native stream (`remotewm-stream-host --display wayland`) |

The plasma-wayland-protocols XML (LGPL-2.1-or-later) is compiled into its own shared library
`libremotewm-kwin-protocols.so` (`lib/` next to `bin/`), see `third_party/plasma-wayland-protocols/README.md`.

## Install on a Plasma machine (per user, no root)

    ~/.local/lib/remotewm/bin/remotewm-wayland-agent install     # desktop files + user unit, enabled and started
    loginctl enable-linger "$USER"                                # the companion runs from boot
    # companion config (~/.config/remotewm-companion/config.json):
    #   "seamless": {"agent_unix_socket": "/run/user/<uid>/remotewm-seamless.sock"},
    #   "stream":   {"enabled": true, "display": "wayland", "udp_port": 0}
    remotewm-companion enrol-code --scopes health,seamless,stream,unlock

`install` writes:

- `~/.local/share/applications/remotewm-wayland-agent.desktop` and `remotewm-stream-host.desktop` with
  `X-KDE-Wayland-Interfaces=org_kde_kwin_fake_input,zkde_screencast_unstable_v1`. KWin grants these two privileged
  globals only to an executable named in such a file (the same mechanism that authorises KRdp, Spectacle and
  xdg-desktop-portal-kde); there is **no consent dialog**, now or after a reboot. The grant follows the binary's path:
  run `install` again after moving it.
- `~/.config/systemd/user/remotewm-wayland-agent.service` (`PartOf` / `WantedBy=graphical-session.target`,
  `Restart=always`, `KillMode=process` so apps started from the RemoteWM launcher survive an agent restart).

`remotewm-wayland-agent uninstall` removes all three. Coexists with KRdp and Krfb.

## Behaviour

- **Windows**: every normal window, dialog and utility of the session, Wayland and XWayland alike, with title, app id,
  desktop entry, pid, size limits, state; menus, combo lists and tooltips as override-redirect popups transient for
  their parent (captured through `stream_region` because KWin's `stream_window` does not serve popups). Ids are derived
  from KWin's window UUID, so they survive an agent restart. Not published: desktop, panels, notifications / OSDs,
  KWin's own windows (the lock screen).
- **Capture**: one `stream_window` per window someone streams, opened on first use and closed after 5 s unused; the
  buffer is KWin's frame (decoration included, grown around open popups) and is cropped to the client area.
- **Input**: `fake_input`; a click first activates (and raises) the target window; keys are planned on the seat's XKB
  keymap (layout 0) with Shift / AltGr synthesised from the keysym (keysyms the layout lacks go through
  `keyboard_keysym`, which KWin maps itself). Not handled: an active Caps Lock (inverts letters), a second layout
  selected at the endpoint.
- **Lock screen**: while kscreenlocker is active, no window pixels are sent and input is refused (`locked`) — KWin would
  stream the windows behind the lock screen. The lock screen itself is shown and unlocked through the native stream
  (controller scope `unlock`).
- **Headless**: with `--virtual-output auto` (default) the agent creates a KWin virtual output (`Virtual-RemoteWM`,
  1920×1080; `--virtual-output WxH` sets the size, `always` / `off`) whenever KWin has no other output, so a Mini PC
  without a monitor has a desktop; it goes away again 5 s after a real output appears.
- **Awareness**: a resident desktop notification ("RemoteWM: remote control active — *laptop* is connected and can see
  and control this desktop") while any controller is attached.
- **Not offered**: protocol v4 (file drag and drop, ADR 0012), cursor shapes over the agent (the stream carries the
  cursor), window icons other than the desktop entry's theme icon.

## Fleet configuration (unattended Mini PCs)

SDDM autologin into Plasma (Wayland), then lock at login (`packaging/remotewm-lock-at-login.desktop` into
`~/.config/autostart/`): the machine is reachable after every boot (agent + companion running, stream available) and
protected by the lock screen, which a controller with scope `unlock` unlocks through the stream. The SDDM greeter
itself (its own `kwin_wayland` as user `sddm`) cannot be reached (ADR 0015 decision 7).

A fixed `stream.udp_port` (needed behind a NAT / port forward) serves one stream session at a time: a second
controller's stream replaces the first one's, and the two keep re-arming. Use `udp_port: 0` (ephemeral) when several
controllers stream the same endpoint.
