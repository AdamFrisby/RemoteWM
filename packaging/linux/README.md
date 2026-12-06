# Linux packaging

Primary target: Ubuntu/Kubuntu 26.04-class on Wayland (design 35.1). Native `.deb` first; RPM/AppImage later.
Flatpak is deliberately not the only channel (global input and shell integration are constrained).

## The controller .deb

    scripts/package-deb.sh [build-dir]          # default build/deb; REMOTEWM_DEB_RELEASE=N, REMOTEWM_DEB_JOBS=N
    sudo apt install ./build/deb/remotewm_0.1.0-1_amd64.deb

Built in the `remotewm-dev` image (Ubuntu 26.04) with CMake's install rules (`packaging/linux/CMakeLists.txt`,
module `packaging/linux`) and CPack; packed and checked in `remotewm-deb` (`docker/deb.Dockerfile`: remotewm-dev +
`file`, `desktop-file-utils`, `appstream`, `systemd`). `check-deb.sh` fails the build when a file is missing, a
binary keeps an RPATH, a GPL library shows up in `Depends`, or the desktop / AppStream / unit files do not validate.
CI builds it in the `deb` job and keeps the package as an artifact.

| Path | What |
|---|---|
| `/usr/bin/remotewm-core`, `remotewm-shell`, `remotewm` | core daemon, workspace UI, CLI |
| `/usr/libexec/remotewm/remotewm-{rdp,vnc}-worker` | protocol workers; core looks in `../libexec/remotewm` first |
| `/usr/lib/systemd/user/remotewm-core.service` | `Type=notify` user service (READY=1 once the API socket listens), `Restart=on-failure`, `KillMode=mixed`; enabled globally by `postinst` (`WantedBy=graphical-session.target`) |
| `/usr/share/applications/io.remotewm.Shell.desktop` | launcher entry, actions "Set up RemoteWM…" (`--onboarding`) and "Report a problem…" (`--report-problem`) |
| `/usr/share/remotewm/autostart/io.remotewm.Shell.desktop` | template the setup copies to `~/.config/autostart` ("Start RemoteWM when I log in") |
| `/usr/share/icons/hicolor/{scalable,symbolic}/apps/io.remotewm.Shell*.svg` | icons (also the Wayland app id) |
| `/usr/share/metainfo/io.remotewm.Shell.metainfo.xml` | AppStream (validated with `appstreamcli --pedantic`) |
| `/usr/share/doc/remotewm/README.Debian` | user notes (install, wallet, logs, report a problem, removal) |

Dependencies come from `dpkg-shlibdeps` plus the QML modules loaded at run time (`qml6-module-qtquick`, `-window`,
`qtqml-models`, `-workerscript`) and `qt6-wayland`. The shell uses Qt's private QPA headers (Wayland
keyboard-shortcuts-inhibit), so the package depends on the exact `qt6-base-private-abi` it was built against, as
distribution Qt applications do. Recommends: `xdg-desktop-portal` (global Leader), a Secret Service provider
(KWallet's `ksecretd` on Plasma, GNOME Keyring) for the vault key.

Not in the package yet: `remotewm-stream-worker` (ADR 0013 native stream, needs the LGPL-only FFmpeg build of the
`remotewm-stream` image bundled as private libraries), the endpoint side (`remotewm-companion`, `remotewm-host`),
the Cage appliance session.

## Other files

| File | Install location |
|---|---|
| `session/remotewm-shell.desktop` | `/usr/share/wayland-sessions/` (appliance mode, requires `cage`; not packaged yet) |
| `remotewm-shell-session` | `/usr/bin/` (appliance mode; not packaged yet) |

Tested on Kubuntu 26.04 / Plasma 6.6 Wayland: [docs/testing/kde-controller.md](../../docs/testing/kde-controller.md).
