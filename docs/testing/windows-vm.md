# Windows 11 test VM

A reproducible Windows 11 Enterprise (evaluation) VM under KVM, the test bed of ADR 0011:

- **tier 0 (agentless)**: RDP with NLA and RemoteApp (RAIL) against a stock Windows install;
- **tier 1**: the installed Windows `remotewm-host`, deployed on top of the clean image by the remotewm-host stream.

Everything is driven by `scripts/winvm.sh`. Templates and guest-side scripts live in `tests/vm/windows/`.

## Requirements

- KVM (`/dev/kvm` writable by you), QEMU ≥ 8 (`qemu-system-x86_64`, `qemu-img`), OVMF with Microsoft Secure Boot
  keys (`/usr/share/OVMF/OVMF_CODE_4M.ms.fd`, `OVMF_VARS_4M.ms.fd`), `swtpm`/`swtpm_setup`, `genisoimage`,
  `python3`, OpenSSH client. No root needed.
- The Windows 11 Enterprise evaluation ISO (default path is in the script; override with `WINVM_ISO=...`).
  It is referenced in place, never copied into the repo.
- About 30 GB free under `/mnt/data` (disk image is an 80 GB sparse qcow2).
- The `remotewm-dev` Docker image for `rdp-check` (it runs `xfreerdp3` in a throwaway container).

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
| 13443 | 7443 | reserved: `remotewm-host` companion (the remotewm-host stream opens the guest firewall) |
| 13444 | 7444 | reserved: `remotewm-host` agent |
| 7445 (UDP) | 7445 | `remotewm-host` native stream (ADR 0013; remotewm-host config `"stream": {"udp_port": 7445}`; same number on both sides because remotewm-host announces its own port). Added to a running VM with QMP `human-monitor-command` `hostfwd_add udp:127.0.0.1:7445-:7445`; `scripts/winvm.sh start` adds it (`WINVM_EXTRA_UDP_FWDS`) |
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
scripts/winvm.sh create            # ~30 min, fully unattended; ends with snapshot "clean" and the VM running
scripts/winvm.sh status
scripts/winvm.sh ssh 'Get-ComputerInfo | select OsName,OsVersion'
scripts/winvm.sh ssh               # interactive PowerShell
scripts/winvm.sh screenshot /mnt/data/RemoteWM/vm/logs/now.png
scripts/winvm.sh rdp-info
scripts/winvm.sh rdp-check rwsuser                 # NLA auth-only login via xfreerdp3 in the dev container
scripts/winvm.sh rdp-check rwsuser --app 'C:\Windows\System32\notepad.exe'   # RemoteApp launch: lists the RAIL
                                   # X windows and screenshots the Xvfb display (WINVM_RDP_WAIT=45 s)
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
scripts/winvm.sh snapshot remotewm-host --force   # tier 1 image after installing remotewm-host
scripts/winvm.sh revert clean                # back to stock Windows (tier 0)
scripts/winvm.sh snapshots
scripts/winvm.sh start
```

`clean` = tier 0, nothing from RemoteWM installed (only the test-bed configuration above). Streams that install software
should save their own snapshot (e.g. `remotewm-host`) rather than overwrite `clean`.

### Auto-logon

Off by default: RDP must create its own sessions. Per-window capture in `remotewm-host` needs an interactive console
session, so:

```sh
scripts/winvm.sh autologon on rwsuser   # sets Winlogon auto-logon (password fed over SSH stdin), reboots the guest
scripts/winvm.sh autologon off          # [--no-reboot] to skip the reboot
```

Note that on client Windows an RDP login by the console user takes over that console session, and an RDP login by
another user asks the console user to give up the session.

### Timings (measured on the dev host)

- `create`: 31 min in total. Windows Setup + OOBE ≈ 11 min; the OpenSSH Server capability download from Windows Update
  ≈ 18 min (the slowest step; it falls back to the Win32-OpenSSH MSI after 30 min); snapshot + restart ≈ 1 min.
  Run it detached (`setsid scripts/winvm.sh create >/mnt/data/RemoteWM/vm/logs/create.log 2>&1 &`); if it is
  interrupted while Windows is installing, running `create` again resumes waiting instead of starting over.
- `start` from the clean snapshot to SSH answering: < 1 min. `stop`: 5-20 s.

### A throwaway second instance

The main VM is shared (the remotewm-host stream keeps an auto-logon console session in it, which blocks RDP logins by
other users on client Windows). For an isolated test, clone the clean snapshot into another directory and run it on
other ports with the same script:

```sh
C=/mnt/data/RemoteWM/vm-mytest V=/mnt/data/RemoteWM/vm T=$HOME/.local/state/rws-winvm-mytest
mkdir -p $C/secrets $T && chmod 700 $C/secrets $T
cp -p $V/secrets/rws{admin,user}.password $V/secrets/rwsadmin_ed25519* $C/secrets/
cp -a $V/snapshots/clean/tpm $T/tpm && cp $V/snapshots/clean/OVMF_VARS.fd $C/ && touch $C/installed
qemu-img convert -U -O qcow2 -l snapshot.name=clean $V/win11.qcow2 $C/win11.qcow2      # ~15 s
export WINVM_DIR=$C WINVM_TPM_HOME=$T WINVM_RDP_PORT=13491 WINVM_SSH_PORT=12291 WINVM_EXTRA_FWDS= \
       WINVM_VNC_DISPLAY=68 WINVM_MEM=4G WINVM_CPUS=4
scripts/winvm.sh start; ...; scripts/winvm.sh stop; rm -rf $C $T
```

Check that the ports are free first (`ss -ltn`): the Linux test VMs use 13392-13395 and 12223-12225.

### Console session of the remotewm-host account (`rwshost`)

Per-window capture stops while the console is locked. Checked and set on the main VM (2026-12-06): `rwshost` is
the auto-logon console user (session 1, Active, no `LogonUI.exe`), screen saver off (`ScreenSaveActive=0`,
`ScreenSaverIsSecure=0`), display off after 0 (never), and now also: "require a password on wakeup" off
(`powercfg CONSOLELOCK 0`, AC and DC), `DisableLockWorkstation=1` in `rwshost`'s
`HKU\<sid>\Software\Microsoft\Windows\CurrentVersion\Policies\System` (no Win+L / Ctrl+Alt+Del lock for that
account) and `DelayLockInterval=0xffffffff` ("never require sign-in after away"). No machine inactivity limit
(`InactivityTimeoutSecs`) is set.

### A tier-1 client without RDP (`scripts/winhost-client.sh`)

```sh
scripts/winhost-client.sh up                 # core "laptop": enrols with remotewm-host (code from `remotewm-host.exe --enrol`
                                             # run as rwshost, passed on stdin), endpoint win11, connect
REMOTEWM_WH_CLIENT=b scripts/winhost-client.sh up # a second, independent client ("desk")
scripts/winhost-client.sh shell              # remotewm-shell --mode desktop
scripts/winhost-client.sh shot NAME 'SCRIPT' # offscreen screenshot under /mnt/data/RemoteWM/fixes/shots
scripts/winhost-client.sh down
```

The endpoint keeps its RDP profile but core does not open it (ADR 0011 tier 1, `desktop_session=auto`): the
session's transport is the companion's seamless tunnel, so the console session remotewm-host captures is never taken
over (`quser` still shows `rwshost` Active on the console). Verified 2026-12-06: Notepad, Calculator, Terminal and
File Explorer as framed windows with icons (Calculator: none, packaged app), launched from the start menu with the
real catalogue and host statistics, typing (Notepad, Terminal), maximise / restore, resize, close, two clients at
once with presence and the other client's focus colour (`docs/testing/evidence/tier1-windows-*.png`).
Fixed (2026-12-06): the shell's `--script text` verb lost Shift on some characters typed into Notepad (`AbC >x !Y`
arrived as `AbC .x 1y`, `docs/testing/evidence/tier1-windows-notepad-text-burst-before.png`). The shell sent the
right keysyms and remotewm-host injected the right Shift + key sequence (Windows Terminal got the same burst
byte-exact); Windows 11 Notepad reads the modifier state late once its input backs up, so in a burst Shift was
already up (or down) again when it got to the key. Interactive typing had the same exposure whenever key events
arrived bunched up. remotewm-host now paces injected keys (`hosts/remotewm-host/windows/key_plan.h` `InputPacer`: a key
press at most every 10 ms in a burst, a modifier change 40 ms after the keys before it, plus a sent `WM_NULL`);
typing speed is never delayed. Burst-typed mixed case, symbols and held-Shift typing now arrive byte-exact
(`docs/testing/evidence/tier1-windows-notepad-text-burst-paced.png`). Typing as `VK_PACKET` was tried and
rejected: Notepad turned bursts of them into wrong characters. Note that Notepad's own autocorrect rewrites
`MiXeD ` to `Mixed ` (also typed slowly): not an injection problem.

### Native stream to the console (ADR 0013)

remotewm-host (config `{"port": 7443, "stream": {"enabled": true, "udp_port": 7445}}` in `rwshost`'s
`%LOCALAPPDATA%\RemoteWM Host\config.json`) answers `start_stream`; a controller enrolled with scope `stream`
(`remotewm-host.exe --enrol --scopes health,stream` run as `rwshost`, then `remotewm companion enrol 127.0.0.1:13443 --code-stdin
--scopes health,stream`) shows the console desktop through `remotewm-stream-worker` (UDP to 127.0.0.1:7445). Verified
2026-12-06 from a Linux remotewm-core / remotewm-shell in the `remotewm-stream` container (`--network host`): DXGI Desktop
Duplication 1280x800, tiles-zstd, the tile labelled STREAM; a click on the taskbar restores Notepad, typed text with
Shift / punctuation arrives exact in Notepad and Windows Terminal; worker input ack ~0.4 ms, decode ~0.1 ms per frame
over QEMU's user-mode UDP forward (evidence `/mnt/data/RemoteWM/shots/stream/win11-stream-*.png`, console
`win11-vm-console.png`). With scope `seamless` granted as well, a tile's input that targets an agent window goes to
the seamless agent, not the stream.

### Host service: sign-in screen, lock screen, UAC (ADR 0014)

Done in a throwaway clone of `clean` (see above; ports SSH 12291, RDP 13491, companion 13543 → 7443, UDP 7545 1:1,
`WINVM_EXTRA_FWDS="13543:7443" WINVM_EXTRA_UDP_FWDS="7545:7545"`), so the main VM's `rwshost` console keeps its lock
disabled. Clones of `clean` have no auto-logon and boot to the sign-in screen, which is what this needs.

```sh
scripts/winhost.sh package && REMOTEWM_WINVM_SSH_PORT=12291 REMOTEWM_WINVM_SSH_KEY=$C/secrets/rwsadmin_ed25519 scripts/winhost.sh deploy
scripts/winvm.sh ssh 'Start-Process -Wait C:\Users\Public\remotewm-host\remotewm-host.exe -ArgumentList "--install-service","--port","7443","--no-start"'
#   + C:\ProgramData\RemoteWM Host\config.json {"port": 7443, "stream": {"enabled": true, "udp_port": 7545}}, Start-Service
scripts/winvm.sh ssh '... remotewm-host.exe --enrol --machine --scopes health,seamless,stream,unlock --out <file> ...'
tests/vm/windows/unlock-client.sh container | core | enrol (code on stdin) | cli ... | shotin NAME (script on stdin)
```

The per-user host is installed for `rwsuser` after the first sign-in (`scripts/winhost.sh as rwsuser --install`); from
then on its Run key starts it in attached mode at every sign-in. Lock: `REMOTEWM_AS_EXE=rundll32.exe scripts/winhost.sh
as rwsuser user32.dll,LockWorkStation`. UAC: `powershell -Command Start-Process cmd.exe -Verb RunAs` as `rwsuser`.
Passwords are typed by `remotewm-shell --script -` steps written to its stdin from the secrets file (never argv).
Results: ADR 0014 "Windows (as built)"; evidence `docs/testing/evidence/unlock-windows-*.png`.

Agentless alternative (ADR 0014 decision 4, documented, not run here): sign in over RDP, then, elevated inside that
RDP session, `tscon <its session id> /dest:console` moves it to the console unlocked and ends the RDP connection;
the Run-key `remotewm-host` keeps running in what is now the console session.

## How other tests should use it

1. Wait for `/mnt/data/RemoteWM/vm/READY`, then `scripts/winvm.sh status` (starts nothing; run `start` if stopped).
2. Connect to `127.0.0.1:13391` with the account name and the password read from the secrets file.
3. Do not leave the VM in a dirty state for others: revert to a named snapshot when a test changes the guest, and
   never run two tests that need RDP as the same user at the same time (client Windows allows one session per user and
   two concurrent sessions in total only with the console logged off).
4. Guest-side setup goes through `scripts/winvm.sh ssh` (key auth as `rwsadmin`; elevated PowerShell).

## Known limitations

- **Evaluation licence**: the Enterprise evaluation runs for 90 days from its online activation; rebuild with
  `create --force` when it expires. `scripts/winvm.sh licence` prints the state (`slmgr /dlv`, `/xpr`);
  `licence --activate` runs `slmgr /ato` first. Checked 2026-12-06 on the main VM: `EnterpriseEval`,
  TIMEBASED_EVAL channel, **Licensed**, expires 2027-03-06, 2 rearms left — nothing to do. The `clean` snapshot was
  taken at 12:10 (guest clock), before Windows activated online at 12:13 (an earlier attempt at 12:12 failed with
  0x800706BE). Clones of `clean` therefore start unactivated and show the "Windows License is expired" watermark
  until they activate: run `scripts/winvm.sh licence --activate` in the clone (outbound internet works) — not
  re-tested in a clone. The guest clock runs on the host's local time while Windows' zone is UTC (11 h ahead).
- **No GPU**: std VGA, software rendering; RDP uses the guest's software encoder. No DirectX/WGC hardware paths.
- **One RDP session per user, one interactive user at a time** on client Windows (no multi-client presence agentless).
- **swtpm state lives under `~/.local/state/rws-winvm`** instead of `/mnt/data`: the distribution's AppArmor profile
  for `/usr/bin/swtpm` only allows writes under `$HOME` and libvirt's directories. It is a few KB.
- User-mode networking: the guest sees the host as 10.0.2.2 and is not reachable except through the forwards.
- The QEMU VNC console has no password; it is bound to 127.0.0.1 only.
- RemoteApp: use full program paths. `||notepad` fails with `RAIL_EXEC_E_FILE_NOT_FOUND` (no published alias);
  `C:\Windows\System32\notepad.exe` works and opens the packaged (Store) Notepad as a RAIL window.
- Windows may still install updates when asked to and needs reboots occasionally; auto-reboots are disabled.
