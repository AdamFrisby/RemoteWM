# Module map and engineering conventions

The product contract is `docs/product/remote-workspace-shell-design.md` (referred to as "the design", cited by § number).
These conventions help modules build independently.

## Build

Use the Ubuntu 26.04 development container, defined in `docker/dev.Dockerfile`, for Linux builds and tests.

    scripts/dev.sh cmake -S . -B build/<name> -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DREMOTEWM_MODULES="libs/base;<module>;..."
    scripts/dev.sh cmake --build build/<name>
    scripts/dev.sh ctest --test-dir build/<name> --output-on-failure

`REMOTEWM_MODULES` selects the modules to configure. Include each selected module's dependencies. An
unset or empty value configures all modules. Use a separate `build/<name>` directory per configuration.
Set `-DREMOTEWM_SANITIZE=address,undefined` to enable sanitizers.
The container runs as your user, mounts the repository at the same absolute path, and defaults to
`QT_QPA_PLATFORM=offscreen`. Set `REMOTEWM_DOCKER_ARGS="--network host"` to share the host network.
Available in the image: Qt 6 (base, declarative, private headers, shadertools), FreeRDP 3 + WinPR dev, SQLite3,
protobuf + protoc, libsodium, libsecret, libseccomp, OpenSSL, zlib, libjpeg-turbo, xkbcommon, GTest/GMock, nlohmann-json,
xrdp, TigerVNC (Xvnc), x11vnc, Xvfb, openbox, xterm, xdotool, ImageMagick, clang/clang-tidy/clang-format, gdb, valgrind.

## Conventions

- C++23 (GCC 15). `remotewm::Result<T>` / `remotewm::Status` (`std::expected`) for errors; no exceptions across module,
  IPC or C-callback boundaries. Typed IDs from `remotewm/base/ids.h`. Logging only via `remotewm/base/log.h`
  (structured, never secrets / clipboard contents / keystrokes).
- A module at `libs/<m>` defines target `remotewm_<m>` + alias `remotewm::<m>` via `remotewm_add_library(<m> SOURCES ... DEPS ...)`,
  public headers in `libs/<m>/include/remotewm/<m>/`, namespace `remotewm::<m>`, tests in `libs/<m>/tests/` registered with
  `remotewm_add_test(remotewm_<m>_tests SOURCES ... DEPS remotewm::<m>)` (GTest; label `integration` for tests needing servers).
- Qt policy: domain/logic libraries are Qt-free standard C++ (`base, domain, frame, layout, input, storage, vault,
  wol, network, clipboard, audio, projection, desktop`, protocol engines). QtCore/QtNetwork are allowed in `libs/ipc`,
  `apps/core`, `apps/cli`, `apps/companion` and worker executables (event loop, local sockets, processes).
  QtQuick only in `apps/shell` and `libs/render`.
- Licensing: project is MIT. No GPL code linked or copied into shipping targets (design §21.5, §49.8).
  GPL programs (Xvnc, x11vnc, xrdp) may be run as separate processes in tests only.
- Treat all remote protocol and IPC input as hostile: bounds-check, cap sizes, checked arithmetic (§26.10, §32.5).
- Unsupported features are reported as `ErrorCode::Unsupported` / capability false. Never fake success (§40.1).

## Module responsibilities

| Directory | Contents |
|---|---|
| `libs/base` | Result, typed IDs, logging |
| `schemas/proto`, `libs/ipc` | Protobuf contracts (`remotewm_proto`), local IPC framing/transport/handshake |
| `libs/frame` | Shared-memory framebuffer ring (§24.3–24.6) |
| `libs/domain` | Domain model, capabilities, session state machine, command registry (§8, §9, §14, §23.4) |
| `libs/layout` | Zones, topology fingerprint/match, remap, directional focus, fit, coordinate transforms (§11, §27) |
| `libs/input` | Leader/ownership state machines, key state tracking, modifier profiles, key maps, pointer (§12, §13, §28) |
| `libs/desktop` | Desktop-mode window-manager logic, Qt-free: window model, stacking/MRU, virtual desktops, snap geometry, placement matching, Alt+Tab, task bar grouping (ADR 0010) |
| `libs/storage` | SQLite schema/migrations/repositories/import-export (§29) |
| `libs/vault` | Credential vault, secure buffers, OS sealing, one-shot delivery (§15) |
| `libs/wol`, `libs/network`, `apps/companion` | Wake-on-LAN, reachability, relay companion (§18, §31) |
| `libs/clipboard`, `libs/audio`, `libs/projection` | Clipboard broker/trust zones, audio policy, virtual-desktop projection (§16, §17, §8.13, §9.7) |
| `workers/vnc` | In-house RFB 3.8 engine + `remotewm-vnc-worker` (§26) |
| `workers/rdp` | FreeRDP engine + `remotewm-rdp-worker` (§25) |
| `apps/core` | `remotewm-core` daemon (§20.2) |
| `apps/cli` | `remotewm` CLI (§30) |
| `apps/shell`, `libs/render` | `remotewm-shell` Qt Quick UI (§10, §12, §21.3) |
| `apps/shell/src/desktop_controller.*`, `apps/shell/qml/desktop/*.qml` | Desktop mode window manager: binds `libs/desktop` to QML, window frames, switcher, overview (ADR 0010) |
| `apps/shell/qml/desktop/panel/**`, `apps/shell/tests/panel` | Desktop mode panel: task bar, launcher, pager, host status (ADR 0010); talks only to the `desktop` object |
| `apps/shell/src/core_backend.*`, `apps/core/src/desktop.cpp` | Desktop mode core surface: client identity, placement history, launcher, host statistics, presence (ADR 0010) |
| `tools/*`, `tests/*` | Tools and tests auto-discovered by CMake |
| `docs`, `packaging`, `.github`, `third_party` | Docs, ADRs, CI, packaging |
| `libs/seamless`, `tools/seamless-agent` | Seamless application windows: agent protocol v1–v4, per-window capture, input injection, drop injection / drag-out / lazy drops, `remotewm-seamless-agent` (ADR 0009, ADR 0010, ADR 0012) |
| `libs/transfer` | File transfers for drag and drop, Qt-free: manifests, sanitisation, staging, range-read sender / receiver, lazy tree (ADR 0012) |
| `scripts/demo.sh`, `scripts/endpoints.sh`, `tests/integration/endpoints` | Containerised test endpoints and the end-to-end demo |

## Build paths and protocol changes

- When `build/` is a symlink, configure with the resolved build directory path to keep Qt automoc
  and the container mount in agreement.
- Preserve compatibility when editing shared Protobuf contracts. Use new field numbers for new
  fields, keep existing numbers stable, and rebuild `remotewm_proto` after editing.
