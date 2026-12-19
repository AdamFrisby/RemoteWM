# RemoteWM application windows on Plasma Wayland

Run in a **local terminal as the signed-in Plasma user**. This branch serves the bootstrap script. For a fixed installer version, replace the branch name in the URL with the full Git commit ID.

```bash
curl -fsSL https://raw.githubusercontent.com/AdamFrisby/RemoteWM/deploy/linux-plasma-host/packaging/linux/plasma-host/install.sh | bash
```

Review [install.sh](install.sh) before running it. The installer downloads the Linux bundle from a fixed Git commit over HTTPS and checks its SHA-256 before extraction. The checksum protects the payload. Trust in the bootstrap itself comes from the GitHub URL you use.

## Requirements

- Ubuntu or Kubuntu 26.04, x86-64, Plasma 6 on Wayland with KWin, PipeWire, a systemd user session, Python 3, iproute2 and curl. Other distributions, X11, GNOME and ARM need a different build or backend.
- Run without sudo. If runtime packages such as libprotobuf32t64 or kdialog are missing, the installer lists the proposed apt command and asks before using sudo for that command. No container, compiler, login manager change, firewall change or linger setting is needed.
- A standard home path without spaces, and an empty or absent `~/RemoteWM`. A previous installation made by this script is also supported. A conflicting manual installation is left alone.
- One private IPv4 address on the default route. If ambiguous, set `export REMOTEWM_LAN_IP=192.168.1.25` with the desired local address before running. The address is saved. Use a DHCP reservation or update `listen_address` in `~/RemoteWM/live/config.json` and restart the companion if the address changes. Windows needs TCP reachability on port 47810.

## Pair

The two user services start now and at graphical login. The agent desktop entry grants KWin capture and input to this executable. The companion listens on the selected address and tunnels authenticated traffic to the agent's private Unix socket. There is no direct TCP agent, desktop streaming, unlock or file sharing grant.

The local KDE dialog shows the address and one-time code for ten minutes. On Windows select **Add endpoint → RemoteWM Host → Application windows**, enter the address, port and code, choose **Test and enrol**, check **health** and **seamless**, then **Add and connect**. A paired controller can see eligible open windows and interact with the signed-in desktop. Only pair trusted controllers. Use a harmless app for the first test. The desktop must be unlocked.

Close the dialog and rerun the command to generate another code. Existing identities, pins and configuration stay in place. Reruns do not upgrade binaries or restart running services. Closing the dialog does not invalidate an unused code before expiry. The companion permits eight unexpired pending codes.

## Operations

`~/RemoteWM/live` holds the programs, library, licences, configuration, service files and desktop entry. `~/RemoteWM/private/companion` contains the private identity, controllers and audit state. Never distribute this directory. KDE and systemd use registration links in the user's application and unit directories. The Unix socket is under XDG_RUNTIME_DIR. Service logs go to the user journal.

```bash
systemctl --user status remotewm-wayland-agent remotewm-companion
journalctl --user -u remotewm-wayland-agent -u remotewm-companion -n 30
systemctl --user restart remotewm-companion
# Stop both and disable login startup while preserving state
systemctl --user disable --now remotewm-companion remotewm-wayland-agent
```

## Rebuild and verify

The bundled source revision is `fa6ea07865f3199dd377b6fa20a8c831ce10af42`. Run `./bundle.sh` here on a matching native build host with CMake, Ninja, GCC, pkg-config, protobuf-compiler and development packages for Protobuf, OpenSSL, zlib, seccomp, Qt 6, PipeWire, Wayland, xkbcommon, systemd and nlohmann-json. The archive includes only selected binaries, the replaceable KDE protocol library, licence material and a service template. Publish a new bundle first and update REV and SHA in the installer together.

Run `python3 test-install.py` on a matching host with runtime dependencies. It uses temporary homes, real binaries and simulated network metadata, user services and dialog. Pass a path to a downloaded installer to test its actual GitHub bundle URL. No live services are started by the test.
