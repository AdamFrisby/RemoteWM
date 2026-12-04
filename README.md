# Remote Workspace Shell (RWS)

Computers are tiles. RWS treats every remote machine (over RDP or VNC) as a live, keyboard-addressable surface on a
spatial workspace that survives dock/undock, sleep, and endpoint reboots, so your whole fleet feels like one desk.

**Status: early implementation (first vertical slice works on Linux).** The design contract is
[`docs/product/remote-workspace-shell-design.md`](docs/product/remote-workspace-shell-design.md); per-requirement
status with evidence is in [`docs/testing/traceability.md`](docs/testing/traceability.md) (147 requirements:
60 tested, 14 implemented-untested, 50 partial, 23 not implemented — derived by static inspection on 2026-12-05).

![Five endpoints in one workspace](docs/architecture/e2e-demo-five-endpoints.png)

### What works today

- `rws-core` daemon: endpoint/workspace state in SQLite, encrypted credential vault, process-per-session worker
  supervision with crash recovery, identity pinning with trust-on-first-use review, focus/input gating, shield.
- `rws-vnc-worker`: in-house RFB 3.8 client (Raw/CopyRect/RRE/Hextile/ZRLE/Tight, VncAuth, VeNCrypt TLS/X509),
  verified against TigerVNC.
- `rws-rdp-worker`: FreeRDP 3 (NLA/TLS, certificate pinning, input, text clipboard), verified against FreeRDP shadow.
- `rws-shell`: Qt Quick workspace with live tiles from shared-memory frame rings, Leader keyboard model, overview,
  command palette, zone editor, identity review, shield curtain, and experimental seamless application windows.
- `rws` CLI, Wake-on-LAN + reachability, mTLS relay companion, X11 seamless-window agent.

### Known gaps (not exhaustive)

- Linux controller only; one shell window (no per-display windows yet); `libs/layout` and `libs/input`'s router are
  tested libraries not yet fully driving the shell.
- No RDP audio, multi-monitor, gateway, rich clipboard or file transfer; controller lock/sleep
  is wired to logind/ScreenSaver D-Bus signals but live delivery is unverified; relay wake is not wired into core; virtual-desktop projection exists as a library and
  an Xvnc provider but is not exposed through core.
- Secrets are delivered to workers inline over the per-user socket (one-shot fd channel not wired); see
  [`docs/security/review-2026-12-05.md`](docs/security/review-2026-12-05.md) for open findings.
- Not yet tested against real Windows or macOS endpoints.

### Try it

    scripts/demo.sh up      # builds in the dev container, starts 5 dockerised RDP/VNC test endpoints + rws-core
    scripts/demo.sh shell   # opens the shell (Leader = Ctrl+Space; 1-5 focus, E review identity, X seamless windows)
    scripts/demo.sh down

The demo uses isolated state and an unprotected development vault key; it never touches your real keyring.
`rws-shell --demo` runs the UI alone against a simulated backend.

## Features (target, per the design)

- RDP via FreeRDP and VNC via an in-house RFB 3.8 client, each in its own sandboxable worker process
- Saved workspaces, multi-display and ultrawide zoning, Stable Canvas resolution policy
- Deterministic keyboard model (Leader, slots, directional focus), safe focus transitions
- Encrypted credential vault, lock shielding, clipboard trust zones, Wake-on-LAN
- Virtual desktop projection (P1)
- Seamless application windows with host-coloured frames: **experimental** (ADR 0009)
- Optional Linux "shell appliance" session using Cage

## Architecture

```mermaid
flowchart TB
    User[Keyboard / Pointer / Displays / Audio]
    Shell[rws-shell<br/>Qt Quick workspace UI]
    Core[rws-core<br/>state, policy, vault, orchestration]
    CLI[rws-cli]
    RDP1[rws-rdp-worker<br/>session A]
    VNC1[rws-vnc-worker<br/>session B]
    DB[(SQLite<br/>non-secret state)]
    Vault[(Encrypted vault<br/>OS-sealed key)]
    Companion[rws-companion<br/>projection provider / relay]
    EP1[Windows endpoint]
    EP3[macOS / Linux endpoint]
    User <--> Shell
    Shell <--> Core
    CLI <--> Core
    Core <--> DB
    Core <--> Vault
    Core <--> RDP1
    Core <--> VNC1
    RDP1 <--> EP1
    VNC1 <--> EP3
    Core <-. authenticated control .-> Companion
    RDP1 -- shared frames --> Shell
    VNC1 -- shared frames --> Shell
    Shell -- timestamped input --> RDP1
    Shell -- timestamped input --> VNC1
```

Full diagram: design section 20.1. Decisions: [`docs/adr/`](docs/adr/README.md).

## Repository layout

| Path | Contents |
|---|---|
| `apps/` | `shell` (Qt Quick UI), `core` (daemon), `cli`, `companion` |
| `workers/` | `rdp` (FreeRDP), `vnc` (in-house RFB) |
| `libs/` | domain, ipc, frame, layout, input, storage, vault, network, wol, clipboard, audio, projection, seamless, render, ... |
| `schemas/proto/` | Protobuf contracts |
| `tools/`, `tests/` | Test servers/probes and cross-module tests |
| `docs/` | Design, architecture, ADRs, security, testing, protocol |
| `packaging/`, `scripts/`, `third_party/` | Packaging, helper scripts, dependency manifest |

Conventions and ownership: [`docs/architecture/module-map.md`](docs/architecture/module-map.md).

## Build, test

No host toolchain is needed; everything runs in the `rws-dev` Docker image (Ubuntu 26.04, GCC 15, Qt 6, FreeRDP 3).

```sh
docker build -t rws-dev -f docker/dev.Dockerfile docker     # or RWS_DEV_BUILD_IMAGE=1 scripts/dev.sh true
scripts/build.sh dev            # configure + build preset "dev" -> build/dev
scripts/test.sh dev             # ctest (add -LE integration to skip server-backed tests)
scripts/build.sh asan && scripts/test.sh asan   # ASan + UBSan
scripts/format.sh --check       # clang-format
scripts/check-licenses.sh; scripts/check-secrets.sh
```

Presets: `dev` (RelWithDebInfo, Ninja, ccache), `asan`, `release`. Build a subset with
`RWS_MODULES="libs/base;libs/layout" scripts/build.sh dev`. Raw equivalent:
`scripts/dev.sh cmake --preset dev`.

## Running binaries on the host

The image matches the host distro, so binaries in `build/<preset>/bin/` run directly on an Ubuntu 26.04 host with
the runtime libraries (Qt 6, FreeRDP 3, libsodium, SQLite) installed:

```sh
build/dev/bin/rws-core &
build/dev/bin/rws-shell        # on Wayland; use QT_QPA_PLATFORM=offscreen for headless
build/dev/bin/rws --help
```

Binary names follow the design; not all exist yet.

## Security

See [SECURITY.md](SECURITY.md). Never expose RDP/VNC to the public internet.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

## Licence

MIT, see [LICENSE](LICENSE). Dependencies: `third_party/manifest.lock`. No GPL code is linked into shipping targets.
