# RemoteWM

RemoteWM brings windows from several computers running Windows, Linux and Mac onto one desktop.
Keep an editor on one machine, run a terminal on another and switch between them from a single
taskbar. The coloured label on each window tells you where the app is running.

[![GNOME Text Editor, Xfce Terminal, KDE Dolphin and Windows Calculator sharing a single RemoteWM desktop](docs/gallery/desktop.png)](docs/gallery/desktop.png)

*Four computers, one taskbar. Three Ubuntu 26.04 VMs run GNOME Text Editor, Xfce Terminal and
Dolphin on KDE Plasma. A Windows 11 VM runs Calculator.*

- **Desktop mode** lets you launch apps by name, snap windows side by side and save a layout for next time.
  Restoring a session reopens available apps. Save your documents separately.
- **Tiles mode** shows whole remote desktops over RDP or VNC. Use the Leader key followed by a
  machine's number to move keyboard and mouse input to its tile.

RemoteWM is early-stage software. Desktop mode and [macOS endpoint support](hosts/remotewm-host/macos/VERIFY.md) are experimental.

[Install on Linux](#install-on-ubuntu-or-kubuntu) · [Install on Windows](#install-on-windows) ·
[Try the demo](#try-the-linux-demo) · [Supported connections](#what-you-can-connect-to) · [Build and test](#build-and-test)

## Gallery

All screenshots show live VM sessions. Select any image to open it at full size.

| Windows 11 to Windows 11 | Ubuntu desktops in Tiles mode |
| --- | --- |
| [![RemoteWM running on Windows with separate Notepad and Calculator windows from WinPeer](docs/gallery/windows.png)](docs/gallery/windows.png) | [![Two Ubuntu Xfce desktops side by side with the active input target highlighted](docs/gallery/tiles.png)](docs/gallery/tiles.png) |
| Notepad and Calculator stream separately from WinPeer. Each has its own taskbar button. | Studio and Atlas share their full Xfce desktops. The orange border shows that Atlas receives input. |
| **Overview** | **App launcher** |
| [![Overview with one live window from each of the four machines](docs/gallery/overview.png)](docs/gallery/overview.png) | [![RemoteWM launcher showing installed apps from Xfce, GNOME, KDE Plasma and Windows](docs/gallery/launcher.png)](docs/gallery/launcher.png) |
| Find a window by title or drag its thumbnail to a different virtual desktop. | Press **Meta+R** to browse installed apps and choose where to run them. Here, Calculator is available on both GNOME and Windows. |

## Get started

### Install on Ubuntu or Kubuntu

The x86-64 controller package targets Ubuntu and Kubuntu 26.04. Download the `remotewm-deb` artifact
from a successful [CI run](https://github.com/AdamFrisby/RemoteWM/actions/workflows/ci.yml)
or build it from the repository root with Docker.

```sh
docker build -t remotewm-dev -f docker/dev.Dockerfile docker
scripts/package-deb.sh
sudo apt install ./build/deb/remotewm_*_amd64.deb
```

Open **RemoteWM** from the application launcher. First-run setup walks through choosing a Leader key and
display mode, setting the clipboard policy, and connecting to your first machine. The core daemon runs as a
systemd user service. See the [Linux packaging guide](packaging/linux/README.md) for package contents and
runtime requirements.

### Install on Windows

The `remotewm-win64` artifact from the [Windows controller workflow](https://github.com/AdamFrisby/RemoteWM/actions/workflows/windows-controller.yml)
contains the per-user x64 installer, `remotewm-setup.exe`. The unsigned
installer may trigger a SmartScreen warning. See the [Windows packaging guide](packaging/windows/README.md) and
[controller build instructions](docs/testing/windows-controller.md).
Developers can also [build the controller directly on Windows with MSYS2 CLANG64](docs/testing/windows-controller.md#native-windows-developer-build).

### Connect your first machine

Open **Add endpoint** and choose how you want to work.

- For a **whole desktop**, choose **RDP** or **VNC** and enter the address of a machine running that service.
- For **individual apps**, set up [RemoteWM Host](hosts/remotewm-host/README.md) on the remote machine.
  Choose **RemoteWM Host**, select an enrolled Host or enter its address and one-time code, then choose
  application windows, the desktop or both according to the permissions it grants.

Open **Settings** on the Desktop mode taskbar for shortcuts, saved sessions, window rules and the
performance overlay. See [Desktop controls](apps/shell/README.md#desktop-controls).

### Try the Linux demo

With the controller installed, try the controls offline using the built-in demo. It simulates
machines and apps, so you can explore the interface without a second computer.

```sh
remotewm-shell --demo --mode desktop
```

For a live RDP and VNC demo, build the Docker image from the Linux install instructions, then run
these commands from the repository root on a Linux desktop.

```sh
scripts/demo.sh up
scripts/demo.sh shell --mode desktop
```

The Docker demo starts five containerised RDP and VNC endpoints. Use **Ctrl+Space** as the Leader key, then **1–5**
to focus an endpoint or **E** to review its identity. Pass `--mode tiles` to try the tiled workspace.

Use **Meta+F11** for fullscreen and **Ctrl+Alt+Home** to return to the host. Plain **F11** goes to the focused
app. [Shell preferences](apps/shell/README.md#fullscreen-and-login) cover immersive startup, shortcut routing,
light and dark themes, accent colours and optional matching for newly launched Linux apps.

After closing the shell, run `scripts/demo.sh down` to stop the demo and `scripts/endpoints.sh down` to
stop its endpoint containers. The demo uses isolated state and an unprotected development vault. Use it
with test credentials only.

## Agent control

[Connect an MCP client](docs/protocol/mcp.md) to inspect live windows, launch apps, send keyboard and
pointer input, and relay files between compatible machines. Agent access is off by default. Choose the
machines when you start the shell, grant control and transfers separately, and use **Stop** in the
shell to disconnect all agent clients.

## What you can connect to

| Endpoint | Connection options |
|---|---|
| Linux | RDP or VNC for a full desktop. The companion and agent add per-window streaming on X11 and KDE Plasma 6 Wayland. |
| Windows | RDP and RemoteApp where configured. The optional RemoteWM Host adds console capture and per-window streaming. The optional Windows host service adds sign-in and unlock support. |
| macOS | The native [Mac Host](hosts/remotewm-host/macos/README.md) has been tested on a Mac with the Windows controller. Pairing, reconnecting, live application windows and remote input worked. Application audio has passed synthetic tests. Live listening still needs verification. |

See the [endpoint tiers](docs/adr/0011-endpoint-tiers-agentless-and-remotewm-host.md),
[Plasma Wayland endpoint guide](docs/adr/0015-kde-plasma-wayland-endpoint.md), and
[macOS verification checklist](hosts/remotewm-host/macos/VERIFY.md).

RemoteWM stores credentials in an encrypted vault, reviews endpoint identities before trusting them, and
applies clipboard and file-transfer policies across trust zones. With compatible endpoints, Desktop mode
supports [drag and drop](docs/adr/0012-file-drag-and-drop.md) and multiple controllers can share the same remote
windows while keeping their own layouts. The optional [native stream](docs/adr/0013-native-low-latency-stream.md)
is designed for low-latency desktop capture on a LAN. It requires a build that includes the stream worker.

### Current limitations

- RDP gateway interoperability, drive redirection file I/O, and some audio, clipboard and multi-monitor
  combinations still need end-to-end verification. See the [RDP worker matrix](workers/rdp/README.md).
- The native stream uses UDP and is primarily tested on LANs. The Linux controller package currently omits
  the stream worker.
- Remote sign-in and unlock coverage depends on the endpoint platform. The Windows host service requires
  administrator installation and explicit unlock permission. See the
  [remote unlock design and test evidence](docs/adr/0014-remote-unlock-and-sign-in-before-login.md).
- Use a trusted LAN or VPN and keep RDP and VNC off the public internet. The security review documents
  which components have been reviewed and where coverage is incomplete. See the [security policy](SECURITY.md) and [security review notes](docs/security/review-2026-12-05.md).

The [requirement traceability matrix](docs/testing/traceability.md) records implementation status and
test evidence. The [product design](docs/product/remote-workspace-shell-design.md) also describes planned
features and uses the original working title, Remote Workspace Shell.

## Build and test

The development container includes GCC 15, Qt 6, FreeRDP 3 and the test dependencies. Run these commands
from the repository root with Docker available.

```sh
docker build -t remotewm-dev -f docker/dev.Dockerfile docker
scripts/build.sh dev
scripts/test.sh dev
```

Pass `-LE integration` to the test script to skip tests labelled `integration`. Run
`scripts/build.sh asan` followed by `scripts/test.sh asan` for ASan and UBSan builds. To run binaries
directly from `build/dev/bin/`, use a compatible Ubuntu 26.04 host with the required runtime libraries.

### Test with virtual machines

The [Linux VM guide](docs/testing/linux-vms.md) covers Ubuntu 26.04 with Xfce, KDE Plasma and GNOME.
With the KVM prerequisites in place, create an Xfce guest and a clean snapshot in the ignored
local cache. Keep `LINUXVM_ROOT` set when you return to the VM.

```sh
export LINUXVM_ROOT="$PWD/.cache/linuxvm"
scripts/linuxvm.sh xfce create
scripts/linuxvm.sh xfce status
scripts/linuxvm.sh xfce stop
```

See the [Kubuntu controller report](docs/testing/kde-controller.md) for testing on Plasma Wayland.
The [Windows controller guide](docs/testing/windows-controller.md) covers the Windows 11 test setup.
In an [eight-hour application-window test](docs/testing/soak.md#windows-11-application-windows-13-december-2026),
the Windows Host relayed 80,821 frames to a second Windows 11 VM with no reconnects.

## Project documentation

- [Contributing](CONTRIBUTING.md) covers development checks and pull requests.
- The [module map](docs/architecture/module-map.md) explains how the Qt Quick shell, core daemon, protocol workers and endpoint components fit together.
- The [architecture decision records](docs/adr/README.md) explain design choices and platform support.
- The [security policy](SECURITY.md) explains how to report vulnerabilities privately.

## Licence

RemoteWM is distributed under the [MIT licence](LICENSE). Third-party dependencies have their own terms.
See the [dependency manifest](third_party/manifest.lock) and [licence notes](LICENSES/README.md).
