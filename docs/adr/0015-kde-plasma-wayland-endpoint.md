# ADR 0015: KDE Plasma 6 on Wayland as a tier-1 endpoint

Status: accepted (2026-12-07). Builds on ADR 0009/0010 (agent protocol), 0011 (tiers), 0012 (drag and drop), 0013
(native stream), 0014 (unlock). Replaces the "Wayland `remotewm-host` assessment" of `docs/testing/linux-vms.md` for
KDE (that assessment wrongly assumed KWin restricts its privileged globals only for sandboxed clients; see 4).

## Context

The user's fleet is Mini PCs running **KDE Plasma 6 on Wayland**, unattended (nobody sits at them), controlled from a
KDE Wayland desktop and a Windows laptop. Until now such an endpoint got only tier 0: KRdp (H.264-only, portal consent
on every connect) or Krfb (VNC, keys lost, consent after every login), and the X11 agent sees XWayland windows only and
needs an XTEST consent after each login. No per-window Desktop mode, no native stream, no launcher/stats, no unlock.

Requirement: a Plasma Wayland machine becomes a full tier-1 endpoint **without any interactive consent, ever** (after
a one-time install), speaking the existing agent protocol (v3; v4 where possible) so core and shell need no special
cases.

## Evidence (KDE VM: Kubuntu 26.04, Plasma 6.6.7 / KWin 6.6.7 Wayland, SDDM autologin; 2026-12-07)

All checks were made from an SSH shell into the running session with `remotewm-kwin-probe`
(`hosts/remotewm-host/linux/tools/kwin_probe.cpp`) and KWin scripts loaded over D-Bus; screenshots in
`/mnt/data/RemoteWM/kde/`, copies in `docs/testing/evidence/kde-probe-*` (window stream of Kate, popup region,
lock screen through the output stream, headless virtual output, typing through fake_input).

| Question | Answer (verified) |
|---|---|
| Are `zkde_screencast_unstable_v1`, `org_kde_kwin_fake_input`, `org_kde_plasma_window_management` visible to an ordinary client? | **No.** `wayland-info` does not list them. |
| …to a client whose executable is named in a desktop file with `X-KDE-Wayland-Interfaces=`? | **Yes**, at once, also for a **per-user** file in `~/.local/share/applications` (no root, no `kbuildsycoca6` needed): screencast v5, fake_input v6, window management v20. KRdp, Spectacle, plasmashell and xdg-desktop-portal-kde use the same mechanism. |
| Window list incl. menus/popups, geometry, actions? | A KWin script (`org.kde.KWin /Scripting loadScript`) sees every window in `workspace.stackingOrder`: `internalId` (UUID), caption, `resourceClass`, `desktopFileName`, pid, `frameGeometry` / `clientGeometry` (sub-pixel), min/max size, `maximizeMode`, `fullScreen`, `minimized`, `modal`, `transientFor`, `popupWindow` (an open Kate menu is a popup window transient for Kate, with its geometry), XWayland windows alike; `workspace.screens` / `clientArea` give outputs and the work area; `setMaximize`, `closeWindow`, `frameGeometry =`, `workspace.activeWindow =` act. |
| Per-window capture? | `stream_window(uuid)` → PipeWire node; first frame 13–75 ms; buffer = **frame geometry incl. the server-side decoration** (Kate 640×508 for a 640×480 client area 28 px below the frame top) → crop. Same UUID with or without braces. Window streams keep streaming windows on other virtual desktops and behind others. |
| Popups (menus, combo lists, tooltips)? | `stream_window(popup uuid)` **fails** ("Could not find window id"). `stream_region(x, y, w, h)` (v3) of the popup's rectangle works: Kate's File menu, 283×647, first frame 48 ms (`kde-probe-popup-region.png`). |
| Whole desktop for the native stream? | `stream_output(wl_output, metadata)`: 1920×1080 BGRx memfd buffers, cursor as `SPA_META_Cursor` (position + 40×40 bitmap) → local cursor. |
| Input without consent? | `fake_input`: `authenticate` shows **no dialog**; absolute pointer + buttons click; `keyboard_keysym` (v6) typed `Hello World! a>b ~tilde "q" 100% {x}|@#` byte-exact into Kate (KWin adds Shift itself). |
| Lock screen (kscreenlocker)? | `loginctl lock-session 1` → `LockedHint=yes`. **The privileged output stream shows the lock screen** (clock, then the password field after a click) and **fake_input reaches it: the account password typed through fake_input unlocked the session** (`LockedHint=no`). Window streams go on streaming window contents while locked (→ the agent must withhold them itself, 3). |
| Headless (no monitor)? | `stream_virtual_output("RemoteWM", 1600, 900)` adds output `Virtual-RemoteWM-…`; with the physical output disabled (`kscreen-doctor output.Virtual-1.disable`) the virtual output became the whole desktop (panel and all windows moved there, `clientArea` followed); when the virtual output went away kscreen re-enabled the physical one. kded shows a "Display Detected" notification for it. |
| SDDM greeter (Wayland)? | Runs its own `kwin_wayland` as user `sddm`: none of the above reaches it from the user's session. |

## Decisions

1. **Structure: a new `remotewm-wayland-agent` on the portable remotewm-host engine, behind the existing
   remotewm-companion.** `hosts/remotewm-host/linux/` implements `HostBackend` (`backend.h`) for KWin; the agent
   process runs `AgentEngine` (protocol v1–v3, byte-identical behaviour to the X11 reference agent and the Windows /
   macOS hosts: controllers, presence, focus attribution, input arbitration, tiers, flow control, maximise emulation,
   catalogue paging, stats) and listens on a unix socket in `$XDG_RUNTIME_DIR` that `remotewm-companion` tunnels to
   (`"seamless": {"agent_unix_socket": …}`), exactly like the X11 agent. Why not a Wayland mode of
   `remotewm-seamless-agent`: that program is an xcb monolith whose protocol handling would have to be duplicated or
   untangled; the engine already exists, is shared with Windows/macOS (so the wire cannot drift) and its pull model
   ("give me this window's pixels") fits PipeWire streams. Why not an in-process companion like `remotewm-host.exe`:
   on Linux the companion already owns enrolment, the stream service and the ADR 0014 greeter helper and runs from
   boot (linger), while the agent must live inside the graphical session; keeping them apart keeps the security-relevant
   network side unchanged. Core and shell see an ordinary tier-1 agent (`seamless_source = remotewm_host`).

2. **Window model and actions: a KWin script, not `org_kde_plasma_window_management`.** The agent loads a generated
   script through `org.kde.KWin /Scripting` (plugin name `remotewm-agent`; a stale copy from a crashed run is
   unloaded first). The script pushes a JSON snapshot of all windows and screens over the session bus to the agent's
   unique bus name on every relevant signal (window added/removed/activated, caption, geometry, minimised, maximised,
   fullscreen, stacking, attention) and long-polls the agent for commands (`callDBus` with a callback; the agent answers
   after ≤ 20 s or as soon as a command is queued). Commands: activate, raise, close (polite), minimise, maximise,
   restore, fullscreen, set the frame geometry (client rect + decoration margins). Plasma window management offers no
   resize/move/maximise-to-size, no frame/client split and no popups; the script gives all of it with one mechanism and
   needs no extra privilege. The agent accepts updates only from the current owner of `org.kde.KWin`. Published:
   normal windows, dialogs, utilities (desktop, dock, panel, OSD and notification windows are not); popups as
   override-redirect windows transient for their parent. Icons: the window's desktop entry icon (`desktopFileName` →
   catalogue entry → theme icon, rendered by Qt with the KDE/hicolor themes incl. SVG), else the app id as icon name.

3. **Capture: `zkde_screencast_unstable_v1` → PipeWire (memfd/shared memory buffers), not the ScreenCast portal.**
   One `stream_window` per window somebody streams (opened lazily on the first capture, closed after 5 s unused),
   cropped from the frame to the client area; popups through `stream_region` of their rectangle. Only shared-memory
   buffers are negotiated (no DRM modifiers): KWin then renders into memfd buffers and the agent needs no GPU import;
   damage comes from `SPA_META_VideoDamage` when present, else the engine's tile hashing. The portal is rejected for
   tier 1: it asks the user to pick windows in a dialog, has no window list or "all future windows", restore tokens
   are honoured inconsistently (Krfb re-asks after every login), and it cannot run unattended. **While the session is
   locked** (logind `LockedHint`) the agent sends no window pixels and refuses input (`locked`): KWin would otherwise
   keep streaming window contents behind the lock screen.

4. **Input: `org_kde_kwin_fake_input`, privileged through the desktop file — not libei/RemoteDesktop portal, not
   uinput.** Keys: an XKB planner on the seat's keymap (`wl_keyboard.keymap`) finds the keycode and level of the
   keysym and presses the level's modifiers (Shift, AltGr = ISO_Level3_Shift) as evdev keys around it, mirroring the X11
   agent's rules (controller-held Control/Alt/Super around the press, Shift from the keysym for characters, releases by
   physical code, everything released when the injecting client changes); keysyms the layout lacks go through
   `keyboard_keysym` (v6), where KWin looks them up itself. Pointer: absolute in compositor coordinates = client-area
   origin + window-local position (divided by the output scale); a button-down first activates and raises the target
   window. The portal path (libei) needs a consent dialog per session (restore tokens are not reliable, see 3); uinput
   needs root or a udev rule, bypasses the compositor's keymap and would also type into the greeter of another seat
   user. **Policy risk:** KDE could move these globals behind a portal permission; the desktop-file grant is how KDE
   itself authorises KRdp, Spectacle and the portal backend today. The grant is per executable path: the install writes
   `~/.local/share/applications/remotewm-wayland-agent.desktop` and `…/remotewm-stream-host.desktop` with
   `X-KDE-Wayland-Interfaces=org_kde_kwin_fake_input,zkde_screencast_unstable_v1` (no root needed); a system package
   installs them under `/usr/share/applications`.

5. **Native stream (ADR 0013) from the same capture path.** `remotewm-stream-host --display wayland` captures with
   `stream_output` of the output under the stream (cursor as metadata → the controller's local cursor; damage from
   PipeWire) and injects with `fake_input` on its own Wayland connection (input thread), keys as evdev codes from the
   controller's physical keys (the endpoint's layout makes the characters, as on X11/Windows). The sender loop,
   transport, keying and companion contract are unchanged; the companion is configured with
   `"stream": {"enabled": true, "display": "wayland"}`. Console state (ADR 0014) comes from logind as on X11
   (`LockedHint` is set by kscreenlocker).

6. **Headless Mini PCs: a KWin virtual output.** When KWin advertises no output at all (no monitor, or every output
   disabled), the agent creates `stream_virtual_output("RemoteWM", W, H)` (default 1920×1080, `--virtual-output
   WxH|off|always`) and keeps it while it runs; KWin then has a real desktop for windows, panels and the stream. Its
   size is fixed while it exists (KWin has no resize request): a new size means recreating it (windows are re-placed by
   KWin). A dummy HDMI/DP plug remains the alternative where a GPU must drive a "real" mode (hardware video encode on
   some drivers needs an active CRTC) and is what we recommend when the virtual output's notification or re-placement
   is unwelcome.

7. **Lock screen: supported through the RemoteWM stream; SDDM's Wayland greeter: not.** With scope `unlock` the
   stream shows kscreenlocker and the controller types the password into it (verified, 1 above); without `unlock`
   the ADR 0014 placeholder is sent and input dropped (`withheld`). The SDDM Wayland greeter runs in a separate
   compositor owned by `sddm`; nothing in the user's session can reach it, and switching SDDM to X11 needs Xorg (not
   installed on Kubuntu 26.04). **Recommended fleet configuration: SDDM autologin into Plasma + lock at login**
   (an autostart entry running `loginctl lock-session`, shipped as `remotewm-lock-at-login.desktop`) + screen locking
   after idle as the owner wants; the machine is then reachable after every boot and protected by the lock screen,
   which RemoteWM unlocks remotely. ADR 0014's "KDE Plasma Wayland: not supported" is superseded for the lock screen.

8. **Drag and drop (ADR 0012, protocol v4): not offered by the Wayland agent (yet).** A drop into a Wayland app needs
   a `wl_data_device.start_drag` from a surface of our own holding an implicit pointer grab (a serial from a real button
   press on it): feasible with a transparent layer-shell surface under the pointer and `fake_input` press/move/release,
   serving `text/uri-list` of the FUSE lazy tree, but it is a separate piece of work with its own failure modes (focus
   stealing, drag icons, the XDND bridge for XWayland targets). Until then the agent advertises `max_version` 3 and
   v4 requests answer `unsupported_version`, which core already handles (the drop-by-paste fallback of ADR 0012
   needs the clipboard, which tier 1 on Linux does not carry either).

9. **Packaging: systemd user units in the Plasma session.** `remotewm-wayland-agent.service` (`PartOf=` and
   `WantedBy=graphical-session.target`, `Restart=always`) + the desktop files of 4; the companion stays a linger
   unit from boot. `remotewm-wayland-agent install` writes both into the user's home (no root). Coexists with KRdp
   and Krfb (independent clients of the same KWin interfaces / portals).

## Consequences

- A Plasma 6 Wayland endpoint is tier 1 with no consent dialog at any point: Desktop mode with every native and
  XWayland window, launcher and stats, the native stream, remote unlock of the lock screen, unattended reconnects.
- The privileged KWin interfaces make the agent (and anything running as the user that can write
  `~/.local/share/applications`) able to see and drive the whole session — the same trust KDE gives every unsandboxed
  user process that knows the trick. A security review is needed before production use, as for every tier-1 host.
- KWin-specific: GNOME (Mutter's private screencast/remote-desktop D-Bus APIs + a Shell extension) and wlroots
  compositors need their own backends behind the same `HostBackend` interface.
- Not done: drag and drop (8), clipboard over tier 1, multi-monitor-specific work areas (the work area of the output
  a window is on is used), the SDDM Wayland greeter (7), resizing a virtual output without recreating it.

## As built (2026-12-07)

Code: `hosts/remotewm-host/linux/` (`remotewm-wayland-agent`, KWin library, `remotewm-kwin-probe`; README there),
`tools/stream-host/kwin_capture.*` (`--display wayland`), `third_party/plasma-wayland-protocols/`. Test harness:
`tests/vm/linux/kde-tier1.sh` (deploy to the KDE VM, isolated host-side core enrolled with the VM's companion,
offscreen shell screenshots). Unit tests: `remotewm_kwin_tests` (XKB key planning on real `us` / `de` layouts, KWin
state parsing and filtering, ids, scale), `remotewm_streamhost_kwin_tests`, `remotewm_streamhost_console_tests`
(Wayland session match).

Verified end to end on the KDE VM (Kubuntu 26.04, Plasma 6.6.7 Wayland) from remotewm-core + remotewm-shell (desktop
mode, offscreen) through the companion's mTLS tunnel, endpoint tier "RemoteWM Host", display "RemoteWM stream
(connected): udp, tiles-zstd, kwin-screencast, 1920x1080"; screenshots `docs/testing/evidence/kde-t1-*.png`, all of
them in `/mnt/data/RemoteWM/vm/shots/kde-t1-*.png`:

- Kate, Dolphin, Konsole, System Settings (Wayland) and xterm / xeyes (XWayland) as framed windows with their theme
  icons (`kde-t1-04-desktop`);
- typing through the shell's `text` verb: `Hello from RemoteWM on KDE Wayland: MiXeD CaSe 123 !@#$%^&*() <>?:"{}|~_+`
  arrived byte-exact (Kate added its own closing quote), Ctrl+N opened a tab (`kde-t1-05-kate-typing`);
- Kate's File menu opened by a click in the framed window is shown as a popup at the right place, the window behind
  it intact (`kde-t1-09-kate-menu`); "Save As…" from it opened the Save File dialog (`kde-t1-10-saveas-dialog`), the
  typed file name + Return saved `~/kde-tier1-Saved.txt` with the typed text (checked over SSH);
- resize to 900×600 and maximise (remote 1920×998 = the work area under the panel) applied by KWin;
- start menu with the real catalogue (56 entries, theme icons), the machine's load, free RAM, CPUs and window count
  (`kde-t1-15-startmenu`); System Settings launched from it appeared framed;
- the native stream as a tile (`kde-t1-17-stream-tile`, cursor drawn locally), with KDE's own notification
  "RemoteWM: remote control active — host-kde is connected and can see and control this desktop";
- two controllers: the second one ("desk-b", own core and enrolment) typed `echo typed-by-desk-b > …` into Konsole
  (file checked), the first one shows that Konsole at its own position with the text (`kde-t1-19-client-a-sees-b`);
- unattended reconnect: `systemctl --user restart remotewm-wayland-agent` (and a window closed while it was down):
  the core reconnected through the companion by itself, no dialog anywhere, window ids unchanged, the closed window gone
  (core fix: an agent connection's windows are dropped when it stops);
- lock screen: `loginctl lock-session` → console `locked`; the controller's endpoint desktop shows kscreenlocker
  through the stream (`kde-t1-22-locked-password-field`); the password typed there (from its secret file, on stdin)
  unlocked the session (`LockedHint=no`, console `user`);
- headless equivalent: the agent's virtual output (`--virtual-output always`, 1600×900) plus the physical output
  disabled: KWin moved panel and windows to it, the stream ended with the old output and was re-armed on
  `Virtual-RemoteWM 1600x900` (`kde-t1-24-headless-virtual-output-tile`); re-enabling the physical output brought both
  back. KWin refuses to disable its last output, so a true zero-output boot was not reproduced in the VM.

Latency (endpoint side, VM with software rendering, 75 Hz virtual monitor; `remotewm-kwin-probe latency-output`):
a key injected through `fake_input` into Kate appears in a captured `stream_output` frame after **p50 24.0 ms, p95
29.4 ms** (40 samples, min 17.7 ms); `stream_window` the same within noise (p50 24.3 ms, p95 29.2 ms, but only 10 of 40
samples arrived within 1 s while another program in the VM kept taking the focus). The X11 path's damage→pixels step
was ~0.1 ms (ADR 0013), so on KWin the compositor's render + PipeWire hand-off (one to two refreshes) dominates; the
transport and shell figures of ADR 0013 apply unchanged. The latency lab (`scripts/latency.sh`) could not be used for
this path: it runs client and server in one container sharing CLOCK_MONOTONIC, which a KDE VM cannot.

Deviations / found on the way:

- KWin's `stream_window` serves no popups (`Could not find window id`): popups use `stream_region`.
- The window stream's buffer is the frame including the decoration and grows to the bounding box of the window's open
  popups; the crop uses that union.
- `pw_loop_enter` takes the loop's lock for the calling thread: the PipeWire loop is entered per iteration so the
  stream host's capture thread can drive a loop created on its main thread.
- A fixed `stream.udp_port` serves one stream session at a time; two controllers streaming the same endpoint replace
  each other's session in a loop. With port forwards (the VM) only one controller streams; otherwise use port 0.
- Not done: protocol v4 drag and drop (decision 8), the SDDM greeter (decision 7), a true zero-output boot test,
  Caps Lock / second keyboard layout awareness in the key planner, per-output work areas.
