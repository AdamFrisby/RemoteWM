# Windows controller: build, tests and the VM test bed

## Native Windows developer build

On x64 Windows, install [MSYS2](https://www.msys2.org/) and open **MSYS2 CLANG64**.
Run `pacman -Syu`, reopening CLANG64 and repeating the update if prompted.
From the repository root in that shell, run the following commands.

```bash
bash scripts/windows-native.sh deps
bash scripts/windows-native.sh build
bash scripts/windows-native.sh test
bash scripts/windows-native.sh run
```

The script uses native Windows Clang, Ninja and Qt from the same CLANG64 prefix.
Set `JOBS=8` before the build command to change the default of four parallel jobs.
The test command runs the base, CLI, identity and Windows IPC suites. The run command starts
the per-user core if needed, then opens the shell. Close any other installed core
before testing a new build. Use the same shell to run
`build/windows-native/bin/remotewm.exe status` so the runtime DLLs are on PATH.

This developer build uses rolling MSYS2 packages and the Windows tile codec.
It does not produce a redistributable installer or include the release SDK's
LGPL video decoders. Use the release workflow for packaged builds.

## Release build

The Windows controller release (ADR 0016) is cross-built on Linux and tested three ways: unit tests under Wine (every build),
the same test binaries natively on Windows (CI `windows-latest`, and the VM), and the installed controller driven with
real keyboard / tablet input in a throwaway clone of the Windows 11 test VM (`docs/testing/windows-vm.md`).

### Cross-compile

```sh
scripts/winsdk.sh image          # remotewm-win tools image (docker/win.Dockerfile)
scripts/winsdk.sh sdk            # llvm-mingw + Qt 6.10.2 + third-party libraries -> /mnt/data/RemoteWM/win-sdk/v1 (~25 min once)
scripts/winsdk.sh configure -DREMOTEWM_MODULES="libs/base;...;apps/shell;packaging/windows"   # list: .github/workflows/windows-controller.yml
scripts/winsdk.sh build
scripts/winsdk.sh test -j4       # unit tests under Wine
scripts/winsdk.sh deploy && scripts/winsdk.sh zip && scripts/winsdk.sh installer   # dist/remotewm-setup.exe
scripts/winsdk.sh testbundle     # test binaries + runtime + tests/windows/run-tests.ps1 for a native run
```

The default build tree is `/mnt/data/RemoteWM/build/win` (`REMOTEWM_WIN_BUILD`).
The SDK now builds the pinned LGPL FFmpeg decoder libraries. Rebuild the tools image and run
`scripts/winsdk.sh sdk` before reconfiguring an older checkout. Check the deployment tree for
`avcodec-*.dll`, `avutil-*.dll`, `FFmpeg.txt` and `FFmpeg-LGPL-2.1.txt`.

## Native acceptance checks for the desktop shell

Use two signed-in test machines. Record the revision of each binary, monitor scaling, GPU and
driver, selected transport and codec. These checks need an interactive desktop.

| Exercise | Expected result |
| --- | --- |
| Enrol a Windows Host with **Application windows** and launch Calculator and Notepad | Both windows appear individually without a desktop session. Local minimise and restore work. The title-bar menu still offers close and maximise with compact controls. |
| Enable clipboard in the Host tray while connected. Copy fresh text including non-ASCII characters in each direction | A pre-existing item is not offered. Copy here fetches only the selected item. Local Ctrl+V pastes once into the intended window. A changed selection or delayed confirmation cannot type into another window. |
| Copy two local files and paste into a remote drop target, cancel, then repeat and accept | Cancel transfers nothing. On acceptance, normal transfer policy applies. Check a cross-zone prompt and the destination files. |
| Share desktop playback and play a test tone. Change local volume, then pin, mix, follow focus, mute and change the Host default output device | Local volume leaves the Host process level unchanged. Sound follows the chosen policy and resumes on the new device. A disconnect ends both sharing permissions. |
| Save a session with two instances of a multi-instance application. Interrupt the connection, reconnect and restore | Stale windows take no input. Returning window IDs regain placement. Each existing instance is reused at most once. Check startup restore and cancellation. |
| Search the launcher with @machine and create a local desktop shortcut. Invoke it with the corresponding machine connected | Only the selected machine launches the catalogue entry. Creating it again leaves the first shortcut intact. |
| Repeat with **Desktop** and **Both** | Desktop opens the console. Both also lists individual windows. A missing grant prevents that selection. |
| Move a window between 100% and 150% displays using Overview | Pointer clicks land on the intended controls after the move. Menus open next to their owner and dismiss cleanly. |
| Compose text with an IME in Notepad, then switch to local search during a second composition | The first commit arrives once. Local search text stays local. Check both physical and on-screen keyboard input. |
| Cover a moving window completely, open Overview, then expose part of the window | The covered window resumes updates for the preview and continues while partly visible. |
| Enable start at sign-in, sign out and back in, then launch the shell twice | One shell owns the configured Leader. Disabling start at sign-in persists. |
| Drag files in both directions with a file-capable agent | The transfer follows the clipboard policy. Completed files dragged out of the tray copy into Explorer. Check the contents. For Windows Host v4, follow the fixture test below. |
| Play audio in two different processes and mute one from its title-bar menu | Only the selected process changes on the Host. Unmute before leaving the session. |
| Request H.264 from a video-capable sender on a GPU machine, then repeat with `stream.hw_decode=false` | Set `stream.timing_log` to a fresh path for each run. Nonzero `readback_ns` indicates GPU readback. Compare frame progression and colour. The Windows Host sends tiles, so it cannot exercise video decoding. |

For a longer run, follow the [connected-session sampling guide](../../tests/performance/README.md).
Keep the shell active and record any manual reconnects separately.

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

### Windows Host v4 checks

1. On an isolated Windows guest run `powershell -Sta -File tests/windows/file-drop-fixture.ps1`
   in the same interactive session as the Host. Connect from the Windows shell with desktop
   sessions and native desktop streaming off. Confirm the form appears as a separate window.
2. Drop one small local file on the form. Confirm any transfer prompt. Compare the SHA-256 in
   its title with `Get-FileHash` on the controller. Leave the mouse still during delivery.
3. Drag from the form onto the controller. Approve the synthetic file if prompted. The staged
   file should be named `return.txt` and contain exactly `RemoteWM copy from Windows` without
   a newline. Drag the completed transfer from the tray into Explorer and compare again.
4. Play sound in a guest app. In **Settings → App volume**, adjust its level, toggle mute and
   compare with the Windows volume mixer. Verify a local change appears back in the shell.
5. On a shared IPv4 subnet, enable the two-minute announcement from the Host tray. Open
   **Find nearby Hosts** on the controller. Verify the address and port, close the Host dialog
   and start a fresh search. The closed Host should no longer appear.

### Clipboard format checks

Use a synthetic PNG-only item and a separate HTML-only fragment smaller than 1 MiB. Enable
clipboard sharing on an enrolled Host in the controller's trust zone. Check each direction
using **Copy here** and explicit paste. Verify the receiving app can consume the chosen format.
Repeat with the controller in another zone and verify the rich item is refused. Copy a text
item with an HTML alternative and check that the controller prefers text.

### Browser, file and audio sharing checks

1. Register **Open With** under **Settings → General**. Verify that existing default applications
   stay selected. Choose RemoteWM for a synthetic text file, cancel and verify no transfer starts.
   Repeat with the file-drop fixture selected, confirm and compare the received bytes.
2. Invoke `remotewm-shell --open https://example.org/`. Check that a Host without a web-link
   grant is absent. Grant access from its tray, choose it and check that its default browser
   opens once. Disconnect, reconnect and verify the grant is gone. Disable **Open With** and
   check that RemoteWM's registrations disappear.
3. Play distinct sounds in two unrelated guest processes. Switch from all desktop sound to one
   process in **App volume**. Verify that only the selected sound is audible, close that process,
   check for silence and switch back to **All desktop sound**.
4. With a test recording source and supported virtual cable, check for silence before either
   permission is granted. Start sharing and verify the microphone indicator and the signal at
   the cable output. Test stop, shield, hiding the desktop, device removal, Host revocation and
   disconnect separately. Check for silence and fresh consent after each interruption.
