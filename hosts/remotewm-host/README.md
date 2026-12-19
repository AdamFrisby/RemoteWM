# remotewm-host — installed endpoint host (ADR 0011 tier 1)

One per-user program per OS that is **the companion server side** (design §31, `apps/companion`) **plus the
seamless agent** (protocol v3 with optional v4 transfers, ADR 0009/0010/0012. Wire format in `libs/seamless/include/remotewm/seamless/protocol.h`).
On Linux the equivalent is the `remotewm-companion` + `remotewm-seamless-agent` (X11) or `remotewm-wayland-agent` (KDE
Plasma Wayland, ADR 0015) pair.

| Path | What |
|---|---|
| `common/include/remotewm/host/backend.h` | **the platform backend interface** (`HostBackend`): window model + events, actions, icons, app catalogue, launch by id, stats, per-window capture, cursor, input, event loop with sockets, awareness |
| `common/…/engine.h` | `AgentEngine`: protocol v1–v3 plus optional v4 file operations — controllers (≤ 4, explicit `busy` refusal), v2 exclusive input owner, v3 multi-client input with arbitration (`InputArbiter`), presence, `focus_owner` / `focus_client` attribution, tiers + flow control, maximise (native, or emulated at a smaller client work area), resize with hints, icons, paged catalogue, launch, stats subscriptions |
| `common/…/capture_manager.h` | per-window streams from plain "read the pixels" captures: tier pacing, 64×64 tile change detection, per-consumer change accumulation, generations, keyframes, cursor |
| `common/…/companion_host.h` | `HostCompanionServer`: the companion wire protocol (TLS 1.3, pinned Ed25519 certificates, one-time-code enrolment, scopes, audit) with the seamless tunnel ending in an **in-process socket pair** to the engine |
| `common/…/load.h`, `image.h`, `net.h` | synthetic load average, PNG / down-scaling, portable sockets |
| `common/tests/` | `FakeBackend` + end-to-end tests (enrol → mTLS tunnel → `seamless::AgentClient` v3 → engine) |
| `windows/` | Win32 backend + `remotewm-host.exe` (install, enrol, tray, logs) |
| `linux/` | KDE Plasma 6 Wayland (KWin) backend: `remotewm-wayland-agent` behind `remotewm-companion`, and the KWin capture `remotewm-stream-host` uses (ADR 0015, `linux/README.md`) |
| `macos/` | ScreenCaptureKit, CGEvent, Accessibility and NSWorkspace. [Native Host](macos/README.md) tested on macOS with a Windows controller for pairing, per-window capture and input. See the [verification checklist](macos/VERIFY.md). |
| `tools/probe.cpp` | `remotewm-host-probe`: scriptable Linux controller used to verify real hosts (PNG evidence) |

Shared with `remotewm-companion` (made portable for this): `apps/companion/common/tls.*` (Winsock), `apps/companion/server/state.*`
(`StateStore`, Win32 file locking / atomic replace) and `scopes.cpp`.

## Security model

- **Only one listening socket**: the mTLS companion port (default 47810, `config.json` `"port"`). Before a request is
  served the peer certificate must match an enrolled pin; enrolment needs the one-time code (128 bit, single use,
  10 min by default) proven over the TLS exporter of that very connection (see `apps/companion/README.md`).
- **The agent is never on the network.** `open_tunnel{seamless_agent}` (scope `seamless`) is answered by creating
  an in-process connected socket pair; one end goes to the engine, the other is relayed to the TLS stream. On
  Windows the pair is made through a loopback listener that exists only for that call and accepts only the
  connection whose address matches our own connecting socket (`net::socketPair`). Revoking the controller or its
  scope closes open streams within ~2 s.
- **Scopes remotewm-host implements: `health`, `seamless`, `stream`, and `unlock` with the host service (ADR 0014).** `--enrol` defaults to `health,seamless,stream`
  (granting `stream` lets the controller see the whole console desktop and type/click into it; granting `seamless`
  lets the controller read window titles and contents, type, click, launch catalogue entries and close windows
  politely). Everything else (`relay.wake`, `vdesktop.*`, …) answers `STATUS_UNSUPPORTED` and cannot be put into a
  code. Projection capabilities answer honestly "Unsupported".
- **Launch by catalogue id only** (Start menu `.lnk` this process enumerated itself → `ShellExecuteExW` on that
  shortcut). Nothing from the wire becomes a path, argument or command line. No kill/terminate exists: close is
  `WM_SYSCOMMAND SC_CLOSE`, i.e. the title bar's close button.
- **UIPI**: windows of processes at a higher integrity level (elevated / admin apps) are refused with
  `elevated_window` for input, close, minimise/maximise/restore/resize (Windows would drop the input silently).
  remotewm-host itself never runs elevated (`asInvoker` manifest) and needs no administrator rights.
- **User awareness**: an always-on-top, click-through banner at the top of the primary monitor while any controller
  is connected ("RemoteWM: laptop is connected and can see and control this desktop"), plus a tray icon (orange while
  connected, tooltip lists the enrolled names) and a notification per new controller. Notifications alone are not
  enough: Windows 11 hides new tray icons in the overflow and Do-not-disturb silences toasts. Quitting from the
  tray ends all streams.
- **Logs** (`%LOCALAPPDATA%\RemoteWM Host\logs\remotewm-host.log`, rotated at 5 MiB) and the audit log (`state\audit.log`)
  are metadata only: no codes, keys, window titles, key symbols, text or pixels.
- Identity key and pins are files in `%LOCALAPPDATA%\RemoteWM Host\state` (user-only profile ACL), not DPAPI-sealed yet.
- Upgrading from "RWS Host" (before the RemoteWM rename): the first run of `remotewm-host.exe` stops a running
  `rws-host.exe` and moves `%LOCALAPPDATA%\RWS Host` to `%LOCALAPPDATA%\RemoteWM Host` (identity and enrolled
  controllers survive); `--install` also removes the old autostart entry, Apps entry and program folder.
- `remotewm-host` injects input and launches programs: it needs a security review before it runs on a machine that
  matters (ADR 0011 "Consequences").

## Windows

Build (Linux host, Docker; static, imports only Windows system DLLs incl. `msvcrt.dll`):

    scripts/winhost.sh image        # once: docker/mingw.Dockerfile (mingw-w64 GCC 13 posix, OpenSSL 3.5, protobuf 3.21.12)
    scripts/winhost.sh build        # /mnt/data/RemoteWM/build/win-host/bin/remotewm-host.exe
    scripts/winhost.sh package      # dist/remotewm-host.exe + SHA256SUMS

Install (as the user whose desktop should be shared; no administrator rights):

    remotewm-host.exe --install [--port 7443] [--no-start]
      copies itself to %LOCALAPPDATA%\Programs\RemoteWM Host\remotewm-host.exe,
      HKCU\Software\Microsoft\Windows\CurrentVersion\Run "RemoteWM Host" (starts at logon in the desktop session),
      HKCU\...\Uninstall\RemoteWMHost (Settings > Apps entry, uninstall string),
      writes config.json when --port is given, starts it when run from an interactive desktop.
    remotewm-host.exe --enrol [--scopes health,seamless,stream] [--ttl 600]   one-time code (also: tray menu)
    remotewm-host.exe --list-controllers | --revoke FP | --fingerprint | --status   [--out FILE]
    remotewm-host.exe --uninstall [--purge]   stops it, removes autostart + Apps entry + program folder (--purge: also
                                         identity, controllers, config and logs)

Windows Firewall: inbound connections to a per-user program need a rule an administrator creates once
(`New-NetFirewallRule -DisplayName "RemoteWM Host" -Direction Inbound -Action Allow -Program "%LOCALAPPDATA%\Programs\RemoteWM Host\remotewm-host.exe"`).
`--install` prints the exact command. When a standard user's program starts listening, Windows shows the "allow
public and private networks" prompt, which a standard user cannot approve; dismissing it makes Windows add
**Block** rules named `remotewm-host.exe`, which override any Allow rule — an administrator must delete them
(`Get-NetFirewallRule -DisplayName remotewm-host.exe | Remove-NetFirewallRule`). A new build (new file hash) prompts again.

On the controller: `remotewm companion enrol <host>:<port> --code-stdin --name <name>`, then
`remotewm endpoint companion <endpoint> <name>` (core's existing companion flow), or for verification
`remotewm-host-probe --store DIR enrol <host>:<port>` + `remotewm-host-probe --store DIR run script.txt`.

Platform notes:

- **Session**: per-window capture and input must run in the user's interactive desktop session (`WinSta0\Default`).
  The Run key does exactly that; a process started from an SSH session or a service lives in another window
  station and sees no windows. While the session is locked or disconnected (e.g. after an RDP client of the same
  user disconnected) the desktop is not composed and captures are black/stale; input goes to the secure desktop.
- **Capture**: `PrintWindow(PW_RENDERFULLCONTENT)` of the window, cropped to the client area (custom title bars that
  are part of the client area — Notepad, Explorer, Terminal on Windows 11 — are included). No damage events:
  change detection by tile comparison, polled at the stream tier's rate only for windows somebody streams.
  Upgrade path: Windows.Graphics.Capture (frame-arrived events, GPU copies).
- **Input**: `SendInput` after foregrounding (empty-input trick, `AttachThreadInput`, Alt tap as a last resort);
  keys need the target to be the foreground window ("focus_failed" otherwise); clicks are refused with `occluded`
  when another program's window is at that point. Character keysyms use the target's keyboard layout
  (`VkKeyScanEx`, Shift/AltGr synthesised around a tapped key, Caps Lock respected) or `KEYEVENTF_UNICODE`.
- **Stats / load**: Windows has no run-queue load average. `load` = exponentially damped 1/5/15-minute averages of
  CPU demand (busy share × logical CPUs), sampled every 5 s with the Unix formula (`common/include/remotewm/host/load.h`):
  it converges to the number of busy CPUs and never exceeds the CPU count. `swap` = commit limit beyond physical
  memory (page files).
- **App catalogue**: per-user and all-users Start menu `Programs` shortcuts (`*.lnk`, uninstall/readme/help links
  skipped) plus packaged (UWP/MSIX) apps from the shell's AppsFolder (Notepad, Calculator, Paint, Terminal, … on
  Windows 11), launched as `shell:AppsFolder\<AUMID>`. Ids look like `Command-Prompt-1a2b3c4d.desktop` (the
  protocol's id syntax; opaque). The scan (shell icons take seconds) runs on a background thread; only the first
  `list_apps` after start-up may wait for it. Windows are matched to `.lnk` entries by the shortcut's target
  executable (`desktop_file`); packaged apps are matched by their application user model ID when available. A launched app may open behind the
  foreground window (Windows' focus-stealing prevention).
- With a writable staging directory the Windows Host offers seamless v4. An enrolled controller with
  input and window frames can negotiate `transfer_inline` to exchange file messages on the same tunnel.
  Older controllers can still use v3. File copy uses the interactive user's OLE desktop. The Host checks
  the target at drop time and rejects occluded or higher-integrity windows. Drag-out takes ordinary files
  from a real drag on a fixed local drive. Virtual files, network sources and moves are unsupported.
  Completed inbound files stay under the Host's per-user `drops` directory so the target can open them.
  The Host cleans up staging directories older than 24 hours at startup.
- **Clipboard and desktop playback** use the negotiated v4 in-band channel. A single controller with
  input access can request either feature. Sharing starts only when enabled in the interactive user's
  tray menu and ends on disconnect or a change in connected controllers. The banner shows active grants.
  Clipboard sharing announces new items and reads them on demand while their Windows sequence number
  still matches. Items marked private are skipped. The Host chooses one available format, preferring
  Unicode text, then registered PNG, then HTML. The limit is 1 MiB per item. Rich formats are available
  for eligible same-zone transfers. Files use the separate transfer path.
  WASAPI loopback sends all audio playing on the default multimedia output as 48 kHz stereo PCM16
  (about 1.54 Mbit/s while active). Changing the default output reopens capture. A controller can
  instead request process loopback for a live window. The Host resolves the window to its process
  and captures its process tree. A failed selection leaves that stream silent.
- **Controller microphone** requires a virtual audio cable. The tray offers compatible VB-Audio
  Cable Input, VoiceMeeter Input and Virtual Audio Cable Line 1 devices. Select the matching
  recording endpoint in the receiving application. Audio is 16 kHz mono PCM16. The controller must
  separately start sharing. Revoke the grant with **Stop receiving controller microphone**.
- **Web links** require a separate temporary tray grant. The controller asks the user to select a
  machine for each HTTP(S) link. The Host uses its registered browser. Local file copies travel
  through the regular drop path and require a running target application.
  Both grants require one connected controller with input access and expire on disconnect.
- **Console session hygiene**: the session must stay unlocked (no secure screen saver, no lock on idle) or capture
  stops. On the test VM: `rwshost` console account (autologon), screen saver off, display/standby timeouts 0.
- **RemoteWM native stream (ADR 0013, scope `stream`)**: `start_stream` runs an in-process sender
  (`windows/stream_*`): DXGI Desktop Duplication of the primary output (damage = dirty + move rects, pointer shape and
  visibility from the duplication, re-duplication after desktop switches / mode changes; GDI BitBlt + 64x64 tile
  compare when duplication is unavailable) -> lossless tiles (zstd) -> the bespoke AEAD UDP transport of `libs/stream`.
  The session secret is the TLS exporter of the mTLS connection that asked for it (`EXPORTER-remotewm-stream-v1`, context =
  the controller's session id), handed to the sender in memory and wiped; nothing secret is written or logged. Input
  goes to the console desktop with `SendInput`: absolute pointer over the virtual desktop, buttons, wheel; keys as the
  controller's physical keys (set-1 scancodes from its HID usages, so the host's layout makes the characters, as with
  RDP), or by keysym when no physical key is known (virtual key of the layout, else `KEYEVENTF_UNICODE`). Injected keys
  are paced on their own thread (a modifier change >= 25 ms after the last key, a key >= 8 ms after a modifier or key)
  because Windows 11 Notepad otherwise loses Shift in bunched input; human typing is never delayed. Everything held is
  released when the session ends. The sender serves one client and ends 6 s after it went silent. Config:
  `"stream": {"enabled": true, "udp_port": 0, "codec": "tiles-zstd", "max_sessions": 2, "max_fps": 60}` (enabled by
  default; a fixed `udp_port` serves one session at a time, a new request replaces it — use it behind NAT / port
  forwards; the firewall rule for the program covers UDP). Video codecs need FFmpeg, which this build does not have:
  a request for H.264 gets tiles. The awareness banner and tray reflect seamless controllers only, not stream
  viewers (gap). Libraries: static libsodium, zstd, LZ4 (docker/mingw.Dockerfile).
- **Not implemented**: fullscreen requests (`unsupported`), window `urgent` state, projection, wake relay,
  multi-monitor-specific work areas (the primary monitor's work area is used for maximise emulation).

## Host service: before sign-in, lock screen, UAC (ADR 0014)

Optional and per machine; the per-user install above keeps working without it. An administrator runs (elevated):

    remotewm-host.exe --install-service [--port N] [--import DIR] [--no-start]
      copies itself to %ProgramFiles%\RemoteWM Host\remotewm-host.exe and registers RemoteWMHostService (LocalSystem,
      automatic start, restart on failure); state in %ProgramData%\RemoteWM Host (config.json, state\, logs\; ACL:
      SYSTEM + Administrators only); --import DIR copies a per-user data directory's identity, enrolled controllers and
      config.json (e.g. C:\Users\alice\AppData\Local\RemoteWM Host), so enrolled controllers keep their pin;
      sets policy SoftwareSASGeneration |= 1 (Ctrl+Alt+Del from a service; the previous value is kept and restored);
      adds the firewall rule "RemoteWM Host Service" for the program (TCP companion port + UDP stream port).
    remotewm-host.exe --enrol --machine --scopes health,seamless,stream,unlock     one-time code from the service's state
    remotewm-host.exe --list-controllers --machine | --revoke FP --machine | --fingerprint --machine
    remotewm-host.exe --uninstall-service [--purge]   removes service, firewall rule, restores the policy

What runs where:

| Process | Account / session | Does |
|---|---|---|
| `remotewm-host.exe --service` | LocalSystem, session 0 | the companion listener from boot (same protocol, pins, scopes, audit), `start_stream`, SendSAS, relays `open_tunnel{seamless}` to the console user's remotewm-host |
| `remotewm-host.exe --stream-helper` | SYSTEM, the active console session, started per stream session | DXGI duplication + SendInput on whatever the **input desktop** is (`Default`, `Winlogon` = lock / sign-in screen / UAC / Ctrl+Alt+Del screen), re-attaching (`SetThreadDesktop`) and re-duplicating after each desktop switch; console state in every stream Status; banner on the streamed desktop |
| `remotewm-host.exe` (Run key) | the user, their session | **attached mode** while the service runs: no socket, the seamless engine on `\\.\pipe\RemoteWMHost.agent.<session>` (DACL SYSTEM + this user; the service checks the server's session and user SID before relaying); tray, banner, logs as before. It switches modes by itself (checked every 5 s) when the service is installed or removed |

- The stream session secret goes service → helper through an inherited anonymous pipe (never argv / files); the helper
  inherits only its two pipes and lives in a kill-on-close job object of the service.
- **Scope `unlock`** (needs `stream`): the controller sees and operates the secure desktop. Without it, while the
  console is locked / at the sign-in screen / on a UAC prompt, the helper sends a neutral placeholder frame instead and
  drops input (`console_state = withheld`).
- **Ctrl+Alt+Del**: Ctrl+Alt+Del or Ctrl+Alt+End typed into the stream (controller with `unlock`) is not injected;
  the helper asks the service, which calls `SendSAS(FALSE)` and audits it (`"op":"sas"`).
- **Console state** (`user | locked | logon | secure_desktop | withheld`) from the input desktop's name and
  `WTSSessionInfoEx`; each change is audited by the service (`"op":"console"`) and reported to core (ADR 0014 decision 7).
- **Sign-in**: type the password / PIN through the stream like at the console (phase 1). Saved-credential sign-in
  (phase 2, credential provider) is designed in ADR 0014 and not implemented.
- When the console session changes (fast user switching, an RDP login taking the console) the helper ends; the
  controller re-arms the stream, which lands in the new console session.
- Logs: `%ProgramData%\RemoteWM Host\logs\remotewm-host-service.log`, `remotewm-host-helper.log` (metadata only).
- Security: the service is a SYSTEM component listening on the network: **needs a security review before use on a
  machine that matters** (ADR 0014 "Security analysis").

### Windows capture and audio controls

Set `REMOTEWM_WINDOWS_CAPTURE=wgc` in the interactive Host process environment before launch to try
Windows Graphics Capture. This experimental mode uses one foreground window capture session with a
D3D11 staging texture. It crops to the client area, leaves the system capture indicator intact and
uses PrintWindow when the device, session or frame is unavailable. The default remains PrintWindow.
The controller still receives CPU-backed frames. Capture resources are released when the last
consumer disconnects.

### App volume and enrolment

On Windows, the `app_audio` capability enables `set_app_volume` (0–100), `mute_app` and
`unmute_app` on v3 and later. They address a listed, managed window. The Host resolves its process locally and changes
matching audio sessions on the default multimedia render device. This changes playback on the Host
for all listeners. There is no separate per-controller audio mix.

The per-user Windows Host listening on all IPv4 interfaces offers **Show code and announce on LAN**
in its tray menu. This sends the service port over UDP 47811 every two seconds until the dialog
closes or two minutes elapse. The announcement omits the code, machine name and keys. The normal
code dialog keeps announcements off. Enter the address manually if broadcasts are blocked.
