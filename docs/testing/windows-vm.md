# Windows 11 test VM

A reproducible Windows 11 Enterprise (evaluation) VM under KVM, the test bed of ADR 0011:

- **tier 0 (agentless)**: RDP with NLA and RemoteApp (RAIL) against a stock Windows install;
- **tier 1**: the installed Windows `rws-host`, deployed on top of the clean image by the rws-host stream.

Everything is driven by `scripts/winvm.sh`. Templates and guest-side scripts live in `tests/vm/windows/`.

## Requirements

- KVM (`/dev/kvm` writable by you), QEMU ≥ 8 (`qemu-system-x86_64`, `qemu-img`), OVMF with Microsoft Secure Boot
  keys (`/usr/share/OVMF/OVMF_CODE_4M.ms.fd`, `OVMF_VARS_4M.ms.fd`), `swtpm`/`swtpm_setup`, `genisoimage`,
  `python3`, OpenSSH client. No root needed.
- The Windows 11 Enterprise evaluation ISO (default path is in the script; override with `WINVM_ISO=...`).
  It is referenced in place, never copied into the repo.
- About 30 GB free under `/mnt/data` (disk image is an 80 GB sparse qcow2).
- The `rws-dev` Docker image for `rdp-check` (it runs `xfreerdp3` in a throwaway container).

## Layout

| Path | What |
|---|---|
| `/mnt/data/RemoteWM/vm/win11.qcow2` | system disk (qcow2, internal snapshots) |
| `/mnt/data/RemoteWM/vm/OVMF_VARS.fd` | UEFI variable store (Secure Boot on) |
| `/mnt/data/RemoteWM/vm/secrets/` (0700) | `rwsadmin.password`, `rwsuser.password`, `rwsadmin_ed25519[.pub]` (0600) |
| `/mnt/data/RemoteWM/vm/snapshots/<name>/` | TPM state + UEFI vars saved with each disk snapshot |
| `/mnt/data/RemoteWM/vm/logs/` | `qemu.log`, `serial.log` (guest first-boot progress via COM1), `create.log`, screenshots |
| `/mnt/data/RemoteWM/vm/run/` | `qemu.pid`, `qmp.sock` |
| `/mnt/data/RemoteWM/vm/READY` | written when `create` has finished and the VM is usable (ports, accounts, secret paths) |
| `~/.local/state/rws-winvm/` | swtpm state, socket, pid, log (a few KB; see limitations) |

Settings can be overridden with environment variables or a sourced `/mnt/data/RemoteWM/vm/winvm.conf`
(`WINVM_RDP_PORT`, `WINVM_SSH_PORT`, `WINVM_EXTRA_FWDS`, `WINVM_VNC_DISPLAY`, `WINVM_MEM`, `WINVM_CPUS`, `WINVM_ISO`,
`WINVM_DIR`, ...). Defaults: 8 GB RAM, 6 vCPUs (do not raise them: the host has OOM'd before).

## Virtual hardware

q35 + UEFI Secure Boot (OVMF, MS keys, SMM), TPM 2.0 (swtpm, `tpm-crb`), AHCI/SATA disk, e1000e NIC with QEMU
user-mode networking (outbound internet works; inbound only through the port forwards below), USB tablet,
`ich9-intel-hda` + `hda-duplex` audio (host side is a null backend: it exists so RDP audio redirection has a device),
std VGA. Headless: QEMU's VNC console on 127.0.0.1 and a QMP socket. Only emulated devices, no virtio drivers.

## Ports (all bound to 127.0.0.1)

| Host | Guest | Use |
|---|---|---|
| 13391 (TCP+UDP) | 3389 | RDP (NLA) |
| 12222 | 22 | OpenSSH (key-only, `rwsadmin`, PowerShell shell) |
| 13443 | 7443 | reserved: `rws-host` companion (the rws-host stream opens the guest firewall) |
| 13444 | 7444 | reserved: `rws-host` agent |
| 5959 | — | QEMU VNC console (display :59, no password; it shows the physical console, not RDP sessions) |

## Accounts

| Account | Groups | Password file |
|---|---|---|
| `rwsadmin` | Administrators, Remote Desktop Users | `/mnt/data/RemoteWM/vm/secrets/rwsadmin.password` |
| `rwsuser` | Users, Remote Desktop Users | `/mnt/data/RemoteWM/vm/secrets/rwsuser.password` |

Passwords are random (24 chars) and generated at `create` time; they exist only in the secrets directory and, during
the install, in the generated answer-file ISO in the same directory (deleted after install; the guest deletes its
Panther copies). Never paste them into command lines: pipe the file to the tool's stdin (e.g. FreeRDP
`/from-stdin:force`). SSH uses the key `secrets/rwsadmin_ed25519`; password logins over SSH are disabled.

## Usage

```sh
scripts/winvm.sh create            # ~15-30 min, fully unattended; ends with snapshot "clean" and the VM running
scripts/winvm.sh status
scripts/winvm.sh ssh 'Get-ComputerInfo | select OsName,OsVersion'
scripts/winvm.sh ssh               # interactive PowerShell
scripts/winvm.sh screenshot /mnt/data/RemoteWM/vm/logs/now.png
scripts/winvm.sh rdp-info
scripts/winvm.sh rdp-check rwsuser                 # NLA auth-only login via xfreerdp3 in the dev container
scripts/winvm.sh rdp-check rwsuser --app '||notepad'   # RemoteApp launch, screenshot of the Xvfb display
scripts/winvm.sh stop              # ACPI shutdown, SSH Stop-Computer after 60 s, hard stop after 180 s
scripts/winvm.sh start
```

`create` is idempotent: when `/mnt/data/RemoteWM/vm/installed` exists it does nothing; `create --force` reinstalls
from scratch (new disk, TPM and vars; existing passwords and SSH key are reused unless you delete them).

How the install works: the answer file (`tests/vm/windows/autounattend.xml.in`, rendered with the account names and
passwords) is on a second CD together with `firstboot.ps1`. The specialize pass copies the scripts to
`C:\rws-setup` and registers a SYSTEM startup task that runs `firstboot.ps1` after OOBE: RDP + NLA + firewall,
Remote Desktop Users membership, RemoteApp for unlisted programs (`TSAppAllowList\fDisabledAllowList=1` and the
`fAllowUnlistedRemotePrograms` policy), no sleep/display-off/hibernate/fast startup, no screen-saver lock, Windows
Update notify-only without automatic reboots, audio services, OpenSSH Server (Windows capability, falling back to the
Win32-OpenSSH MSI) with `administrators_authorized_keys` ACL'd to Administrators+SYSTEM, PowerShell as the SSH default
shell. It logs to `C:\rws-setup\firstboot.log` and COM1 (`logs/serial.log`) and ends with `RWS-SETUP-DONE`.
Hostname `RWS-WIN11`, time zone UTC, en-US, BitLocker device encryption prevented.

### Snapshots

The VM must be stopped. Each snapshot is a qcow2 internal snapshot plus a copy of the TPM state and UEFI vars.

```sh
scripts/winvm.sh stop
scripts/winvm.sh snapshot rws-host --force   # tier 1 image after installing rws-host
scripts/winvm.sh revert clean                # back to stock Windows (tier 0)
scripts/winvm.sh snapshots
scripts/winvm.sh start
```

`clean` = tier 0, nothing from RWS installed (only the test-bed configuration above). Streams that install software
should save their own snapshot (e.g. `rws-host`) rather than overwrite `clean`.

### Auto-logon

Off by default: RDP must create its own sessions. Per-window capture in `rws-host` needs an interactive console
session, so:

```sh
scripts/winvm.sh autologon on rwsuser   # sets Winlogon auto-logon (password fed over SSH stdin), reboots the guest
scripts/winvm.sh autologon off          # [--no-reboot] to skip the reboot
```

Note that on client Windows an RDP login by the console user takes over that console session, and an RDP login by
another user asks the console user to give up the session.

## How other tests should use it

1. Wait for `/mnt/data/RemoteWM/vm/READY`, then `scripts/winvm.sh status` (starts nothing; run `start` if stopped).
2. Connect to `127.0.0.1:13391` with the account name and the password read from the secrets file.
3. Do not leave the VM in a dirty state for others: revert to a named snapshot when a test changes the guest, and
   never run two tests that need RDP as the same user at the same time (client Windows allows one session per user and
   two concurrent sessions in total only with the console logged off).
4. Guest-side setup goes through `scripts/winvm.sh ssh` (key auth as `rwsadmin`; elevated PowerShell).

## Known limitations

- **Evaluation licence**: the Enterprise evaluation runs for 90 days from install (`slmgr /dlv` shows the remainder);
  rebuild with `create --force` when it expires. The clean snapshot ages with it.
- **No GPU**: std VGA, software rendering; RDP uses the guest's software encoder. No DirectX/WGC hardware paths.
- **One RDP session per user, one interactive user at a time** on client Windows (no multi-client presence agentless).
- **swtpm state lives under `~/.local/state/rws-winvm`** instead of `/mnt/data`: the distribution's AppArmor profile
  for `/usr/bin/swtpm` only allows writes under `$HOME` and libvirt's directories. It is a few KB.
- User-mode networking: the guest sees the host as 10.0.2.2 and is not reachable except through the forwards.
- The QEMU VNC console has no password; it is bound to 127.0.0.1 only.
- Windows may still install updates when asked to and needs reboots occasionally; auto-reboots are disabled.
