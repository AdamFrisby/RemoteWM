# RemoteWM

RemoteWM is a remote desktop controller for working across several computers from one workspace. Tiles mode
shows each remote desktop in a keyboard-addressable tile. Desktop mode combines remote application windows
from multiple hosts into one desktop, with a taskbar, launcher, window switcher and snapping.

![RemoteWM Desktop mode showing application windows from four hosts](docs/architecture/e2e-desktop-mode.png)

RemoteWM is early-stage software. Desktop mode is experimental. The Linux controller has been exercised on
Kubuntu 26.04 with Plasma Wayland, and the native Windows controller has been tested in a Windows 11 VM.
See the [Linux controller test report](docs/testing/kde-controller.md) and
[Windows controller test guide](docs/testing/windows-controller.md) for the tested configurations.

## Get started

### Install on Ubuntu or Kubuntu

The x86-64 controller package targets Ubuntu and Kubuntu 26.04. CI builds a `remotewm-deb` artifact, or you
can build it from the repository root with Docker.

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

The `remotewm-win64` CI artifact contains the per-user x64 installer, `remotewm-setup.exe`. The unsigned
installer may trigger a SmartScreen warning. See the [Windows packaging guide](packaging/windows/README.md) and
[controller build instructions](docs/testing/windows-controller.md).

### Connect a RemoteWM Host

In **Add endpoint**, choose **RemoteWM Host**. Select an enrolled Host or enter its address and
one-time code. Choose application windows, the desktop, or both according to the scopes the Host
grants. In Desktop mode, open **Settings** on the taskbar for shortcuts, saved sessions, window
rules and the performance overlay. See [Desktop controls](apps/shell/README.md#desktop-controls).

### Try the Linux demo

Build the development image using the command above, then start the demo on a Linux desktop.

```sh
scripts/demo.sh up
scripts/demo.sh shell --mode desktop
```

The demo starts five containerised RDP and VNC endpoints. Use **Ctrl+Space** as the Leader key, then **1–5**
to focus an endpoint or **E** to review its identity. Pass `--mode tiles` to try the tiled workspace. On
Wayland, use `--fullscreen` if you want system shortcuts such as **Alt+Tab** to reach the focused remote.

After closing the shell, run `scripts/demo.sh down` to stop the demo and `scripts/endpoints.sh down` to
stop its endpoint containers. The demo uses isolated state and an unprotected development vault. Use it
with test credentials only.

## What you can connect to

| Endpoint | Connection options |
|---|---|
| Linux | RDP or VNC for a full desktop. The companion and agent add per-window streaming on X11 and KDE Plasma 6 Wayland. |
| Windows | RDP and RemoteApp where configured. The optional RemoteWM Host adds console capture and per-window streaming. The optional Windows host service adds sign-in and unlock support. |
| macOS | A native endpoint host is available as an experimental implementation. CI builds and smoke-tests the bundle, and interactive capture and input still need verification on a Mac. |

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

## Project documentation

- [Contributing](CONTRIBUTING.md) covers development checks and pull requests.
- The [module map](docs/architecture/module-map.md) explains how the Qt Quick shell, core daemon, protocol workers and endpoint components fit together.
- The [architecture decision records](docs/adr/README.md) explain design choices and platform support.
- The [security policy](SECURITY.md) explains how to report vulnerabilities privately.

## Licence

RemoteWM is distributed under the [MIT licence](LICENSE). Third-party dependencies have their own terms.
See the [dependency manifest](third_party/manifest.lock) and [licence notes](LICENSES/README.md).
