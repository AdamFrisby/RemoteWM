# Linux desktop test VMs (KDE Plasma, GNOME, XFCE)

Three reproducible Ubuntu 26.04 desktop VMs under KVM for interoperability tests of the RemoteWM controller against
real desktop environments: what an ordinary user's built-in remote access offers (ADR 0011 tier 0), the X11
seamless agent against a real window manager and real applications (ADR 0009/0010), the agent on XWayland, and
two RemoteWM clients on different desktops attached to the same endpoints (ADR 0010).

Everything is driven by `scripts/linuxvm.sh`; guest-side scripts and test helpers live in `tests/vm/linux/`.
The packaged controller running inside the KDE VM's Plasma session: [kde-controller.md](kde-controller.md).
Results of the 2026-12-06 run are in [Results](#results-2026-12-06) and [Findings](#findings); the Wayland
`remotewm-host` assessment is at the end.

## Requirements

- KVM (`/dev/kvm` writable), QEMU (`qemu-system-x86_64`, `qemu-img`), `genisoimage`, `openssl`, `python3`,
  OpenSSH client, `curl`. No root.
- About 10 GB per VM under `/mnt/data` (40 GB sparse qcow2 overlays on the 0.8 GB cloud image; after provisioning
  and two snapshots: KDE ~7 GB, GNOME ~5 GB, XFCE ~3.5 GB).
- RAM: KDE 6 GB, GNOME 6 GB, XFCE 4 GB (4 vCPUs each). `start` refuses to start a VM if fewer than
  `LINUXVM_MIN_FREE_GB` (20) GB would remain available.
- The `remotewm-dev` image for building the binaries under test (`scripts/dev.sh`).

## Layout (nothing in /tmp, nothing secret in the repo)

| Path | What |
|---|---|
| `/mnt/data/RemoteWM/vm/images/resolute-server-cloudimg-amd64.img` | Ubuntu 26.04 cloud image (backing file, read-only use) |
| `/mnt/data/RemoteWM/vm/linux-<vm>/disk.qcow2` | the VM's disk: qcow2 overlay with internal snapshots |
| `/mnt/data/RemoteWM/vm/linux-<vm>/logs/` | `serial.log` (cloud-init progress, `RemoteWM:` lines), `qemu.log`, `access.log`, screenshots taken by the scripts |
| `/mnt/data/RemoteWM/vm/linux-<vm>/run/` | `qemu.pid`, `qmp.sock` (screendumps and real input), `qga.sock` (qemu-guest-agent) |
| `/mnt/data/RemoteWM/vm/secrets/` (0700) | `<vm>-rws-password.txt` (test user), `<vm>-vnc-password.txt` (VncAuth, 8 chars), `linux-<vm>_ed25519[.pub]` — all 0600 |
| `/mnt/data/RemoteWM/vm/shots/` | screenshots of the test runs (shell offscreen captures and VM consoles) |
| `/mnt/data/RemoteWM/vm/remotewm-host-client/` | isolated host-side `remotewm-core` state of `tests/vm/linux/remotewm-vms.sh` |
| `/mnt/data/RemoteWM/vm/LINUX-READY` | ports and secret file paths of all three VMs (`scripts/linuxvm.sh ready`) |
| `/mnt/data/RemoteWM/build/linuxvm` | build tree of the binaries under test (source: a `git archive` export in `build/linuxvm-src`) |

## Use

    scripts/linuxvm.sh <vm> create            # unattended: cloud image + cloud-init, ~10-30 min, snapshot "clean"
    scripts/linuxvm.sh <vm> start | stop | status | info | session
    scripts/linuxvm.sh <vm> ssh [command]     # key-only SSH as user rws (passwordless sudo)
    scripts/linuxvm.sh <vm> screenshot F.png  # QMP screendump of the console (what a person would see)
    scripts/linuxvm.sh <vm> input click X Y | type TEXT | key ctrl-alt-t | drag X1 Y1 X2 Y2 | scroll X Y N
    scripts/linuxvm.sh <vm> access            # enable the DE's built-in remote access (below)
    scripts/linuxvm.sh <vm> agent             # run remotewm-seamless-agent in the user's session (+ relay on guest 5950)
    scripts/linuxvm.sh <vm> snapshot NAME [--force] | revert NAME | snapshots   # VM stopped
    scripts/linuxvm.sh ready                  # write /mnt/data/RemoteWM/vm/LINUX-READY

`create` is resumable: if the wrapper dies after cloud-init finished (or while it runs), running `create` again
waits for the provisioning power-off and does the post-install steps. `input` sends REAL input events through QMP
(`input-send-event` on the usb-tablet / keyboard); it is how consent dialogs are answered like a person would.

Host-side RemoteWM client (isolated core, dev vault sealer, own runtime dir `$XDG_RUNTIME_DIR/remotewm-linuxvm`):

    tests/vm/linux/remotewm-vms.sh up              # core + endpoints for all VMs, credentials from the secret files on stdin
    tests/vm/linux/remotewm-vms.sh shell [--mode desktop]
    tests/vm/linux/remotewm-vms.sh shot NAME 'SCRIPT' [--mode tiles|desktop]   # offscreen capture -> vm/shots/NAME.png
    tests/vm/linux/remotewm-vms.sh remotewm <cli args> | status | down

Second client inside a VM (default GNOME), reaching the other VMs through the host (guest `10.0.2.2`):

    tests/vm/linux/client-in-vm.sh gnome install | up | shell --mode desktop --fullscreen | script 'STEPS' | down

Probes (stdlib Python, password from a file): `vnc_clip.py` (ClientCutText / ServerCutText / Extended Clipboard
dump), `vnc_keys.py` (KeyEvent typist, burst or paced), `state.py` (pretty-prints `STATE` lines of `remotewm-shell --script`).

## VMs, ports and accounts

| VM | Desktop | Session | Display manager | RAM | SSH | RDP | VNC | agent | console VNC | extra |
|---|---|---|---|---|---|---|---|---|---|---|
| `kde` | Kubuntu 26.04, Plasma 6.6.7, KWin 6.6.7 | Wayland | SDDM autologin | 6 GB | 12223 | 13392 (KRdp) | 15992 (Krfb) | 13452 | 5960 | – |
| `gnome` | Ubuntu 26.04 GNOME Shell 50.1 | Wayland | GDM autologin | 6 GB | 12224 | 13393 (grd desktop sharing) | 15993 (unused) | 13453 | 5961 | 13395 → guest 3390 (grd remote login) |
| `xfce` | Xubuntu core 26.04, xfwm4 | X11 (Xorg) | LightDM autologin | 4 GB | 12225 | 13394 (xrdp) | 15994 (x11vnc) | 13454 | 5962 | – |

All ports are QEMU user-mode `hostfwd` on 127.0.0.1 only (RDP also UDP). Guest side: SSH 22, RDP 3389, VNC 5900,
agent relay 5950 (the agent itself binds guest 127.0.0.1:5951). Test user `rws` in every VM, password in
`secrets/<vm>-rws-password.txt`, VNC password in `secrets/<vm>-vnc-password.txt`, SSH key `secrets/linux-<vm>_ed25519`.
Passwords never appear on a command line: the cloud-init seed carries only a SHA-512 crypt hash (seed ISO 0600,
deleted after create), guest-side scripts get secrets on SSH stdin.

Common provisioning (`tests/vm/linux/provision.sh`, run by cloud-init): `linux-image-generic` (the cloud image's
kernel lacks sound/DRM modules), unattended-upgrades/apt timers disabled, `sleep/suspend/hibernate` targets masked,
autologin into the graphical session, screen lock/blanking off (KDE: `kscreenlockerrc`, `powerdevilrc`; GNOME:
system dconf db `local`; XFCE: light-locker/xfce4-screensaver purged, xfce4-power-manager DPMS off, `xset s off -dpms`).

## Snapshots

| Name | State |
|---|---|
| `clean` | provisioned desktop with autologin, no remote access enabled, no RemoteWM software |
| `access` | after `access` (+ `agent`): built-in remote access configured, agent units installed, consent dialogs answered once |

Revert needs the VM stopped: `scripts/linuxvm.sh <vm> stop && scripts/linuxvm.sh <vm> revert clean && scripts/linuxvm.sh <vm> start`.

## Built-in remote access per desktop ("agentless", ADR 0011 tier 0)

### KDE Plasma 6.6 (Wayland)

**KRdp 6.6.4** (`krdp` package, System Settings > Remote Desktop). `access-kde.sh` writes what the KCM writes to
`~/.config/krdpserverrc`: `SystemUserEnabled=true` (log in with the account's own password through PAM — no KWallet
involved), `Autostart=true` (enables the systemd user unit `app-org.kde.krdpserver.service`), port 3389, and a
certificate. Needed, in order:

1. A TLS certificate. `krdpserver` does not generate one (it exits: `A valid TLS certificate ("") and key ("") is
   required`); the KCM does when opened, `openssl req -nodes -new -x509 -days 1 -batch` into
   `~/.local/share/krdpserver/krdp.{crt,key}`, and never renews it — a 1-day self-signed certificate. The script
   uses the same files with 3650 days (`KRDP_CERT_DAYS=1` reproduces the KCM).
2. Alternative to PAM: `Users=<name>` plus the password in KWallet via QtKeychain (folder `KRDP`, key = user
   name) — with autologin KWallet is not unlocked by PAM, so this mode prompts on the console (`KRDP_MODE=kwallet`).
3. With the system user (PAM) NLA is not offered: clients must use TLS security (xfreerdp3: `/sec:tls`).
4. The first connection starts an xdg-desktop-portal-kde RemoteDesktop+ScreenCast session (consent dialog,
   "Allow restoring on future sessions").

**Result: no RDP client built on Ubuntu's FreeRDP 3 can use KRdp.** KRdp 6.6 only streams H.264 and refuses any
client that does not advertise AVC420 with YUV420 (`Client does not support H.264 in YUV420 mode!`,
`ERRINFO_GRAPHICS_SUBSYSTEM_FAILED`). Ubuntu 26.04's FreeRDP 3.x is built with `WITH_GFX_H264=OFF WITH_FFMPEG=OFF
WITH_OPENH264=OFF`; the RemoteWM worker additionally never enables `FreeRDP_GfxH264`. Ubuntu's own `xfreerdp3 /gfx
/sec:tls` fails identically. Evidence: `journalctl --user -u app-org.kde.krdpserver` in the VM, screenshot
`vm/shots/kde-krdp-*.png`.

**Krfb** (Plasma "Desktop Sharing", VNC, `apt install krfb`) works and is what the RemoteWM tests use for KDE:
`~/.config/krfbrc` `[Security] noWallet=true, allowUnattendedAccess=true, unattendedPassword=<KStringHandler::obscure(pw)>`,
`[FrameBuffer] preferredFrameBufferPlugin=pw` (PipeWire through the portal), started `krfb --nodialog` from an autostart
entry. On start it raises the portal "Remote Control" dialog (see screen, control input, "Allow restoring on future
sessions"), answered once with real input. Krfb has its own defects (keyboard events lost/reordered, see Findings).

### GNOME 50 (Wayland)

The [New Tab experiment](../../tests/vm/linux/header-actions/README.md) uses two real Text Editor
windows under XWayland to test a controller-side Qt button and stale action handling.

**Desktop sharing** (user `gnome-remote-desktop.service`, mirrors the logged-in session), `access-gnome.sh`:
`grdctl rdp set-tls-key/-cert` (self-signed, generated with openssl like Settings does), `set-port 3389`,
`disable-port-negotiation`, `disable-view-only`, `set-credentials rws` (password on stdin), `enable`, then
`systemctl --user enable --now gnome-remote-desktop`. Credentials go to the **user keyring**: with autologin no
keyring exists / it is not unlocked, so the first write raises gnome-shell's "Choose password for new keyring"
dialog. The script answers it like an ordinary autologin user (blank password → "Store passwords unencrypted?" →
Continue) with real QMP clicks, so the credentials stay readable after an unattended reboot (with a keyring password
they would be locked after every reboot until someone logs in). `grdctl rdp set-credentials` with **no** arguments
segfaults when stdin is not a terminal (GNOME 50.2); `set-credentials USER` + password on stdin works.

**Remote login** (system daemon, GDM headless login sessions): `sudo grdctl --system rdp set-tls-key/-cert` (files
owned by `gnome-remote-desktop` under `/var/lib/gnome-remote-desktop/.local/share/gnome-remote-desktop/`),
`set-port 3390`, `set-credentials rws` (stdin), `enable`, `systemctl enable --now gnome-remote-desktop.service`.
Without a TPM the system daemon stores credentials in a GKeyFile ("Init TPM credentials failed ... using GKeyFile as
fallback"). The RDP credentials only open the connection; the remote user then sees the GDM greeter and logs in
there (screenshot `vm/shots/gnome-identity.png`, tile 5).

### XFCE (X11)

- **xrdp 0.10.1 + xorgxrdp**: new X session per login (not the console), TLS with the snakeoil certificate, PAM
  checks the account password. While the same user is logged in on the console, xfce4-session in the xrdp session
  exits at once (sesman: "Window manager ... exited quickly") because it finds the console session on the shared
  systemd user D-Bus: `~/.xsession` runs `dbus-run-session -- xfce4-session` (only xrdp's `startwm.sh` reads
  `~/.xsession`).
- **x11vnc 0.9.17** on the console display `:0`, VncAuth from `~/.vnc/passwd` (written with `vncpasswd -f` from
  stdin), systemd user unit `rws-x11vnc.service`, port 5900.
- Ubuntu note: `xubuntu-core` with recommends pulls `gdm3` + `gnome-shell` on 26.04 and gdm3 wins the display
  manager slot; `provision.sh` switches `display-manager.service` back to LightDM.

## Seamless agent (`scripts/linuxvm.sh <vm> agent`)

`agent-session.sh` installs systemd user units: `remotewm-seamless-agent.service` (`--listen-tcp 5951`, i.e. guest
loopback) with the session's `DISPLAY`/`XAUTHORITY` (XFCE: from the seat0 x11 session; Plasma/GNOME: XWayland, from
the systemd user environment), and `remotewm-seamless-relay.service` (socat guest `0.0.0.0:5950` → `127.0.0.1:5951`,
reachable only through the host's loopback forward). An autostart entry refreshes the environment and restarts both
on every graphical login (not in xrdp sessions, which otherwise overwrite `DISPLAY` in the systemd user environment).
The relay is a TEST FIXTURE: the agent is unauthenticated; real deployments use the companion's mTLS tunnel.

## Results (2026-12-06)

Binaries: `build/linuxvm` built in `remotewm-dev` from a `git archive` of `840cfc7` (first pass: the tree at `80e3733`;
the clipboard and `--allow-unencrypted` results below were re-run on `840cfc7`). Host = Kubuntu 26.04 / Plasma
(the user's desktop); the host client runs offscreen (`remotewm-shell --script`), the second client runs on the GNOME
VM's real Wayland session. Screenshots: `/mnt/data/RemoteWM/vm/shots/`.

| Check | KDE (Plasma 6.6, Wayland) | GNOME 50 (Wayland) | XFCE (X11) |
|---|---|---|---|
| Built-in server | KRdp: **fails** (H.264-only server vs H.264-less FreeRDP); Krfb VNC: works | grd desktop sharing (RDP): works; grd remote login: works (GDM greeter) | x11vnc (console): works; xrdp (new session): works |
| Connect + live frames | Krfb ✔ (`kde-krfb-tiles.png`) | ✔ (`gnome-identity.png`) | ✔ both (`xfce-tiles.png`) |
| Identity (TOFU) | KRdp self-signed cert reviewed + trusted ✔ | ✔ grd, ✔ remote login | ✔ xrdp |
| Keyboard | Krfb: keys **lost/reordered** (also with a reference client) | ✔ burst-typed text saved by gnome-text-editor, file checked over SSH | ✔ VNC (terminal; file created), ✔ xrdp |
| Pointer | ✔ click focused a window | ✔ click placed the caret | ✔ |
| Clipboard local→remote | ✔ Krfb | ✔ grd | ✔ x11vnc, ✔ xrdp (first paste < 0.5 s after a focus switch was lost once) |
| Clipboard remote→local | ✘ Krfb sends no ServerCutText on Wayland | ✔ grd (lazy RDP fetch, fixed in `bf9bfe2`) | ✔ xrdp; x11vnc only when PRIMARY changes (x11vnc default) |
| Resize (`session.resize`) | refused by Krfb | desktop sharing: honestly "no dynamic resolution"; remote login: applied | xrdp: applied (1600x900 seen with xdpyinfo); x11vnc: refused |
| Audio | – (VNC) | ✔ RDPSND: `remotewm-rdp-worker` sink input on the host while `paplay` ran in the VM | xrdp: not configured (no pipewire-module-xrdp) |
| Reboot → reconnect | Krfb needs the portal consent again after every login | ✔ unattended (keyring with blank password) | ✔ both, agent back by itself |
| Seamless agent | XWayland apps only (xterm, xeyes); first XTEST use → KWin "Control input devices" consent | XWayland apps only; first XTEST use → portal "Allow Remote Interaction" (no "remember") | ✔ all windows of xfwm4 (Thunar, Mousepad, xfce4-terminal) |
| Desktop mode | XWayland windows next to XFCE ones (`xfce-after-reboot-desktop.png`); typing via agent ✔ (files created) | same; typing via agent ✔ | real GTK **menu** as popup at the right place (`xfce-desktop-menu.png`), menu → **Save As dialog** → typed name → file saved with the typed text ✔ (`rwsdialog.txt`); dialog placed partly off-screen ✘ |

### Two clients across desktops (ADR 0010)

Host client "host-kde" (offscreen on the KDE host) and "desk-gnome" (remotewm-shell `--mode desktop --fullscreen` on the
GNOME VM's Wayland session, driven by real QMP input), both attached to the XFCE agent (and the KDE Krfb + XWayland
agent; KDE via RDP fails in both for the H.264 reason):

- different window positions per client: Mousepad dragged (real input) to 944,404 in desk-gnome, stays at 144,144 in
  host-kde (`two-client-vm-moved.png`, `two-client-host.png`);
- other-client focus: after desk-gnome typed into the XFCE terminal (QMP keystrokes → `fromdeskgnome1` created),
  host-kde reported the terminal `focusedByOther` by desk-gnome; after host-kde typed into Mousepad, desk-gnome shows the
  "● host-kde" badge on Mousepad and the typed text (`two-client-vm-after-host-typed.png`);
- shared resize: corner drag in desk-gnome → the real X window became 840x580 (`xdotool getwindowgeometry`) and host-kde
  shows 840x580 at its own position;
- placement history: after a restart desk-gnome restored Mousepad at its own position and offered "apply my size"
  ("Another client is attached — sizes kept", `gnome-client2-final-a.png`).

## Findings

Bugs for other streams. "Evidence" paths are under `/mnt/data/RemoteWM/vm/` unless they start with `docs/`.

**Status after the fixes stream (2026-12-06)** — each item has a regression test; screenshots are in
`docs/testing/evidence/` and `/mnt/data/RemoteWM/fixes/shots/`:

| # | Status | Fix / test / verification |
|---|---|---|
| 1 | **fixed** (H.264 build) + terminal error | `remotewm-rdp-worker` built against our FreeRDP 3.33.1 + OpenH264 (`scripts/freerdp-h264.sh`, Cisco's runtime binary) decodes KRdp's AVC420: KDE desktop live in remotewm-shell (`docs/testing/evidence/h264-krdp-shell.png`). With Ubuntu's FreeRDP the session now ends OFFLINE with "the server requires H.264 (AVC420) graphics, which this build cannot decode" instead of looping (`h264-item3-krdp-ubuntu-terminal.png`); `logic_test` CapabilityRefusal*, core `CapabilityRefusalEndsOfflineWithTheReasonAndIsNeverRetried`. KRdp asks for portal consent on every connect. See `workers/rdp/README.md`. |
| 2 | **fixed**, verified on XFCE | `remotewm::desktop::placeTransient` (centred over the parent, then wholly inside the work area of the parent's display). Mousepad "Save As" (1096x850, parent at 20,100) now opens at 0,0 (`docs/testing/evidence/xfce-saveas-inside-work-area.png`); `TransientPlacement.CentredOverTheParentAndWhollyInsideTheWorkArea`. |
| 3 | **fixed**, verified on XFCE | the agent no longer publishes override-redirect windows that are window-manager owned (same X client as `_NET_SUPPORTING_WM_CHECK`), entirely off-screen, smaller than 8x8, InputOnly, unmapped, or DESKTOP/DOCK typed (`tools/seamless-agent/window_filter.*`). `remotewm window list xfce-vnc` no longer lists `Xfwm4`; `WindowFilter.*`, `AgentFixture.WindowManagerInternalsAndParkedWindowsAreNotPublishedAsPopups`. |
| 4 | **fixed** (integration test) | `clipboard.paste` into an endpoint whose channel is off / from-remote only is refused (`UNSUPPORTED`, reason in the message, counter `clipboard_paste_refused_channel_off`), never counted as delivered; `ClipboardBrokerEndToEnd`. Not re-run against a VM. |
| 5 | **fixed**, verified | an `UNAVAILABLE` / `UNSUPPORTED` catalogue answer is no toast (the start menu's machine list shows the reason); other failures still are. Shell start against the six VM endpoints: no toast. `CoreBackendDesktop.AnUnavailableCatalogueIsNotAToastButOtherFailuresAre`. |
| 6 | **fixed** (integration test) | `seamless_mode = pending` while the agent negotiated per-window frames and no window was streamed yet (settled by the first frame, or 4 s after the first window); `SeamlessModeIsPendingUntilAWindowWasStreamed`. |
| 7 | **fixed**, verified on XFCE | `--script text` sends the US-layout key with Shift (`usChordForChar`): `It works! a>b ~tilde "q" 100%` arrived byte-exact in Mousepad (`docs/testing/evidence/xfce-script-text-shifted-punctuation.png`); `Input.ScriptTextChordsCarryShiftForShiftedPunctuation`. Against the Windows remotewm-host the same `text` verb lost Shift on some characters in Notepad: fixed in remotewm-host (key pacing), see `docs/testing/windows-vm.md`. |
| 8 | not reproduced | (timing of a paste right after a focus switch) |
| 9 | **fixed** (integration test) | cause: Krfb answered but refused during the handshake (portal consent pending) -> non-retryable -> the reconnect scheduler stopped for good. A refusal while reconnecting a session that had been stably connected (>= 30 s, `Options::stableConnectionMs`) is now retried at the slow cadence (>= 30 s) with the reason shown; a refusal right after a fresh connect still ends OFFLINE (item 1). `RefusalWhileReconnectingAfterAStableConnectionIsRetriedNotFinal`. Not re-run with a real KDE reboot. |
| Krdp certificate | verified | an expired pinned certificate is accepted (pin = fingerprint, FreeRDP's external verification does not check validity); a changed one goes to identity review (`docs/testing/evidence/h264-krdp-expired-cert-review.png`). |

The original findings follow.


1. **workers/rdp (+ packaging): no H.264 → KDE's built-in RDP server (KRdp) cannot be used.** Symptom: `kde-krdp`
   loops "Reconnecting … ERRINFO_RPC_INITIATED_DISCONNECT" forever. Cause: KRdp 6.6 requires an RDPGFX cap set with
   AVC420 and YUV420 (`krdp/src/VideoStream.cpp`, "Client does not support H.264 in YUV420 mode!", server sets
   `ERRINFO_GRAPHICS_SUBSYSTEM_FAILED`). `RdpEngine` never enables `FreeRDP_GfxH264` (`workers/rdp/engine/src/logic.cpp`
   `s.gfxH264 = s.gfx && p.gfxH264`; nothing sets `p.gfxH264`, no profile option) and Ubuntu 26.04's FreeRDP 3 is built
   `WITH_GFX_H264=OFF WITH_FFMPEG=OFF WITH_OPENH264=OFF` (Ubuntu's `xfreerdp3` fails the same way). Repro:
   `scripts/linuxvm.sh kde access`, `tests/vm/linux/remotewm-vms.sh up`, look at `journalctl --user -u
   app-org.kde.krdpserver` in the VM. Fix direction: ship a FreeRDP with an H.264 decoder (openh264 or FFmpeg; licence
   review) and set GfxH264/AVC444 when available; until then map this server error to a terminal, explained state
   instead of an endless reconnect. Evidence: `shots/kde-identity.png`, `shots/after-reboots-tiles.png`.
2. **apps/shell / libs/desktop: transient dialogs placed off-screen in desktop mode.** Mousepad "Save As" (transient
   for Mousepad, 1096x850) is centred on its parent without clamping to the work area: local rect `-116,0` (parent at
   112,112) and `-108,0` (parent moved to 20,100, rebuilt tree). Repro: `remotewm-vms.sh shot x "dwin Mousepad move 20 100;
   dwin Mousepad activate; key Ctrl+Shift+S; wait 3000; state" --mode desktop`. Evidence: `shots/xfce-desktop-saveas.png`.
3. **tools/seamless-agent: xfwm4's internal 5x5 window is published.** A `Xfwm4` window (5x5 at -1000,-1000,
   `popup`, parent = the focused app) appears in every snapshot and in desktop mode's window list (`rect -1526,-1181
   5x5`). Filter WM-owned / off-screen tiny override-redirect windows. Evidence: `remotewm window list xfce-vnc`.
4. **apps/core: clipboard paste into an endpoint whose channel is off is reported as delivered.** With the
   profile's `clipboard_policy` unset (default since `bf9bfe2` is off by design) `clipboard.paste` counts
   `clipboard_paste_delivered` and the shell shows nothing, but `remotewm-vnc-worker`/`remotewm-rdp-worker` drop the data
   (`onCoreOffer`: `if (!clipToRemote()) return`). The user gets no hint that the endpoint's clipboard is off. Observed
   on the `80e3733` build; not re-checked on `840cfc7`.
5. **apps/shell (desktop mode): one "Applications — Unavailable: the endpoint has no connected seamless agent" toast
   per agentless endpoint at every start** (three at once here). Evidence: `shots/two-client-host.png`.
6. **apps/core: seamless mode reported as `region_carved` while the agent is connected but the fresh session has no
   windows yet** (after a reboot); flips to `per_window_capture` once a window exists. Cosmetic.
7. **apps/shell `--script` harness: `text` drops Shift for shifted punctuation** (`>` arrives as `.`, `~` as `` ` ``):
   `ScriptRunner` sends `QKeyCombination(upper ? Shift : NoModifier, c.unicode())` for non-letters. Test tooling only.
8. Minor: a local→remote paste sent 0.4 s after switching focus to the xrdp tile was lost once; with 1 s it works.
9. apps/core (reconnect): after the KDE VM rebooted, the host core left `kde-krfb` (VNC) in reach `unknown` with no
   further attempts (Krfb came back only after its portal consent was answered, ~1 min later); `remotewm endpoint connect
   kde-krfb` brought it back at once. The XFCE/GNOME endpoints, whose servers came back without delay, reconnected by
   themselves. Suspect the reconnect policy gives up after the auth/handshake failures seen while the server was up but
   not yet sharing. Not reproduced in isolation.

Not RemoteWM bugs (desktop/upstream behaviour every RemoteWM user meets; documented so nobody re-investigates):

- Krfb (Plasma, PipeWire/portal backend): key events lost and reordered even from a stdlib reference client at 60 ms
  per key (`vnc_keys.py`: "refslow abcdefghij 0123456789" arrived as "refslow abdefgij012349"); the portal consent is
  asked again after every login although "Allow restoring on future sessions" was approved; no server→client clipboard.
- KRdp: the KCM's generated certificate is valid for 1 day and never renewed; `krdpserver` alone does not create one.
  RemoteWM accepts an expired pinned certificate (verified with an expired certificate installed in KRdp, see the table
  above).
- XWayland on Plasma 6.6 and GNOME 50 runs with `-enable-ei-portal`: the first XTEST use by any X client (the agent's
  injection, `xdotool`) raises a consent dialog (KDE "Control input devices"; GNOME "Allow Remote Interaction",
  without a remember option); queued events are delivered after approval. An unattended agent on XWayland is
  therefore impossible without a person at the console after each login.
- gnome-remote-desktop 50.2: `grdctl rdp set-credentials` without arguments segfaults when stdin is not a TTY.
- Kubuntu 26.04 lacks `libxcb-cursor0`, so Qt apps cannot run on XWayland (`QT_QPA_PLATFORM=xcb`) until it is installed.
- xubuntu-core 26.04 (with recommends) installs gdm3 + gnome-shell and gdm3 becomes the display manager.
- x11vnc forwards the remote clipboard only when PRIMARY changes (its default), not on CLIPBOARD-only changes.

Fixed upstream during this run (verified on `840cfc7`): `--allow-unencrypted` now sets
`SECURITY_LEVEL_ALLOW_UNENCRYPTED` (before, plain VncAuth from the GNOME VM to `10.0.2.2` was refused with
`insecure_transport_refused`); remote→controller copies of lazy RDP offers are fetched (before: counter
`controller_clipboard_paste_content_not_fetched`, nothing arrived from xrdp or grd); CLI `--clipboard`.

## KDE Plasma tier 1: `remotewm-wayland-agent` (ADR 0015)

`tests/vm/linux/kde-tier1.sh` puts a KDE VM under test as a tier-1 endpoint and drives it from the host:

    tests/vm/linux/kde-tier1.sh deploy        # binaries (build/kde-stream) -> ~/.local/lib/remotewm-kde in the VM, agent
                                              # `install` (desktop files + user unit), companion config + user unit with
                                              # linger, QMP forwards 127.0.0.1:13461 -> guest 47810, UDP 47812 <-> 47812
    tests/vm/linux/kde-tier1.sh up            # isolated core (remotewm-stream image, host network) enrolled with scopes
                                              # health,seamless,stream,unlock; endpoint "kde" (Krfb VNC only as fallback)
    tests/vm/linux/kde-tier1.sh shot NAME 'dwin Kate activate; text …; state'   # offscreen desktop-mode screenshot
    tests/vm/linux/kde-tier1.sh shot-stdin NAME --mode tiles < steps            # secrets typed from stdin
    REMOTEWM_KT_INSTANCE=b … up | shot | down # a second, independent controller (own core and enrolment)

The X11 test fixture (`remotewm-seamless-agent` on XWayland + relay) is stopped and disabled by `deploy`; the endpoint
uses the companion's tunnel only. Results and screenshots: ADR 0015 "As built". The VM's single UDP forward means only
one controller can stream at a time (a second one's stream replaces the first's); the second controller's windows work
regardless.

## Lock screen and sign-in before login (ADR 0014)

`tests/vm/linux/unlock-client.sh` runs an isolated remotewm-core (+ offscreen remotewm-shell) in the remotewm-stream
image, enrolled with a VM's `remotewm-companion` (code from `remotewm-companion enrol-code` over SSH, on stdin) and
shows the VM's console through the RemoteWM stream. Passwords typed into the remote lock / sign-in screen go through
`shot-stdin` (script steps on stdin; the password is `cat` from its secret file into a `text` step), never argv.

Setup used on the XFCE VM (all of it removed again afterwards): binaries in `/usr/local/lib/remotewm` (root-owned;
the build's FFmpeg / ngtcp2 / OpenH264 libraries in `lib/` + an `ld.so.conf.d` entry), the companion as a user unit
with `loginctl enable-linger rws` and `"stream": {"enabled": true, "display": ":0", "udp_port": 47811}`, the greeter
helper's socket + service, group `remotewm-greeter` (rws a member; takes effect after the user manager restarts, e.g.
a reboot), QMP forwards `hostfwd_add tcp:127.0.0.1:13460-:47810` and `udp:127.0.0.1:47811-:47811`. Lock with
`DISPLAY=:0 XDG_SEAT_PATH=/org/freedesktop/DisplayManager/Seat0 dm-tool lock` (xflock4 without a locker); boot to the
greeter by moving `/etc/lightdm/lightdm.conf.d/50-rws-autologin.conf` aside.

| Desktop | Lock screen through RemoteWM | Sign-in after boot | Notes |
|---|---|---|---|
| XFCE (X11, LightDM) | ✔ `dm-tool lock` greeter via the helper; ✔ xfce4-screensaver in-session | ✔ LightDM greeter, signed in by typing, stream follows into the session | controller without `unlock`: placeholder, input dropped |
| KDE Plasma 6.6 (Wayland, SDDM Wayland) | ✔ since ADR 0015: `remotewm-stream-host --display wayland` streams kscreenlocker (KWin's privileged output screencast) and `fake_input` types the password (`docs/testing/evidence/kde-t1-22-locked-password-field.png`) | ✘ Wayland greeter refused | fleet configuration: SDDM autologin + lock at login (ADR 0015 decision 7) |
| GNOME 50 (Wayland, GDM) | ✘ not reachable | GNOME Remote Login (13395): GDM shown; refuses while a local session of the user runs | the GNOME path for a machine nobody is logged in to |

Details and screenshot names: ADR 0014 "Linux (as built)"; screenshots in `/mnt/data/RemoteWM/vm/shots/xfce-unlock-*`,
`gnome-remote-login-*`, `kde-krdp-*`, `kde-console-locked.png`.

## Assessment: what a Wayland-native Linux `remotewm-host` needs, per desktop

The X11 agent covers XWayland apps only (Desktop mode on Plasma/GNOME today = xterm-class apps; Kate, Konsole,
gnome-text-editor, Nautilus, Firefox are native Wayland and invisible to it), and even that needs a person to answer
an XTEST consent after every login. A Wayland `remotewm-host` needs four things per desktop: a window list with metadata
and focus, per-window capture, input that can be aimed at a window, and app launch; plus a story for consent.

**Generic portals (xdg-desktop-portal, every DE):** ScreenCast v6 offers `WINDOW` sources (one PipeWire stream per
selected window, `multiple` selection) and `persist_mode=2` restore tokens; RemoteDesktop v2 offers keyboard/pointer
(pointer coordinates are relative to a *stream*, so per-window streams give window-local pointer input),
`ConnectToEIS` (libei) and clipboard (`Clipboard.RequestClipboard` before `Start`). Limits: the user picks the
windows in a dialog (no programmatic window list or "all windows, including future ones"), each new window needs a
new selection, restore tokens are single-use and backends may ignore them (Krfb above re-prompts after every login),
there is no window metadata (title/app-id/icon/stacking/focus), no app launch. Usable for "share these N windows" on
any desktop, not for a seamless desktop that follows the remote's window set.
Sources: [ScreenCast](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.ScreenCast.html),
[RemoteDesktop](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.RemoteDesktop.html),
[libei](https://gitlab.freedesktop.org/libinput/libei).

**KDE Plasma 6 (KWin):** everything needed exists, without per-session consent — built as `remotewm-wayland-agent`
(ADR 0015, section "KDE Plasma tier 1" below). Correction found while building it: KWin 6.6 hides
`org_kde_plasma_window_management`, `org_kde_kwin_fake_input` and `zkde_screencast_unstable_v1` from EVERY client whose
executable is not named in a desktop file with `X-KDE-Wayland-Interfaces=` (a per-user file in
`~/.local/share/applications` is enough), not only from sandboxed ones:

- window list + metadata + activation: `org_kde_plasma_window_management` (what the task manager uses; uuid, title,
  app-id, icon, geometry, states, activate/close/minimise) or a KWin script loaded over D-Bus
  (`org.kde.KWin /Scripting loadScript`, verified present; API `workspace.stackingOrder`, `windowAdded/Removed/
  Activated`, `Window.frameGeometry` read-write, `caption`, `resourceClass`, `pid`, `internalId`);
- per-window capture: `zkde_screencast_unstable_v1.stream_window(uuid)` → a PipeWire stream of that window
  (`kwin/src/plugins/screencast/screencastmanager.cpp` `streamWindow`); also what KRdp's `--plasma` mode and Spectacle use;
- input: `org_kde_kwin_fake_input` (global coordinates: activate the window, then map window-local to global via
  the window geometry) or libei via the RemoteDesktop portal;
- KWin restricts these three globals (`org_kde_plasma_window_management`, `org_kde_kwin_fake_input`,
  `zkde_screencast_unstable_v1`) only for *sandboxed* clients (`kwin/src/wayland_server.cpp`
  `KWinDisplay::allowInterface`), so a natively installed per-user `remotewm-host` gets them; D-Bus
  `org.kde.KWin.ScreenShot2` is different: denied unless the executable's desktop file declares it
  (`X-KDE-DBUS-Restricted-Interfaces`; verified: "The process is not authorized to take a screenshot");
- launch: KService / `.desktop` + `KIO::ApplicationLauncherJob` or plain exec, as the X11 agent does;
- consent: none required by KWin for those protocols today (a policy risk: KDE may move them behind the portal);
  RemoteWM should still show its own "being controlled by …" indicator on the remote.
  Per-window: list, capture and activation are per window; input is global (fake_input) or per stream (portal).
  Sources: [kwin wayland_server.cpp](https://invent.kde.org/plasma/kwin/-/blob/master/src/wayland_server.cpp),
  [screencastmanager.cpp](https://invent.kde.org/plasma/kwin/-/blob/master/src/plugins/screencast/screencastmanager.cpp),
  [zkde-screencast-unstable-v1.xml](https://invent.kde.org/libraries/plasma-wayland-protocols/-/blob/master/src/protocols/zkde-screencast-unstable-v1.xml),
  [fake-input.xml](https://invent.kde.org/libraries/plasma-wayland-protocols/-/blob/master/src/protocols/fake-input.xml),
  [KWin scripting API](https://develop.kde.org/docs/plasma/kwin/api/), [KRdp](https://invent.kde.org/plasma/krdp).

**GNOME 50 (Mutter / GNOME Shell):**

- per-window capture: Mutter's private `org.gnome.Mutter.ScreenCast` (API v4) `Session.RecordWindow({"window-id": t})`
  → PipeWire stream of one window; `org.gnome.Mutter.RemoteDesktop` sessions for input (`NotifyPointerMotionAbsolute`
  takes a stream, i.e. window-local coordinates for a window stream; `NotifyKeyboardKeysym`; libei). Both
  `CreateSession` calls succeed from any unsandboxed session-bus client without a dialog (verified in the VM); this is
  the API gnome-remote-desktop and xdg-desktop-portal-gnome use. GNOME shows the screen-sharing indicator while a
  session runs;
- window list: **not available** to third parties: `org.gnome.Shell.Introspect.GetWindows` (title, app-id, wm-class,
  focus, size) is restricted to the portal backends (`js/misc/introspect.js` `APP_ALLOWLIST`; verified "GetWindows is
  not allowed") unless GNOME Shell runs in unsafe mode. A **GNOME Shell extension** shipped with `remotewm-host` is therefore
  required: it enumerates `global.get_window_actors()` / `Meta.Window` (id = `get_id()`, the `window-id` RecordWindow
  wants; title, wm_class, gtk app id, icon via `Shell.WindowTracker`, stacking, focus, `window-created`/`unmanaged`
  signals), activates/raises, resizes (`move_resize_frame`), and exports this over a private D-Bus name. Extensions must
  be enabled by the user (Extensions app / `gnome-extensions enable`), are version-bound to the Shell (50.x) and are
  reviewed only if distributed via extensions.gnome.org;
- launch: `Gio.DesktopAppInfo.launch()` from the extension or exec from `remotewm-host`;
- consent: none for the Mutter APIs from an unsandboxed process (policy risk as for KDE); the portal path would ask per
  session. Per-window: capture and pointer per window (stream-relative), keyboard goes to the focused window
  (activate first), list only through the extension.
  Sources: [org.gnome.Mutter.ScreenCast.xml](https://gitlab.gnome.org/GNOME/mutter/-/blob/main/data/dbus-interfaces/org.gnome.Mutter.ScreenCast.xml),
  [org.gnome.Mutter.RemoteDesktop.xml](https://gitlab.gnome.org/GNOME/mutter/-/blob/main/data/dbus-interfaces/org.gnome.Mutter.RemoteDesktop.xml),
  [introspect.js](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/js/misc/introspect.js),
  [org.gnome.Shell.Introspect.xml](https://gitlab.gnome.org/GNOME/gnome-shell/-/blob/main/data/dbus-interfaces/org.gnome.Shell.Introspect.xml),
  [gnome-remote-desktop](https://gitlab.gnome.org/GNOME/gnome-remote-desktop).

**Others (wlroots / Sway, Hyprland, COSMIC):** `ext-foreign-toplevel-list-v1` (list) + `ext-image-copy-capture-v1`
with `ext-foreign-toplevel-image-capture-source` (per-toplevel capture) + virtual keyboard/pointer protocols or libei;
not tested here.

**Recommended shape:** one `remotewm-host` Linux binary with a backend per compositor family behind the existing agent
protocol v3 (window list/metadata/icons from KWin plasma-window-management or the GNOME extension; frames from
PipeWire streams of `stream_window`/`RecordWindow` instead of XComposite; input via fake_input/Mutter RemoteDesktop
or libei), the X11 backend for X11 sessions, and the portal (ScreenCast `WINDOW` + RemoteDesktop with restore tokens)
as the consent-based fallback for unknown compositors. Make the backend report "needs the GNOME extension enabled" /
"waiting for consent on the remote screen" as explicit agent states rather than silent failures.
