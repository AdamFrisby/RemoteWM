# RemoteWM — Remote Window Manager

Computers are tiles, and their windows are yours. RemoteWM treats every remote machine (over RDP or VNC) as a live,
keyboard-addressable surface on a spatial workspace that survives dock/undock, sleep, and endpoint reboots, and in
Desktop mode it manages the remote machines' application windows as local windows, so your whole fleet feels like one
desk.

Naming: the product is RemoteWM, and binaries, libraries and the code use the `remotewm` prefix (`remotewm-core`,
`remotewm-shell`, the `remotewm` CLI). The design documents still use the original working title, Remote Workspace Shell
(formerly abbreviated RWS).

**Status: early implementation; the Linux controller works end to end against Linux endpoints.** The design contract is
[`docs/product/remote-workspace-shell-design.md`](docs/product/remote-workspace-shell-design.md); per-requirement
status with evidence is in [`docs/testing/traceability.md`](docs/testing/traceability.md) (147 requirements:
104 tested, 10 implemented-untested, 21 partial, 12 not implemented — derived by static inspection on 2026-12-05).

![Five endpoints in one workspace](docs/architecture/e2e-demo-five-endpoints.png)

### What works today

- `remotewm-core` daemon: endpoint, workspace and per-display variant state in SQLite; encrypted credential vault;
  process-per-session worker supervision with crash recovery; identity pinning with trust-on-first-use review;
  focus/input gating; lock and sleep shielding (logind / ScreenSaver); session persistence and visibility policies;
  audio and clipboard policy; Wake-on-LAN directly or through an enrolled relay; redacted diagnostics.
- Transport: frames in sealed memfd rings passed by file descriptor; credentials delivered to workers over a
  one-shot descriptor.
- `remotewm-vnc-worker`: in-house RFB 3.8 client (Raw/CopyRect/RRE/Hextile/ZRLE/Tight incl. JPEG, VncAuth, VeNCrypt
  TLS/X509, UTF-8 clipboard, resize), verified against TigerVNC.
- `remotewm-rdp-worker`: FreeRDP 3 (NLA/TLS, certificate pinning, input, clipboard, audio playback, multi-monitor,
  dynamic resolution), verified against xrdp and FreeRDP shadow. See `workers/rdp/README.md` for the matrix.
- `remotewm-shell`: Qt Quick workspace; geometry solved by the layout engine with one window per display and hot-plug;
  input through the tested router (Leader, slots, directional focus, safe focus transitions); overview, command
  palette, zone editor, identity review, shield curtain; Wayland shortcut inhibition and pointer lock.
- Virtual desktop projection: publish an endpoint virtual output as a screen through the companion's authenticated
  tunnel (Linux, Xvnc dedicated-virtual-output provider).
- Seamless application windows (ADR 0009): each remote X11 window as its own local window with a host-coloured
  frame, streamed per window so overlapping remote windows do not bleed through, with input injection.
- Desktop mode (ADR 0010, **experimental**): `remotewm-shell --mode desktop` is a window manager whose windows are
  remote application windows from several hosts: host-coloured frames, task bar grouped per host and application,
  launcher with each host's load, free memory and application catalogue, Alt+Tab and overview with live
  thumbnails, snapping, virtual desktops, placement history per display arrangement. Several controllers can
  attach to the same endpoints: position, minimise and stacking are local to each, size and maximise are shared,
  and a window another client is focused on carries that client's colour and name. Run end to end against the
  dockerised endpoints with two cores and two shells (below; evidence in the appendix of
  [`docs/testing/traceability.md`](docs/testing/traceability.md)).
- `remotewm` CLI, mTLS companion (relay wake, projection, tunnels), X11 seamless-window agent (protocol v1–v3).
- Agentless Windows (ADR 0011 tier 0), verified against a real Windows 11 VM over RDP: NLA login, typing and
  clicks, clipboard both ways, dynamic resolution; in Desktop mode the endpoint is its own virtual desktop (live
  thumbnail in the pager and overview); **RemoteApp** (`remotewm remoteapp add`, `seamless=rail`): Notepad, Calculator
  and Explorer launched from the pinned list appear as framed windows streamed per window, with move, shared
  resize / maximise, close, menus and typing. `remotewm-shell` now starts in Desktop mode unless told otherwise.
- Windows with `remotewm-host` (ADR 0011 tier 1), verified against a Windows 11 VM: no RDP session at all (the console
  remotewm-host shows is never taken over); Notepad, Calculator, Terminal and Explorer as framed windows streamed per
  window, launched from the start menu with the host's catalogue and statistics, two controllers at once.
- RDP with H.264 (AVC420) when built against our FreeRDP + OpenH264 route: KDE's KRdp verified.
- File drag and drop (ADR 0012, Desktop mode): local files dropped on a remote window arrive as a real drop in that
  application — on Linux hosts with the agent (verified with Thunar in an XFCE VM, incl. a 1 GiB file the
  application could read while it was still arriving), and on Windows without anything installed by "drop by
  paste" through the RDP clipboard (verified into a RemoteApp Explorer folder and onto the desktop). Files dragged
  out of a remote file manager land in a local application or in another host's window; files copied on Windows
  can be fetched to this computer from the transfers tray. Cursor badge, landing marker, transfers tray and a
  cross-zone confirmation; every transfer is checked and audited by core (never file names). Verified with real
  drags under Xvfb (`tests/dnd-e2e/harness.sh`), not yet by a person on a live desktop.

- **RemoteWM native stream** (ADR 0013): an endpoint whose `remotewm-companion` (Linux) or `remotewm-host` (Windows)
  grants scope `stream` shows its desktop through a low-latency UDP stream instead of RDP/VNC — lossless zstd
  tiles, keyed from the companion's mTLS channel (TLS exporter; no secret on a wire, command line or file), input
  back over the same session, the remote cursor drawn locally. Falls back to the profile's RDP/VNC automatically
  when the stream cannot start; `remotewm endpoint show` and the shell's inspector say which transport is in use and
  why. Verified end to end on Linux X11 (tiles and Desktop mode, latency lab on a LAN profile: key echo 6.6 ms vs 14.6 ms over VNC and 12.1 ms (p95 41.6) over RDP through the same shell, full-screen change 19 ms vs 45 / 76 ms — [details](docs/performance/latency.md)) and against the
  Windows 11 VM (DXGI Desktop Duplication in remotewm-host).

- **Lock screen and sign-in before login** (ADR 0014): with the optional, admin-installed **RemoteWM Host Service**
  (`remotewm-host.exe --install-service`), a Windows host answers from boot; its stream follows the secure desktop, so
  the sign-in screen, the lock screen, UAC prompts and the Ctrl+Alt+Del screen (Ctrl+Alt+End) appear as the
  endpoint's RemoteWM desktop — shown automatically while the console is not at the user's desktop — and are operated
  by typing and clicking; after sign-in the user's own remotewm-host attaches to the service and the windows come back
  by themselves. Needs the new scope `unlock` (never granted by default). Verified on a Windows 11 VM: sign-in after
  boot and after a reboot, lock / unlock, UAC with admin credentials, Ctrl+Alt+Del
  (`docs/testing/evidence/unlock-windows-*.png`). Linux: X11 lock screens and the LightDM greeter (root helper) on
  the XFCE VM; GNOME Remote Login documented as the GNOME path; Wayland locks and greeters (KDE, GNOME) not reachable.

- **Windows controller** (ADR 0016): `remotewm-core`, `remotewm-shell` (tiles and Desktop mode), the RDP / VNC / stream
  workers and the `remotewm` CLI run natively on Windows 10/11 x64 — cross-built from Linux (`scripts/winsdk.sh`),
  installed per user without administrator rights by `remotewm-setup.exe`. Same security model: named pipes with
  core-brokered handles, frame rings in fixed-size sections, workers in job objects at Low integrity, a DPAPI-sealed
  vault. Verified in a Windows 11 VM against the Linux VMs: VNC and RDP tiles, Desktop mode, Win key / Alt+Tab
  captured for the remote, a file dropped from Explorer, the native stream
  (`docs/testing/evidence/windows-controller-*.png`, `docs/testing/windows-controller.md`). The installer is not
  code-signed yet (SmartScreen warns).

![Desktop mode: windows of four hosts in one window manager](docs/architecture/e2e-desktop-mode.png)

Windows 11 without anything installed: RemoteApp windows in Desktop mode (the File menu is a window of its own),
and the full remote desktop as its own virtual desktop.

![RemoteApp windows from Windows 11](docs/architecture/e2e-windows-remoteapp.png)
![A Windows 11 desktop as a RemoteWM virtual desktop](docs/architecture/e2e-windows-agentless-desktop.jpg)

Two controllers ("laptop" left, "desk" right) on the same endpoints: each has its own arrangement, the terminals
the other one is typing in carry its colour and name.

![Two clients on the same remote windows](docs/architecture/e2e-desktop-mode-two-clients.png)

File drag and drop: a 1 GiB drop on Thunar in an XFCE VM (the application already copies from the lazily filled
files; landing marker and transfers tray), and drop by paste into a Windows 11 RemoteApp Explorer.

![Dropping 1 GiB onto Thunar on a Linux host](docs/architecture/e2e-dnd-linux-1gib-lazy-drop.png)
![Drop by paste into a Windows RemoteApp](docs/architecture/e2e-dnd-windows-remoteapp-paste.png)

The RemoteWM native stream (ADR 0013): a Linux desktop as its own virtual desktop in Desktop mode, and Windows 11
through remotewm-host (DXGI capture) in a tile, with the last line typed through the stream.

![A Linux desktop through the native stream in Desktop mode](docs/architecture/e2e-stream-desktop-mode.png)
![Windows 11 through the native stream: typing into Notepad](docs/architecture/e2e-stream-windows-notepad.jpg)

### Known gaps (not exhaustive)

- Linux controller only. Windows has been tested as an agentless RDP endpoint and with remotewm-host in one Windows 11 VM (audio from
  Windows did not negotiate there; multi-monitor not tried); macOS not at all.
- The shell has been verified headlessly and under Xvfb/weston/headless KWin with synthetic and `xdotool` input,
  not by a person on a live desktop session. Wayland shortcut inhibition needs `--fullscreen` or
  `--inhibit-shortcuts`; a global Leader while the shell is unfocused (portal) is not implemented.
- RDP gateway is implemented but has never met a real gateway; HTML clipboard is unit-tested only; drive
  redirection negotiates but file I/O is unverified.
- Projection providers: only the Linux dedicated-virtual-output provider exists; active-only/independent
  projection of existing desktops, Windows and macOS providers are not implemented. Seamless agents exist for X11
  and Windows (remotewm-host); the macOS remotewm-host (`hosts/remotewm-host/macos`) is implemented but has never run
  on a Mac, and there is no Wayland agent. RDP RemoteApp works on client Windows only with the
  `TSAppAllowList\fDisabledAllowList=1` policy, with full program paths (no `||alias`), one session per user.
- Tier 1 Windows (`remotewm-host`) without an RDP session is verified in one Windows 11 VM only, driven by scripts.
  remotewm-host paces bursts of injected keys (Windows 11 Notepad read Shift late and typed `.` for `>` otherwise), so
  a long burst of pasted-in key events goes in at roughly 50-100 characters per second.
- RDP H.264 needs a FreeRDP built with it (`scripts/freerdp-h264.sh`, Cisco's OpenH264 binary downloaded by the
  user); Ubuntu's FreeRDP has none, and KRdp then refuses (reported, not retried). AVC444 and H.264 from GNOME /
  Windows were not exercised (both chose other codecs).
- Client-to-core secrets still travel inline on the per-user socket (wiped after use). The newer companion,
  seamless and RDP channel code has not had a security review; see
  [`docs/security/review-2026-12-05.md`](docs/security/review-2026-12-05.md).
- Desktop mode has only been driven by scripts (offscreen, and Xvfb with `xdotool`), with both controllers on one
  machine, against X11 test containers running xterm, xclock, xeyes and xcalc: no real desktop applications
  (menus, popups, dialogs, real window icons), no real multi-monitor or HiDPI set-up, no slow links. A shell that
  starts, and a window activated in it, takes the remote keyboard focus, so two clients see each other's focus
  border move around; two clients resizing one window fight (last request wins). With another client attached
  and a different display arrangement, every window offers "apply my size" because history is scaled. The
  scaled presentation of a window maximised for another client's larger work area is tested with the demo
  backend only. No Wayland agent, and the macOS remotewm-host is unverified: desktop mode is X11 endpoints,
  Windows with remotewm-host (tier 1) and RemoteApp windows.
- Native stream (ADR 0013): bespoke UDP only (no QUIC session yet, no TCP fallback when UDP is blocked), no
  congestion/rate controller (fine on a LAN, not yet for Wi-Fi/WAN), lossless tiles only in the product path
  (hardware video is in the library but not selected automatically), no resize/multi-monitor/audio/clipboard over
  the stream (clipboard and files keep using the agent / RDP / VNC channels), Wayland capture not implemented, no
  fuzzing campaign or security review yet. A UDP port must be reachable on the endpoint (fixed `stream.udp_port`
  for firewalls / NAT forwards). On Windows: primary monitor only; the secure desktop (UAC, lock, sign-in) needs the optional host service (ADR 0014),
  remotewm-host's banner and tray do not yet count stream viewers; latency to the VM was not measured.
- Remote unlock (ADR 0014): typed sign-in only (saved-credential sign-in through a credential provider is designed,
  not built); the host service is a SYSTEM component listening on the network and needs a security review; Wayland
  lock screens / greeters and macOS are not covered (macOS: use the VNC profile); verified in VMs only.
- No native GPU frame sharing, profile sync or controller handoff (design milestones 4–5).

### Try it

    scripts/demo.sh up      # builds in the dev container, starts 5 dockerised RDP/VNC test endpoints + remotewm-core
    scripts/demo.sh shell   # opens the shell (Leader = Ctrl+Space; 1-5 focus, E review identity, X seamless windows)
                            # add --fullscreen to let Alt+Tab, Meta etc. reach the focused remote on Wayland
    scripts/demo.sh shell --mode desktop   # the same endpoints as one window manager (Meta = launcher, Alt+Tab,
                            # Meta+arrows snap, Meta+Tab overview; <Leader> Shift+D switches mode at run time)
    scripts/demo.sh up2 && scripts/demo.sh shell2 --mode desktop   # a second, independent client ("desk")
    scripts/demo.sh down; scripts/demo.sh down2

The demo uses isolated state and an unprotected development vault key; it never touches your real keyring.
`remotewm-shell --demo` (add `--mode desktop`) runs the UI alone against a simulated backend.

## Features (target, per the design)

- RDP via FreeRDP and VNC via an in-house RFB 3.8 client, each in its own sandboxable worker process
- Saved workspaces, multi-display and ultrawide zoning, Stable Canvas resolution policy
- Deterministic keyboard model (Leader, slots, directional focus), safe focus transitions
- Encrypted credential vault, lock shielding, clipboard trust zones, Wake-on-LAN
- Virtual desktop projection (P1)
- Seamless application windows with host-coloured frames: **experimental** (ADR 0009)
- Desktop mode, a window manager for remote application windows shared by several controllers: **experimental** (ADR 0010)
- Optional Linux "shell appliance" session using Cage

## Architecture

```mermaid
flowchart TB
    User[Keyboard / Pointer / Displays / Audio]
    Shell[remotewm-shell<br/>Qt Quick workspace UI]
    Core[remotewm-core<br/>state, policy, vault, orchestration]
    CLI[remotewm-cli]
    RDP1[remotewm-rdp-worker<br/>session A]
    VNC1[remotewm-vnc-worker<br/>session B]
    DB[(SQLite<br/>non-secret state)]
    Vault[(Encrypted vault<br/>OS-sealed key)]
    Companion[remotewm-companion<br/>projection provider / relay]
    EP1[Windows endpoint]
    EP3[macOS / Linux endpoint]
    User <--> Shell
    Shell <--> Core
    CLI <--> Core
    Core <--> DB
    Core <--> Vault
    Core <--> RDP1
    Core <--> VNC1
    RDP1 <--> EP1
    VNC1 <--> EP3
    Core <-. authenticated control .-> Companion
    RDP1 -- shared frames --> Shell
    VNC1 -- shared frames --> Shell
    Shell -- timestamped input --> RDP1
    Shell -- timestamped input --> VNC1
```

Full diagram: design section 20.1. Decisions: [`docs/adr/`](docs/adr/README.md).

## Repository layout

| Path | Contents |
|---|---|
| `apps/` | `shell` (Qt Quick UI), `core` (daemon), `cli`, `companion` |
| `workers/` | `rdp` (FreeRDP), `vnc` (in-house RFB) |
| `libs/` | domain, ipc, frame, layout, input, desktop, storage, vault, network, wol, clipboard, audio, projection, seamless, render, ... |
| `schemas/proto/` | Protobuf contracts |
| `tools/`, `tests/` | Test servers/probes and cross-module tests |
| `docs/` | Design, architecture, ADRs, security, testing, protocol |
| `packaging/`, `scripts/`, `third_party/` | Packaging, helper scripts, dependency manifest |

Conventions and ownership: [`docs/architecture/module-map.md`](docs/architecture/module-map.md).

## Build, test

No host toolchain is needed; everything runs in the `remotewm-dev` Docker image (Ubuntu 26.04, GCC 15, Qt 6, FreeRDP 3).

```sh
docker build -t remotewm-dev -f docker/dev.Dockerfile docker     # or REMOTEWM_DEV_BUILD_IMAGE=1 scripts/dev.sh true
scripts/build.sh dev            # configure + build preset "dev" -> build/dev
scripts/test.sh dev             # ctest (add -LE integration to skip server-backed tests)
scripts/build.sh asan && scripts/test.sh asan   # ASan + UBSan
scripts/format.sh --check       # clang-format
scripts/check-licenses.sh; scripts/check-secrets.sh
```

Presets: `dev` (RelWithDebInfo, Ninja, ccache), `asan`, `release`. Build a subset with
`REMOTEWM_MODULES="libs/base;libs/layout" scripts/build.sh dev`. Raw equivalent:
`scripts/dev.sh cmake --preset dev`.

## Install on Ubuntu / Kubuntu (controller)

```sh
scripts/package-deb.sh              # build/deb/remotewm_<version>_amd64.deb (also a CI artifact)
sudo apt install ./build/deb/remotewm_*_amd64.deb
```

Then start "RemoteWM" from the launcher: the first start walks through the setup (Leader key, display mode,
clipboard default, first machine, connection test). `remotewm-core` runs as a systemd user service
(`journalctl --user -u remotewm-core`); "Report a problem" in the command palette bundles redacted logs.
Details: [packaging/linux/README.md](packaging/linux/README.md); tested on Plasma 6.6 Wayland:
[docs/testing/kde-controller.md](docs/testing/kde-controller.md); long-run robustness: [docs/testing/soak.md](docs/testing/soak.md).

## Running binaries on the host

The image matches the host distro, so binaries in `build/<preset>/bin/` run directly on an Ubuntu 26.04 host with
the runtime libraries (Qt 6, FreeRDP 3, libsodium, SQLite) installed:

```sh
build/dev/bin/remotewm-core &
build/dev/bin/remotewm-shell        # on Wayland; use QT_QPA_PLATFORM=offscreen for headless
build/dev/bin/remotewm --help
```

Binary names follow the design; not all exist yet.

## Security

See [SECURITY.md](SECURITY.md). Never expose RDP/VNC to the public internet.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

## Licence

MIT, see [LICENSE](LICENSE). Dependencies: `third_party/manifest.lock`. No GPL code is linked into shipping targets.
