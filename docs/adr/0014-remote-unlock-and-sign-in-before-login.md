# ADR 0014: Remote unlock and sign-in before login

Status: accepted (2026-12-06). Amends design §14.5 for tier-1 hosts; is the "elevated component needs its own ADR"
of ADR 0011 decision 3; closes the "secure desktop (UAC, lock) pauses capture" gap of ADR 0013. **Every part of it
needs a security review before it is used on a machine that matters** (see "Security analysis").

## Context

The user's priority: *"Unlocking is probably the first priority — would be good if we could trigger login too so a
machine can be connected post boot pre login."* The target chain is, without touching the machine:

    Wake-on-LAN → boot → logon screen visible in RemoteWM (tile / virtual desktop) → sign in
                → the user's remotewm-host comes up → windows, stream, catalogue (tier 1) as usual

and likewise *locked console → see the lock screen → unlock → the windows come back*, plus UAC prompts and
Ctrl+Alt+Del. Today none of it works on a tier-1 host:

- `remotewm-host` is a per-user program started by the logon Run key (ADR 0011 decision 3). Before logon it does not
  run; nothing listens, so the machine is unreachable for RemoteWM.
- While the session is locked (and during UAC consent) the input desktop is `WinSta0\Winlogon`, the *secure
  desktop*. A user-level process can neither capture it (DXGI duplication answers `E_ACCESSDENIED` /
  `DXGI_ERROR_ACCESS_LOST`; GDI reads black) nor inject into it (UIPI / desktop ACL). Only SYSTEM can.
- Ctrl+Alt+Del cannot be synthesised with `SendInput`; Windows accepts a software SAS only from `SendSAS` called by a
  service (or a uiAccess process) when policy allows it.
- Design §14.5 (P0) promised connection authentication only, never remote OS unlock. Agentless (tier 0) RDP already
  has its own logon (NLA + the RDP session's own Winlogon); VNC to macOS shows `loginwindow`. The gap is tier 1.

Evidence on the Windows 11 test VM (2026-12-06, `docs/testing/windows-vm.md`): the console user `rwshost` runs with
lock disabled precisely because capture stops when locked.

## Decisions

### 1. Two new companion scopes, never granted by default

| Scope (companion.proto) | Name | Grants |
|---|---|---|
| `SCOPE_UNLOCK = 14` | `unlock` | see **and operate** the secure desktop through the stream: lock screen, logon screen, UAC consent, the Ctrl+Alt+Del screen; request Ctrl+Alt+Del. Requires `stream` (the enrolment code is refused without it). |
| `SCOPE_LOGON = 15` | `logon` | phase 2: hand the endpoint a saved credential for a one-shot sign-in (decision 6). Requires `unlock`. |

- They are not in any default scope list (`--enrol` stays `health,seamless,stream`); an operator types them
  (`--scopes health,seamless,stream,unlock`). Revocation is the existing one (`--revoke`, scope checks every ~2 s on
  open sessions).
- A controller with `stream` but without `unlock` still gets the stream from the service; while the input desktop is
  the secure desktop the sender sends a **neutral placeholder** frame ("This screen is locked — this controller is not
  allowed to see the sign-in screen") and **drops all input**. Nothing of the secure desktop leaves the machine.
- Every secure-desktop session, every SAS and every sign-in attempt is audited (metadata only: who, when, which
  console state, result — never keys, text or pixels).

### 2. Windows: an optional per-machine `RemoteWM Host Service`

The per-user, no-admin install stays the default and keeps working unchanged. An administrator may in addition run

    remotewm-host.exe --install-service [--port N] [--import-state DIR]

which installs `RemoteWMHostService` (LocalSystem, auto start, restart on failure) from
`%ProgramFiles%\RemoteWM Host\remotewm-host.exe --service`. Process model:

```
 session 0                                   console session (1, 2, …: follows WTSGetActiveConsoleSessionId)
 ┌────────────────────────────┐   spawn      ┌───────────────────────────────────────────────┐
 │ RemoteWMHostService        │─(SYSTEM tok,─►│ remotewm-host --stream-helper   (SYSTEM)     │
 │  LocalSystem               │  session N,   │  follows the INPUT desktop: Default ⇄ Winlogon│
 │  owns the mTLS listener,   │  winsta0\     │  DXGI duplication (re-acquired per desktop),  │
 │  identity + enrolments in  │  winlogon)    │  SendInput on that desktop, status flags,     │
 │  %ProgramData% (SYSTEM+BA) │◄──pipes──────┤  awareness banner on the streamed desktop     │
 │  SendSAS, audit            │  (secret in,  └───────────────────────────────────────────────┘
 │                            │   ready/sas out)
 │  open_tunnel{seamless} ───►│──\\.\pipe\RemoteWMHost.agent.<session>──► remotewm-host (the user's, "attached")
 └────────────────────────────┘    (server: user process; DACL SYSTEM only;  no listener of its own; seamless
                                    service checks server session + user SID) engine as before
```

- **One listener, one identity.** The service owns the companion port (default 47810 / `config.json` `port`) from
  boot, so the endpoint answers before anyone signs in. `--import-state` copies the per-user host's identity key and
  enrolled controllers (default: the installing account's `%LOCALAPPDATA%\RemoteWM Host\state`) to
  `%ProgramData%\RemoteWM Host\state` (ACL: SYSTEM + Administrators only), so existing enrolments and pins keep
  working; the controller sees the same fingerprint. New enrolment codes come from an elevated
  `remotewm-host.exe --enrol --service`; the tray's "Enrol" says so in attached mode.
- **Hand-over to the per-user host.** When the service is running, the per-user `remotewm-host` (Run key, unchanged)
  starts in *attached mode*: it opens no socket, serves the seamless engine on a named pipe
  `\\.\pipe\RemoteWMHost.agent.<session id>` (DACL: SYSTEM only; first instance only), and keeps tray, banner and
  logs. The service relays `open_tunnel{seamless_agent}` to that pipe after checking that the pipe server runs in
  the active console session **as that session's user** (`GetNamedPipeServerSessionId`,
  `GetNamedPipeServerProcessId` → token user SID = `WTSQueryUserToken(session)` SID); otherwise the controller gets
  `UNAVAILABLE` "no signed-in user with remotewm-host at the console". A per-user host that finds the service
  starting/stopping while it runs re-execs itself into the right mode (polled every 5 s), so install / uninstall of
  the service never needs a logoff.
- **The stream always comes from the service's helper** (SYSTEM in the console session), both for the user's
  desktop and for the secure desktop: one stream that follows the input desktop, so there is no transport switch
  at lock/unlock at all. The helper is started per `start_stream` with `CreateProcessAsUser` and a duplicate of the
  service's token whose `TokenSessionId` is the active console session, `lpDesktop = "winsta0\winlogon"`, inheriting
  only two anonymous pipes (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`) and placed in a kill-on-close job. The service
  writes the exporter-derived session secret (ADR 0013) into the pipe and wipes it; the helper answers `READY port w
  h codec capture`. The capture and injector threads call `OpenInputDesktop` + `SetThreadDesktop` and re-create the
  duplication whenever the input desktop changes (DXGI Desktop Duplication "follows" desktop switches only through
  this re-acquire; as SYSTEM it may duplicate `Winlogon`). When the console session changes (fast user switching,
  RDP taking the console) the helper exits, the sender goes silent and core re-arms a stream (ADR 0013 behaviour),
  which lands in the new console session.
- **Console state** travels with every stream `Status` message as flag bits (new bits; a receiver older
  than this change rejects a Status that carries them, so host and controller must be updated together): `secure_desktop` (input desktop ≠ `Default`), `no_user` (no user signed in on the
  console session: the logon screen), `locked` (`WTSSessionInfoEx` `WTS_SESSIONSTATE_LOCK`), `withheld` (placeholder
  sent, decision 1). The stream worker turns changes into `RemoteSessionLocked{locked, console_state}` for core.
- **Ctrl+Alt+Del**: the helper recognises Ctrl+Alt+Del and Ctrl+Alt+End (RDP's convention, for clients whose own OS
  eats Ctrl+Alt+Del) in the stream input and asks the service over its pipe; the service calls `SendSAS(FALSE)`
  (sas.dll), which needs policy `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System\SoftwareSASGeneration
  = 1` ("Services"). `--install-service` sets it and says so; `--uninstall-service` restores the previous value.
  Only a controller with `unlock` can trigger it.
- **Awareness on the secure desktop**: the helper shows the existing always-on-top, click-through banner ("RemoteWM:
  <controller> can see and control this screen") on whichever desktop it streams, including the logon / lock screen
  and UAC prompts (this also closes ADR 0013's gap that stream viewers were not announced).
- **Firewall**: `--install-service` adds an inbound allow rule for the service program (TCP companion port, UDP stream
  port); `--uninstall-service` removes it.
- Why a LocalSystem service and not less: capture of and injection into `Winlogon`, `SendSAS`, `WTSQueryUserToken`
  and starting a process in another session all require SYSTEM (or `SeTcbPrivilege`); there is no documented
  lower-privileged way. What runs as SYSTEM is kept small: the listener / TLS / enrolment code that already exists,
  the pipe relay, the helper launcher and the helper (capture + input). Window enumeration, app catalogue, launching
  programs and everything per-user stay in the unprivileged per-user host (ADR 0011: "never a service for per-window
  capture").

### 3. Sign-in, phase 1: the user types the password through the stream

Logon and lock screens are just the secure desktop in the stream: the user clicks, types the password or PIN on
their own keyboard, and the keys are injected as scancodes like any other (ADR 0013), so the endpoint's layout
applies. Nothing new is stored anywhere, nothing new travels on the wire, Windows Hello PIN / password / smart-card
providers all work as they do at the console, and MFA that Windows itself enforces is untouched. After sign-in the
input desktop becomes `Default`, the per-user host starts from the Run key in attached mode and core re-opens the
seamless tunnel at once (decision 7).

### 4. Agentless fallback (no service): RDP logon, then `tscon` to the console

On a tier-0 or per-user-only machine, an RDP logon creates a session in which the Run key starts `remotewm-host`;
`tscon <that session id> /dest:console`, run **elevated inside that session**, moves it to the physical console
without locking it and disconnects the RDP client, after which `remotewm-host` keeps running in what is now the
console session (the trick game-streaming hosts document for Windows 10/11 Pro). It needs an administrator token, ends
the RDP connection, and leaves the console unlocked for anyone in front of the screen. RemoteWM documents it as a
manual workaround (`docs/testing/windows-vm.md`) and does not automate it.

### 5. Linux

- **X11 lock screen inside the user's session** (xfce4-screensaver, kscreenlocker on X11, xscreensaver,
  gnome-screensaver on Xorg): the locker is an override-redirect window on the same X server, so the existing
  `remotewm-companion` + `remotewm-stream-host` (XDamage/XShm, XTest) already show and operate it; XTest events pass
  the locker's grabs. The sender reports the console state from logind (seat0's active session, `LockedHint`) and
  the session bus (`org.freedesktop.ScreenSaver` / `org.xfce.ScreenSaver` `GetActive`, for lockers that do not set
  `LockedHint`) in the stream `Status` flags like Windows. Lockers that switch VT to the greeter (light-locker) show the
  greeter, i.e. the case below.
- **Greeter (LightDM / SDDM / GDM on Xorg)**: a small root system service `remotewm-greeter-helper` (socket-activated
  unix socket, group `remotewm-greeter`) that, on request of the user's `remotewm-companion` (systemd user unit with
  linger, so it runs from boot), starts `remotewm-stream-host` against the greeter's X display with the `-auth` file
  of the root-owned X server serving it (LightDM `/var/run/lightdm/root/:N`, SDDM `/var/run/sddm/…`). The companion
  passes the session-secret and READY pipe ends as descriptors (SCM_RIGHTS) and writes the secret only after the
  helper said OK; the sender drops to `nobody` before it touches the network. Same identity, same listener, same
  `unlock` scope check (in the companion). Only when logind says seat0's active session is an X11 greeter. A sender
  whose display stops being what seat0 shows ends (exit 75), the controller re-arms, and the companion picks the
  display seat0 shows now: lock and sign-in are transitions between two senders, not a switch inside one.
- **GNOME**: GNOME Remote Login (gnome-remote-desktop's system daemon, RDP on its own port, GDM headless login
  sessions) is already a tier-0 path for a machine nobody is logged in to; it is documented as the GNOME path
  (checked on the GNOME VM, see "Status per OS": it refuses while a local session of the same user runs).
- **Wayland lock screens and greeters** (KDE Plasma 6 kscreenlocker / SDDM on kwin_wayland, GNOME Shell): no public
  API lets another process capture or inject into the locker or the greeter compositor; the RemoteDesktop/ScreenCast
  portals refuse or blank while locked by design. Not implemented; the options (a KWin plugin, KRdp — which runs in the
  user session and stops at the lock screen —, SDDM's X11 greeter `DisplayServer=x11`) are listed in
  "Status per OS".

### 6. Sign-in, phase 2 (opt-in per endpoint): "Sign in with saved credentials"

- **Mechanism: a minimal credential provider**, not typing into LogonUI. `remotewm-credprov.dll` registered under
  `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\{GUID}` by
  `--install-service --enable-saved-signin`. It enumerates **no tile** unless the service holds a pending one-shot
  credential for the current console session; then it exposes one tile for `CPUS_LOGON` / `CPUS_UNLOCK_WORKSTATION`,
  sets auto-logon and returns a `KERB_INTERACTIVE_UNLOCK_LOGON` serialization to LogonUI, which logs on as usual
  (LSA, policy, auditing, lockout counters all apply).
- Why not the alternatives: *typing into LogonUI* with `SendInput` depends on which provider/tile is active (Windows
  Hello PIN is the default for many accounts and has no password field), on focus and on the keyboard layout, and it
  turns the password into keystrokes that any keyboard filter on the endpoint sees; *AutoAdminLogon +
  DefaultPassword* stores the password on the machine and needs a reboot; `LsaLogonUser` from the service creates a
  logon session but cannot make the interactive console session. The credential provider is Microsoft's supported
  extension point for exactly this, runs in LogonUI (already SYSTEM) — no more privilege than the service already
  has — and the credential exists on the endpoint only in memory, for seconds.
- **Wire**: a new request `sign_in{session_id, username, domain, password}` (scope `logon`) on the pinned mTLS
  channel; the password is a vault secret delivered one-shot (ADR 0005), never logged, never in audit. The service
  hands it to the provider over `\\.\pipe\RemoteWMHost.credprov` (DACL SYSTEM only; the provider checks the server is
  the service), the provider consumes it once; it is wiped after use or after 60 s. Replay: TLS 1.3 + one request
  per connection + nothing stored; a captured request cannot be replayed without the controller's private key.
- **Policy**: off per endpoint (profile option `signin=saved`, default off); refused by core for endpoints in the
  `restricted` and `untrusted` trust zones; needs scope `logon` on the endpoint side and the vault credential of the
  endpoint's RDP profile on the controller side. Core asks for the vault to be unlocked and shows a confirmation.
- **Status**: designed here, **not implemented** in this change (see "Status per OS"); phase 1 covers sign-in.

### 7. Core and shell

- `Session.remote_console` and `EndpointStatus.console_state`: `user` | `locked` | `logon` | `secure_desktop` |
  `withheld` | `""` (unknown; no stream or an old host). `Session.remote_locked` (existing) is true for `locked`
  and `logon`. Set from `RemoteSessionLocked` (worker), shown in `remotewm endpoint show`, the inspector and the tile
  detail ("At the sign-in screen", "Locked", "Secure desktop (UAC / Ctrl+Alt+Del)", "Locked — not allowed to see the
  sign-in screen").
- **Automatic switch**: the shell shows the endpoint's desktop (the stream) as its RemoteWM virtual desktop while
  `console_state` is anything but `user`, even when the user chose "Hide" for a seamless host's desktop, with one
  notification ("win11 is at its sign-in screen — switch to its desktop to sign in"); it does not steal focus. Back
  at `user`, the user's choice applies again. Core re-opens the seamless tunnel immediately on the transition to
  `user` (no backoff wait), so the windows appear as soon as the per-user host is up.
- Core never types, stores or derives an endpoint password for phase 1; for phase 2 it only forwards the existing
  vault secret (decision 6).
- CLI: `remotewm endpoint sas <endpoint>` is not added: SAS travels as Ctrl+Alt+End in the stream, which every client
  can send. `remotewm companion enrol … --scopes …,unlock` is the only new knob.

### 8. macOS

Screen Sharing (VNC) already shows `loginwindow` and the lock screen and accepts the password; a tier-1 macOS host
can neither capture nor inject there (ScreenCaptureKit / CGEvent stop at the login window by design). Core therefore
falls back to the endpoint's VNC profile when a macOS `remotewm-host` stream reports `locked`/`logon` or the host is
unreachable while the VNC port answers — i.e. the existing stream fallback (ADR 0013) plus documentation. Not
verifiable here (no Mac).

## Security analysis

- **New SYSTEM attack surface.** The network-facing parts are unchanged code (TLS 1.3 with pinned certificates,
  enrolment, scopes, the AEAD UDP stream) but now run as SYSTEM instead of as a user, so a pre-auth bug in TLS or
  protobuf parsing becomes a SYSTEM compromise instead of a user one. Mitigations: nothing is parsed before the TLS
  handshake with a pinned client certificate except enrolment (one-time code with a per-address attempt limit); the UDP parser runs only
  after AEAD; the helper (SYSTEM, console session) parses only the decrypted stream input (fixed-size, fuzzed
  parsers) and two fixed lines from the service. A fuzzing campaign and a review of these paths are prerequisites
  for production use.
- **Local privilege boundaries.** The agent pipe is created by the user's process with a SYSTEM-only DACL and
  verified by session and user SID before any tunnel is relayed (pipe squatting by another user or session is
  refused). The helper inherits only its two pipes; the secret goes through a pipe, never argv, environment or
  files. State in `%ProgramData%` is SYSTEM + Administrators only (the identity key moves out of the user's profile,
  which also means a standard user can no longer read it).
- **What a controller with `unlock` can do**: everything a person at the console can do on the lock and logon
  screens — including trying passwords (Windows' own lockout policy applies; RemoteWM adds no retry loop) and
  answering UAC prompts as the signed-in user would. It cannot do anything a person at the console could not. Grant it
  like physical access.
- **Passwords.** Phase 1: the password exists only as keystrokes in the encrypted stream; nothing is stored.
  Phase 2: in memory of core (vault secret, one-shot), the TLS stream, the service and the provider for ≤ 60 s; never
  logged; audit records only "sign-in attempted / succeeded / failed" with the user name's hash.
- **Replay.** Stream: per-session exporter PSK + AEAD with a replay window (ADR 0013). Sign-in request: bound to one
  TLS session; nothing reusable is stored on either side.
- **Lost or stolen controller.** Its certificate is as good as physical access to every endpoint where it holds
  `unlock`. Revoke it on each endpoint (`--revoke`, or the tray); enrolment codes are one-time. Controller-side the
  identity key lives in the controller's data directory (ADR 0005 / design §31.2); protect it like an SSH key.
- **Enterprise policy.** The service is opt-in and needs an administrator; `SoftwareSASGeneration` is a documented
  policy and may be overridden by GPO (then Ctrl+Alt+Del is refused and reported). Machines where remote sign-in is
  unwanted simply never get the service or the scope; trust zones `restricted`/`untrusted` forbid phase 2.
- **Physical observers.** The lock screen stays locked to people at the machine; what the remote user types is
  visible on the endpoint's screen exactly as at the console (dots), and the awareness banner is shown on the secure
  desktop too.

## Consequences

- Tier-1 Windows hosts with the service are reachable from boot, and the lock screen / UAC / logon screen are part of
  the normal stream. The per-user install keeps working without administrator rights and without these features.
- RemoteWM now ships a SYSTEM component. Its threat model is above; it is **not for machines that matter before a
  security review**.
- Linux gets lock screens on X11 for free and the greeter through a root helper; Wayland locks and greeters stay out
  of reach until compositors offer an API. GNOME users should use GNOME Remote Login.
- Design §14.5 changes: for tier-1 Windows hosts with the service and endpoints granting `unlock`, RemoteWM shows and
  operates the remote lock/logon screen; it still never bypasses them.

## Status per OS (as built)

### Windows (as built, 2026-12-06)

Verified on a throwaway clone of the Windows 11 VM's `clean` snapshot (accounts `rwsadmin`, `rwsuser`; the main VM and
its `rwshost` console were not touched), controller = remotewm-core / remotewm-shell (offscreen) in the
`remotewm-stream` container, companion 127.0.0.1:13543 → guest 7443, stream UDP 7545. Evidence:
`docs/testing/evidence/unlock-windows-*.png`.

| Case | Result |
|---|---|
| Service from boot, nobody signed in | `--install-service` (admin, over SSH), `--enrol --machine --scopes health,seamless,stream,unlock`; the endpoint answers at the sign-in screen, `console: logon`, the stream shows LogonUI as the endpoint's RemoteWM desktop (`01`); a click through the stream dismisses the curtain (`02`); the password typed through the stream signs `rwsuser` in |
| Per-user host after sign-in | `rwsuser`'s Run-key `remotewm-host.exe` starts in **attached** mode (no socket, pipe server); the service verifies the pipe and relays the seamless tunnel; windows / catalogue / launch work (`03`) |
| (a) Lock → unlock | `LockWorkStation` → `console: locked`; the endpoint's desktop appears by itself in the pager / taskbar although its view was "hidden" (`04`, `05`); typing the password unlocks; the desktop hides again and Notepad is back (`06`) |
| (b) Reboot → sign-in | `Restart-Computer`; the stream retries through the reboot (no fallback) and shows the fresh sign-in screen (`10`); typed sign-in; the attached per-user host was connected 15 s after the password was entered (core re-opens the tunnel on `logon → user`) |
| (c) UAC | an elevation by the standard user shows the credential prompt on the secure desktop (`console: secure_desktop`, `07`); typing `rwsadmin`'s password and clicking Yes opens an elevated cmd (`08`) |
| (d) Ctrl+Alt+Del | Ctrl+Alt+End into the endpoint's desktop → helper → service `SendSAS(FALSE)` → the security options screen (`09`); audited `{"op":"sas","result":"sent"}` |
| Awareness | the helper's banner "RemoteWM: <controller> can see and control this screen" on the sign-in screen and the user's desktop (excluded from capture: seen at the machine only, `unlock-windows-console-banner-signin-screen.png`) |
| Without `unlock` | a second controller enrolled with `health,stream` only: `console: withheld`, the placeholder instead of the sign-in screen (`11`); its click did not dismiss the lock curtain (input dropped) |
| (e) Saved-credential sign-in | not implemented (decision 6, designed only) |

Found and fixed while verifying: keys typed at the lock screen went to the seamless agent (they carried an agent
window id) and the password arrived empty — core now routes all input of a session whose console is not `user` to
the stream; a stream that had been up fell back to the profile's VNC/RDP on the first failed reconnect during a
reboot (ADR 0013 rule) — it now keeps reconnecting through the stream once it was up in that session; the in-place
retry left the old surface registered (stale image) — dropped; the first `user` state was never reported.

Not verified on Windows: fast user switching / RDP taking the console (helper ends, controller re-arms), multi-monitor, a GPU (the VM has the
Microsoft Basic Display Adapter), the firewall rule on a profile that prompts, Windows Hello PIN / smart card at the
sign-in screen (typing a password only), the agentless `tscon` workaround (decision 4: documented, not run).
Known rough edges: one typed sign-in right after boot was rejected (keys typed while LogonUI was still busy; retyping
worked; a test string typed into the box arrived exact); a seamless popup of a window on another RemoteWM desktop can
show above the endpoint's desktop; the helper's banner says "can see and control" also to a withheld controller; with a
fixed `stream.udp_port` a second controller's stream replaces the first one's (as in ADR 0013).

### macOS

Nothing built (decision 8): the existing VNC profile is the path; no Mac to verify on.

### Linux (as built)

- **Sender** (`tools/stream-host`): `console_state.{h,cpp}` (sd-login + sd-bus, libsystemd LGPL, dynamic; pure
  `decideConsole()` unit-tested in `tools/stream-host/tests/console_state_test.cpp`), polled every 250 ms on the
  capture thread. `--console-policy withhold|show|handoff` picks what a locked console / a greeter / another
  session gets: `withhold` (no `unlock`): a neutral padlock placeholder frame, all input dropped, flag `withheld`;
  `show`: an in-session locker on our display is shown and operable, a greeter elsewhere gets the placeholder;
  `handoff`: as `show`, but when seat0 switches to a greeter the sender ends (exit 75) so the controller re-arms
  through the helper. `--greeter` (helper-started): ends once seat0 shows a user session. `--run-as USER` drops
  privileges after the X connections are open.
- **Companion** (`apps/companion/server/stream_service.cpp`): scope `unlock` implemented (`health` lists it when
  the stream is available); policy from the controller's `unlock`; with `unlock` and the helper socket present
  (`stream.greeter_socket`, default `/run/remotewm-greeter.sock`, `off` disables) it asks the helper first and falls
  back to the user's display on `NOT_GREETER`. A fixed `udp_port` now serves one session at a time (a re-arm
  replaces it, as on Windows). Revoking `unlock` ends that controller's sessions within ~2 s.
- **Helper** (`tools/stream-host/greeter_helper.cpp`, units `apps/companion/packaging/remotewm-greeter-helper.{socket,service}`):
  peer is root or in group `remotewm-greeter` (socket mode 0660 + `SO_PEERCRED`/`getgrouplist`), seat0's active
  session must be an X11 greeter, the X authority must be a root-owned, not group/world-writable `-auth` file of a
  root X server; tile codecs only; at most 2 greeter streams; the connection lives as long as the sender.
- **Worker** (`workers/stream`): repeats the last console state after CONNECTED (core resets it on connect, and the
  first Status usually arrives during the handshake).
- **Verified on the XFCE VM** (Xubuntu 26.04, LightDM 1.32 + lightdm-gtk-greeter, X11; companion as a user unit with
  linger, helper socket-activated; controller = remotewm-core + offscreen remotewm-shell in the remotewm-stream
  image, `tests/vm/linux/unlock-client.sh`; screenshots in `/mnt/data/RemoteWM/vm/shots/`):
  - user desktop through the stream, console `user` (`xfce-unlock-01-user.png`);
  - `dm-tool lock` (what `xflock4` does without a locker): the user-display sender ends, ~6 s later the greeter's
    lock screen is shown through the helper, console `locked` (`xfce-unlock-02-locked.png`); the password typed in
    RemoteWM unlocks it and the stream returns to the user's display, console `user` (`xfce-unlock-04-unlocked.png`);
  - a second controller without `unlock`: padlock placeholder, console `withheld`, its typed text never reached the
    greeter (`xfce-unlock-05-withheld.png`, `xfce-unlock-06-greeter-after-viewer.png` shows the empty field);
  - reboot with autologin off: the boot greeter ("Log In"), console `logon` (`xfce-unlock-07-boot-greeter.png`);
    signing in through RemoteWM brings up the session and the stream follows it (`xfce-unlock-09-signed-in.png`);
  - in-session locker (xfce4-screensaver, installed for the test): detected through `org.xfce.ScreenSaver`
    (`LockedHint` stays `no`), shown on our own display and unlocked by typing (`xfce-unlock-10-screensaver-locked.png`,
    `xfce-unlock-11-screensaver-unlocked.png`).
  The VM was restored afterwards (autologin, packages, units, group, linger, forwards).
- **Superseded for the KDE Plasma lock screen by ADR 0015 (2026-12-07):** KWin's privileged output screencast
  (granted to `remotewm-stream-host` through its desktop file) shows kscreenlocker and `fake_input` reaches it; the
  stream's console state follows logind's `LockedHint`; unlocking by typing the password through RemoteWM was verified.
  The SDDM Wayland greeter remains out of reach (below).
- **KDE VM** (Kubuntu 26.04, Plasma 6.6.7 Wayland, SDDM 0.21 with `DisplayServer=wayland`, greeter on
  `kwin_wayland --no-lockscreen`; no Xorg server installed): not supported. The Wayland greeter offers no capture or
  injection to another process (the helper refuses it: "only X11 greeters can be streamed"); kscreenlocker draws in
  KWin, and the portals do not serve another client while locked. KRdp could not be judged here: its frames were
  black for xfreerdp3 both locked and unlocked (the H.264-only KRdp vs H.264-less FreeRDP finding of
  `docs/testing/linux-vms.md`). Feasible routes, not built: SDDM `DisplayServer=x11` (+ xserver-xorg) makes the
  greeter work with the helper; a Plasma X11 session's kscreenlocker answers `org.freedesktop.ScreenSaver` on
  `/ScreenSaver` (handled, unverified); a KWin plugin/effect for the Wayland lock screen.
- **GNOME VM**: GNOME Remote Login (port 13395) shows GDM through RDP (`gnome-remote-login-greeter.png`); signing in
  as `rws` while the autologin session of `rws` runs ends at GDM's "Session Already Running … log out from the local
  session or force stop it" (`gnome-remote-login-signed-in.png`): Remote Login is the GNOME path for a machine that
  is up but nobody is logged in to; it does not unlock an existing local session. A GNOME lock screen on Wayland is
  out of reach as above.
- **Not done (Linux)**: phase 2 (`logon`) is not implemented; the greeter on Wayland; GDM on Xorg runs its X server
  as `gdm` (rootless), which the helper's root-owned check refuses (untested); the awareness banner on the greeter.
