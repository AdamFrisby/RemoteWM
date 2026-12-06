# Linux desktop test VMs (KDE Plasma, GNOME, XFCE)

Three reproducible Ubuntu 26.04 desktop VMs under KVM for interoperability tests of the RWS controller against
real desktop environments: what an ordinary user's built-in remote access offers (ADR 0011 tier 0), the X11
seamless agent against a real window manager and real applications (ADR 0009/0010), the agent on XWayland, and
two RWS clients on different desktops attached to the same endpoints (ADR 0010).

Everything is driven by `scripts/linuxvm.sh`; guest-side scripts and test helpers live in `tests/vm/linux/`.
Results of the 2026-12-06 run are in [Results](#results-2026-12-06) and [Findings](#findings); the Wayland
`rws-host` assessment is at the end.

## Requirements

- KVM (`/dev/kvm` writable), QEMU (`qemu-system-x86_64`, `qemu-img`), `genisoimage`, `openssl`, `python3`,
  OpenSSH client, `curl`. No root.
- About 15 GB per VM under `/mnt/data` (40 GB sparse qcow2 overlays on the cloud image; KDE ~ 13 GB used,
  GNOME ~ 10 GB, XFCE ~ 8 GB after provisioning).
- RAM: KDE 6 GB, GNOME 6 GB, XFCE 4 GB (4 vCPUs each). `start` refuses to start a VM if fewer than
  `LINUXVM_MIN_FREE_GB` (20) GB would remain available.
- The `rws-dev` image for building the binaries under test (`scripts/dev.sh`).

## Layout (nothing in /tmp, nothing secret in the repo)

| Path | What |
|---|---|
| `/mnt/data/RemoteWM/vm/images/resolute-server-cloudimg-amd64.img` | Ubuntu 26.04 cloud image (backing file, read-only use) |
| `/mnt/data/RemoteWM/vm/linux-<vm>/disk.qcow2` | the VM's disk: qcow2 overlay with internal snapshots |
| `/mnt/data/RemoteWM/vm/linux-<vm>/logs/` | `serial.log` (cloud-init progress, `RWS:` lines), `qemu.log`, `access.log`, screenshots taken by the scripts |
| `/mnt/data/RemoteWM/vm/linux-<vm>/run/` | `qemu.pid`, `qmp.sock` (screendumps and real input), `qga.sock` (qemu-guest-agent) |
| `/mnt/data/RemoteWM/vm/secrets/` (0700) | `<vm>-rws-password.txt` (test user), `<vm>-vnc-password.txt` (VncAuth, 8 chars), `linux-<vm>_ed25519[.pub]` — all 0600 |
| `/mnt/data/RemoteWM/vm/shots/` | screenshots of the test runs (shell offscreen captures and VM consoles) |
| `/mnt/data/RemoteWM/vm/rws-host-client/` | isolated host-side `rws-core` state of `tests/vm/linux/rws-vms.sh` |
| `/mnt/data/RemoteWM/vm/LINUX-READY` | ports and secret file paths of all three VMs (`scripts/linuxvm.sh ready`) |
| `/mnt/data/RemoteWM/build/linuxvm` | build tree of the binaries under test (source: a `git archive` export in `build/linuxvm-src`) |

## Use

    scripts/linuxvm.sh <vm> create            # unattended: cloud image + cloud-init, ~10-30 min, snapshot "clean"
    scripts/linuxvm.sh <vm> start | stop | status | info | session
    scripts/linuxvm.sh <vm> ssh [command]     # key-only SSH as user rws (passwordless sudo)
    scripts/linuxvm.sh <vm> screenshot F.png  # QMP screendump of the console (what a person would see)
    scripts/linuxvm.sh <vm> input click X Y | type TEXT | key ctrl-alt-t | drag X1 Y1 X2 Y2 | scroll X Y N
    scripts/linuxvm.sh <vm> access            # enable the DE's built-in remote access (below)
    scripts/linuxvm.sh <vm> agent             # run rws-seamless-agent in the user's session (+ relay on guest 5950)
    scripts/linuxvm.sh <vm> snapshot NAME [--force] | revert NAME | snapshots   # VM stopped
    scripts/linuxvm.sh ready                  # write /mnt/data/RemoteWM/vm/LINUX-READY

`create` is resumable: if the wrapper dies after cloud-init finished (or while it runs), running `create` again
waits for the provisioning power-off and does the post-install steps. `input` sends REAL input events through QMP
(`input-send-event` on the usb-tablet / keyboard); it is how consent dialogs are answered like a person would.

Host-side RWS client (isolated core, dev vault sealer, own runtime dir `$XDG_RUNTIME_DIR/rws-linuxvm`):

    tests/vm/linux/rws-vms.sh up              # core + endpoints for all VMs, credentials from the secret files on stdin
    tests/vm/linux/rws-vms.sh shell [--mode desktop]
    tests/vm/linux/rws-vms.sh shot NAME 'SCRIPT' [--mode tiles|desktop]   # offscreen capture -> vm/shots/NAME.png
    tests/vm/linux/rws-vms.sh rws <cli args> | status | down

Second client inside a VM (default GNOME), reaching the other VMs through the host (guest `10.0.2.2`):

    tests/vm/linux/client-in-vm.sh gnome install | up | shell --mode desktop --fullscreen | script 'STEPS' | down

Probes (stdlib Python, password from a file): `vnc_clip.py` (ClientCutText / ServerCutText / Extended Clipboard
dump), `vnc_keys.py` (KeyEvent typist, burst or paced), `clipboard_policy.py` (test-only workaround, see Findings),
`state.py` (pretty-prints `STATE` lines of `rws-shell --script`).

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
| `clean` | provisioned desktop with autologin, no remote access enabled, no RWS software |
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
WITH_OPENH264=OFF`; the RWS worker additionally never enables `FreeRDP_GfxH264`. Ubuntu's own `xfreerdp3 /gfx
/sec:tls` fails identically. Evidence: `journalctl --user -u app-org.kde.krdpserver` in the VM, screenshot
`vm/shots/kde-krdp-*.png`.

**Krfb** (Plasma "Desktop Sharing", VNC, `apt install krfb`) works and is what the RWS tests use for KDE:
`~/.config/krfbrc` `[Security] noWallet=true, allowUnattendedAccess=true, unattendedPassword=<KStringHandler::obscure(pw)>`,
`[FrameBuffer] preferredFrameBufferPlugin=pw` (PipeWire through the portal), started `krfb --nodialog` from an autostart
entry. On start it raises the portal "Remote Control" dialog (see screen, control input, "Allow restoring on future
sessions"), answered once with real input. Krfb has its own defects (keyboard events lost/reordered, see Findings).

### GNOME 50 (Wayland)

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

`agent-session.sh` installs systemd user units: `rws-seamless-agent.service` (`--listen-tcp 5951`, i.e. guest
loopback) with the session's `DISPLAY`/`XAUTHORITY` (XFCE: from the seat0 x11 session; Plasma/GNOME: XWayland, from
the systemd user environment), and `rws-seamless-relay.service` (socat guest `0.0.0.0:5950` → `127.0.0.1:5951`,
reachable only through the host's loopback forward). An autostart entry refreshes the environment and restarts both
on every graphical login (not in xrdp sessions, which otherwise overwrite `DISPLAY` in the systemd user environment).
The relay is a TEST FIXTURE: the agent is unauthenticated; real deployments use the companion's mTLS tunnel.
