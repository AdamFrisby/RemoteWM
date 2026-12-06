# ADR 0011: Endpoint tiers — agentless by default, an installed `remotewm-host` for the rest

Status: accepted (2026-12-06). Builds on ADR 0008 (projection), 0009 (seamless windows), 0010 (desktop mode) and
design §31 (optional companion).

## Context

Windows and macOS endpoints come in two kinds:

- **Machines the operator may not install software on** (someone else's PC, a locked-down corporate laptop, a
  lab box). They must work with nothing but the OS's built-in remote access: Remote Desktop on Windows,
  Screen Sharing (VNC) on macOS.
- **Machines the operator owns.** These may run an installed RemoteWM executable that unlocks everything the
  protocols cannot: per-window streaming for Desktop mode, multi-client presence, app catalogue and launch,
  host stats, wake relay, virtual-desktop projection.

Design §31.1 already says the companion enhances and never replaces RDP/VNC as the principal path.

## Decisions

1. **Tier 0 — Agentless.** Every endpoint works with only its built-in server:

   | OS | Path | Desktop surface | Agentless extras |
   |---|---|---|---|
   | Windows Pro/Enterprise | RDP (FreeRDP worker) | the RDP session (its own logon session, not the console) | **RemoteApp (RAIL)**: seamless application windows with no install, when the host allows it |
   | macOS | Screen Sharing (VNC worker, Apple auth) | the console | none |
   | Linux | xrdp / VNC servers | as today | none |

   In tiles mode an agentless endpoint is a tile as today. **In Desktop mode an agentless endpoint appears as its
   own RemoteWM virtual desktop**: one desktop per endpoint, named after it, showing the remote desktop full-area (a
   "desktop window" that fills the work area and follows the Stable Canvas resolution policy). It is also
   available as an ordinary framed window on any desktop. The taskbar shows it as one entry with the host
   colour. Switching to that RemoteWM desktop is how you "go to" that machine.

2. **RemoteApp is the agentless seamless path on Windows.** The RDP worker negotiates the RAIL channel when the
   endpoint profile asks for it (`seamless=rail`, or `auto`: try RAIL, fall back to full desktop). RAIL windows
   become `RemoteWindow`s exactly like agent windows (region-carved: crops of the session surface, since RDP
   renders RemoteApp windows into one surface), so Desktop mode needs no special case. Windows client editions
   only serve unlisted RemoteApps when `TSAppAllowList\fDisabledAllowList=1` is set; that is a registry policy an
   administrator sets, not a software install. Launching an app agentlessly = starting a RemoteApp by program
   path/alias. Limitations stated honestly: one RDP connection per user on client Windows (a second client
   disconnects the first, so no multi-client presence), no host stats, no app catalogue beyond what the user
   types or has pinned.

3. **Tier 1 — `remotewm-host`, one installed executable per OS** (Windows, macOS; on Linux the existing
   `remotewm-companion` + `remotewm-seamless-agent` pair is the equivalent). It is the design §31 companion plus the
   seamless agent in one per-user program:
   - **transport and identity**: the existing companion protocol — one-time enrolment code, mTLS with pinned
     keys, scopes (`health`, `seamless`, `projection`, `relay.wake`, …). The seamless agent protocol v3 and
     projection RFB run only inside companion tunnels; nothing listens unauthenticated on the network.
   - **seamless agent v3 backend**: window list/metadata, per-window capture, input injection, multi-client
     presence and focus, icons, app catalogue, launch by id, host stats (ADR 0009/0010 protocol, unchanged).
   - **per-user install, no administrator rights** where the OS allows it: Windows = a per-user install under
     `%LOCALAPPDATA%\Programs\RemoteWM Host` with a logon autostart entry and an uninstaller; macOS = an app bundle
     run as a login item (Screen Recording + Accessibility permissions are requested from the user). An optional
     elevated component (wake relay service, virtual display driver) is out of scope here and needs its own ADR.
     The first one is the optional `RemoteWM Host Service` for the lock / logon screen and sign-in before login:
     ADR 0014.
   - per-window capture must run in the interactive user session (never a Windows service in session 0).

4. **Capability detection, never configuration first.** Core decides the tier per endpoint from what answers:
   an enrolled companion/`remotewm-host` for that endpoint ⇒ tier 1 features; otherwise tier 0, and RAIL is tried
   only when the profile allows it. The inspector shows the tier and what installing `remotewm-host` would add.
   Losing the host (uninstalled, not running) degrades to tier 0 without breaking the desktop session.

5. **If the protocol can do it, the host does not.** Clipboard, audio, multi-monitor, resize and drive
   redirection stay on RDP/VNC even when `remotewm-host` is installed; `remotewm-host` only adds what RDP/VNC cannot.

## Platform notes

- **Windows `remotewm-host`**: Win32 + C++23, cross-compiled from the dev container with mingw-w64 (static, no
  runtime installers). Window list via `EnumWindows` + WinEvent hooks; per-window pixels via `PrintWindow`
  (`PW_RENDERFULLCONTENT`) with a DXGI/Windows.Graphics.Capture upgrade path; input via `SendInput` after
  foregrounding the target (subject to UIPI: elevated windows cannot be driven from a non-elevated host — report
  it); app catalogue from Start-menu shortcuts; stats from `GetSystemTimes`/`GlobalMemoryStatusEx`.
- **macOS `remotewm-host`**: ScreenCaptureKit per-window capture, CGEvent input, Accessibility (AX) for window
  metadata and actions, NSWorkspace/LaunchServices for the app catalogue and launch. Public APIs only (§31.5).
  It cannot be built or tested on the Linux development host; it ships unverified until a Mac is available.
- **Test bed**: a Windows 11 Enterprise evaluation VM under KVM (`scripts/winvm.sh`, images on
  `/mnt/data/RemoteWM/vm`), with a clean snapshot (tier 0 only) and a `remotewm-host` overlay (tier 1).


## Tier 0 as built (agentless stream, 2026-12-06)

Verified against a real Windows 11 Enterprise (evaluation) VM over RDP, account `rwsuser`, NLA, from `remotewm-core` +
`remotewm-rdp-worker` + `remotewm-shell` (offscreen, scripted): screenshots `docs/architecture/e2e-windows-*`.

- **Agentless endpoint = its own RemoteWM virtual desktop** (decision 1): `VirtualDesktop.endpointId` in `libs/desktop`; the
  remote screen is a "fill" window (`rd:<endpoint id>`, undecorated, fills the work area, never moved / snapped,
  scaled down to fit, never up) on that desktop. Dynamic resolution follows the work area (Windows resized to
  1920x1036 under a 44 px task bar). Per endpoint and topology the view is `desktop` (default for an endpoint without
  seamless windows) | `window` (a framed window on any local desktop) | `off` (window menu "Show as desktop / Show as
  window / Hide", and "Show the full desktop of <host> as a virtual desktop" on a seamless host's windows, off by
  default). Offline endpoints keep their slot (shown offline); a deleted endpoint's desktop goes. Remote desktops take
  part in every desktop selector (pager and overview strip with a live thumbnail of the screen, host colour and
  state; Meta+1..9, Meta+Ctrl+arrows; rename / reorder), and the start menu's machine list switches to them.
  **Choice:** moving a window onto a remote desktop is refused with a notification (it shows one machine's whole
  screen); windows of a removed local desktop never land on one.
- **Tier detection** (decision 4): `EndpointStatus.tier / tier_label / tier_upgrade / seamless_source` (core, from what
  answers: an agent / companion with the `seamless` scope = `remotewm_host`; RDP with RemoteApp asked and not refused =
  `agentless_rdp_remoteapp`; else `agentless_rdp` / `agentless_vnc`), shown by `remotewm endpoint show` and the inspector.
- **RemoteApp** (decision 2), protocol option `seamless=rail|auto|off` (default off) and the pinned list
  `ConnectionProfile.remote_apps` (`remotewm remoteapp add|list|remove|mode|initial`), launched only by id, arguments quoted
  by core into one Windows command line. Deviations found on Windows 11:
  - **RDPGFX is required**: on the classic update path Windows ends the RemoteApp session right after the start
    sequence. RemoteApp windows arrive as GFX surfaces mapped to windows; the engine composes them into the desktop
    surface (tiles mode) **and publishes each window's visible part as its own frame ring** (`FrameSurfaceCreated.
    window_id`), so RAIL windows are shown whole, like per-window capture, not as crops: overlapping windows do not
    bleed through. Pointer input for them is window-local and translated by the worker. Crops of the desktop
    surface remain the fallback until a window's first GFX frame.
  - **A RemoteApp session always runs a program**: without an Execute Windows ends the session. The session starts
    with the launch that connected it, else profile option `rail.initial`, else the first pinned RemoteApp; launching
    on a disconnected endpoint connects it with that program. Reconnecting to the user's disconnected RemoteApp
    session brings its windows back (and starts the initial program once more).
  - **Execute Result arrives only on failure**: success is the first new top-level window; "desktop hooked"
    (Monitored Desktop) completes the negotiation. `||alias` fails with "program not found" on client Windows (no
    published aliases): use full paths. `auto` falls back to the full desktop (one reconnect, remembered until the
    profile changes) when the server refuses.
  - The start sequence is FreeRDP's (`client_rail_server_start_cmd` after its default handshake handler).
  - Unowned captionless `WS_POPUP` frames without the tool-window style (UWP apps such as Calculator) are top-level
    windows; menus / drop-downs (tool windows, or owned) are popups placed relative to their owner.
- Verified on Windows 11: NLA login; agentless desktop as a virtual desktop with live pager thumbnail; typing and
  clicks; clipboard both ways (a lazy RDP offer is now fetched for a controller paste, previously refused);
  dynamic resolution; RemoteApp Notepad / Calculator / Explorer launched from the pinned list, framed in Desktop mode
  with taskbar icons, local move, shared resize / maximise, close, File menu popup placed under its menu, typing into
  Calculator; `||notepad` reports "program not found".
- **Not verified / not done**: audio playback from Windows (Windows opened the audio channel but never announced its
  formats to our client in this VM; xrdp audio remains verified); multi-monitor against Windows; minimise /
  restore of RAIL windows from the endpoint side; the language bar; the old seamless view with RAIL windows; two
  controllers on one RemoteApp session (impossible on client Windows: one session per user).
- Tier 1 items from the `remotewm-host` stream are **not done here** (see "Tier 1 without a desktop session" below).

## Tier 1 without a desktop session (fixes stream, 2026-12-06)

- An endpoint whose enrolled companion / `remotewm-host` granted `seamless` is served by the companion's seamless tunnel
  **alone**: no RDP/VNC worker (also for an endpoint with no connection profile). The tunnel is the session's
  transport: it reaches CONNECTED when the agent's hello arrives and is lost / retried with the ordinary reconnect
  policy. Freshness comes from the windows' frames; there is no desktop surface, so the shell hides a window until
  its own surface exists (no crop fallback) and its frames count as live.
- **Default policy** (profile option `desktop_session=auto`): with a tier-1 host present an RDP profile is not
  opened (an RDP login as the console user takes over the console session remotewm-host captures on client Windows).
  `desktop_session=on`, or `session.connect desktop=true` once, opens it anyway with a warning notification;
  `desktop_session=off` also skips a VNC profile. VNC console viewers are opened as before by default.
- Verified against the Windows 11 VM's remotewm-host (companion 127.0.0.1:13443, console user `rwshost`) with
  `scripts/winhost-client.sh`: Notepad, Calculator, Terminal, File Explorer framed in Desktop mode with icons,
  typing, maximise / restore, resize, close, launch from the start menu with the real catalogue and host stats, two
  clients at once (`docs/testing/evidence/tier1-windows-*.png`). The console session stayed Active, no RDP session.

## Consequences

- Agentless Windows gets seamless windows through RAIL; agentless macOS is full-desktop only.
- `remotewm-host` is a security-sensitive component (it injects input and launches programs). It needs a security
  review before anyone runs it on a machine that matters.
