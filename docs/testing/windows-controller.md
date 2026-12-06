# Windows controller: build, tests and the VM test bed

The Windows controller (ADR 0016) is cross-built on Linux and tested three ways: unit tests under Wine (every build),
the same test binaries natively on Windows (CI `windows-latest`, and the VM), and the installed controller driven with
real keyboard / tablet input in a throwaway clone of the Windows 11 test VM (`docs/testing/windows-vm.md`).

## Build

```sh
scripts/winsdk.sh image          # remotewm-win tools image (docker/win.Dockerfile)
scripts/winsdk.sh sdk            # llvm-mingw + Qt 6.10.2 + third-party libraries -> /mnt/data/RemoteWM/win-sdk/v1 (~25 min once)
scripts/winsdk.sh configure -DREMOTEWM_MODULES="libs/base;...;apps/shell;packaging/windows"   # list: .github/workflows/windows-controller.yml
scripts/winsdk.sh build
scripts/winsdk.sh test -j4       # unit tests under Wine
scripts/winsdk.sh deploy && scripts/winsdk.sh zip && scripts/winsdk.sh installer   # dist/remotewm-setup.exe
scripts/winsdk.sh testbundle     # test binaries + runtime + tests/windows/run-tests.ps1 for a native run
```

Build trees: `/mnt/data/RemoteWM/build/win` (`REMOTEWM_WIN_BUILD`); never under `/tmp`. FFmpeg (not linked yet) is
built only on request: `scripts/winsdk.sh deps ffmpeg` (its configure needs a host C compiler: run it in an image
that has one).

## The VM test bed

`scripts/winctl-vm.sh` clones the main VM's `clean` snapshot (the main VM and its `rwshost` console are not touched),
starts it on SSH 12296 / RDP 13496 / VNC 5969, signs `rwsuser` in automatically and drives everything inside that
user's desktop session through one-shot scheduled tasks:

```sh
scripts/winctl-vm.sh up
scripts/winctl-vm.sh install                      # dist/remotewm-setup.exe --quiet as rwsuser
SECRET_FILE=/mnt/data/RemoteWM/vm/secrets/xfce-vnc-password.txt scripts/winctl-vm.sh run addvnc <<'EOF'
%R%\remotewm.exe endpoint add --name xfce --protocol vnc --host 10.0.2.2 --port 15994 --allow-unencrypted --os linux --option seamless_agent=tcp:13454
%R%\remotewm.exe credential set xfce --kind vnc-password --password-stdin < %SECRET%
%R%\remotewm.exe command invoke session.connect endpoint=xfce --wait
EOF
scripts/winctl-vm.sh shell --mode desktop          # or --mode tiles
scripts/winctl-vm.sh qmp click 600 400 left 1 1280 800; scripts/winctl-vm.sh qmp type 'echo hi > /tmp/x\n'
scripts/winctl-vm.sh shot NAME                     # /mnt/data/RemoteWM/shots/wctl-NAME.png
scripts/winctl-vm.sh down
```

- The Linux VMs are reached from the guest at **10.0.2.2** on their host-side ports (`docs/testing/linux-vms.md`):
  XFCE x11vnc 15994, xrdp 13394, agent relay 13454. The seamless agent client only talks to loopback (the agent is
  unauthenticated; real deployments use the companion's tunnel), so the test bed adds a loopback forward in the guest:
  `netsh interface portproxy add v4tov4 listenaddress=127.0.0.1 listenport=13454 connectaddress=10.0.2.2 connectport=13454`
  (as `rwsadmin`) and the endpoint names `seamless_agent=tcp:13454`.
- The host test client (`tests/vm/linux/remotewm-vms.sh`) keeps RDP sessions to every Linux VM: a second RDP client on
  the same xrdp / grd session makes both reconnect in turn (`ERRINFO_LOGOFF_BY_USER`). Not a Windows issue.
- Native stream: a lab companion + `remotewm-stream-host` on an Xvfb display in the `remotewm-stream` container
  (`--network host`, companion port 7643, `stream.udp_port` 47977), enrolled from the guest with
  `remotewm companion enrol 10.0.2.2:7643 --code-stdin --scopes health,stream` and an endpoint with `--companion`.
- Native unit tests in the guest: copy `testbundle/` in and run `tests/windows/run-tests.ps1` as `rwsuser`.
- Passwords and enrolment codes only travel as files copied into the guest and fed to `--password-stdin` /
  `--code-stdin` (`SECRET_FILE`); they are deleted after the step.

Results of the first run (2026-12-07): ADR 0016 "As built".
