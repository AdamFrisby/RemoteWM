# Module map and engineering conventions

The product contract is `docs/product/remote-workspace-shell-design.md` (referred to as "the design", cited by § number).
This file fixes the conventions that let modules be built independently.

## Build

No toolchain is assumed on the host. Everything builds/tests inside the `rws-dev` container
(`docker/dev.Dockerfile`, Ubuntu 26.04 = host distro, so binaries also run on the host):

    scripts/dev.sh cmake -S . -B build/<name> -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DRWS_MODULES="libs/base;<module>;..."
    scripts/dev.sh cmake --build build/<name>
    scripts/dev.sh ctest --test-dir build/<name> --output-on-failure

`RWS_MODULES` selects which module directories are configured (list a module's dependencies too);
default is all. Use a private build directory `build/<name>` per work stream. `-DRWS_SANITIZE=address,undefined` enables sanitizers.
Container notes: runs as your uid, repo mounted at the same absolute path, `QT_QPA_PLATFORM=offscreen` by default,
no network namespaces shared with the host unless `RWS_DOCKER_ARGS="--network host"`.
Available in the image: Qt 6 (base, declarative, private headers, shadertools), FreeRDP 3 + WinPR dev, SQLite3,
protobuf + protoc, libsodium, libsecret, OpenSSL, zlib, libjpeg-turbo, xkbcommon, GTest/GMock, nlohmann-json,
xrdp, TigerVNC (Xvnc), x11vnc, Xvfb, openbox, xterm, xdotool, ImageMagick, clang/clang-tidy/clang-format, gdb, valgrind.

## Conventions

- C++23 (GCC 15). `rws::Result<T>` / `rws::Status` (`std::expected`) for errors; no exceptions across module,
  IPC or C-callback boundaries. Typed IDs from `rws/base/ids.h`. Logging only via `rws/base/log.h`
  (structured, never secrets / clipboard contents / keystrokes).
- A module at `libs/<m>` defines target `rws_<m>` + alias `rws::<m>` via `rws_add_library(<m> SOURCES ... DEPS ...)`,
  public headers in `libs/<m>/include/rws/<m>/`, namespace `rws::<m>`, tests in `libs/<m>/tests/` registered with
  `rws_add_test(rws_<m>_tests SOURCES ... DEPS rws::<m>)` (GTest; label `integration` for tests needing servers).
- Qt policy: domain/logic libraries are Qt-free standard C++ (`base, domain, frame, layout, input, storage, vault,
  wol, network, clipboard, audio, projection`, protocol engines). QtCore/QtNetwork are allowed in `libs/ipc`,
  `apps/core`, `apps/cli`, `apps/companion` and worker executables (event loop, local sockets, processes).
  QtQuick only in `apps/shell` and `libs/render`.
- Licensing: project is MIT. No GPL code linked or copied into shipping targets (design §21.5, §49.8).
  GPL programs (Xvnc, x11vnc, xrdp) may be run as separate processes in tests only.
- Treat all remote protocol and IPC input as hostile: bounds-check, cap sizes, checked arithmetic (§26.10, §32.5).
- Unsupported features are reported as `ErrorCode::Unsupported` / capability false. Never fake success (§40.1).
- Only edit files inside directories you own. Do not edit the top-level `CMakeLists.txt`, `cmake/`, or other modules;
  report needed cross-module changes instead. Do not run `git add/commit/push` (the integrator commits).

## Ownership

| Directory | Contents |
|---|---|
| `libs/base` | Result, typed IDs, logging |
| `schemas/proto`, `libs/ipc` | Protobuf contracts (`rws_proto`), local IPC framing/transport/handshake |
| `libs/frame` | Shared-memory framebuffer ring (§24.3–24.6) |
| `libs/domain` | Domain model, capabilities, session state machine, command registry (§8, §9, §14, §23.4) |
| `libs/layout` | Zones, topology fingerprint/match, remap, directional focus, fit, coordinate transforms (§11, §27) |
| `libs/input` | Leader/ownership state machines, key state tracking, modifier profiles, key maps, pointer (§12, §13, §28) |
| `libs/storage` | SQLite schema/migrations/repositories/import-export (§29) |
| `libs/vault` | Credential vault, secure buffers, OS sealing, one-shot delivery (§15) |
| `libs/wol`, `libs/network`, `apps/companion` | Wake-on-LAN, reachability, relay companion (§18, §31) |
| `libs/clipboard`, `libs/audio`, `libs/projection` | Clipboard broker/trust zones, audio policy, virtual-desktop projection (§16, §17, §8.13, §9.7) |
| `workers/vnc` | In-house RFB 3.8 engine + `rws-vnc-worker` (§26) |
| `workers/rdp` | FreeRDP engine + `rws-rdp-worker` (§25) |
| `apps/core` | `rws-core` daemon (§20.2) |
| `apps/cli` | `rws` CLI (§30) |
| `apps/shell`, `libs/render` | `rws-shell` Qt Quick UI (§10, §12, §21.3) |
| `tools/*`, `tests/*` | Each subdirectory independently owned (auto-discovered by CMake) |
| `docs`, `packaging`, `.github`, `third_party` | Docs, ADRs, CI, packaging |
| `libs/seamless` | Seamless application windows: remote windows as local host-coloured windows (ADR 0009) |

## Working rules for concurrent work streams (phase 2 onward)

- Build trees live on the data drive at their REAL path: `-B /mnt/data/RemoteWM/build/<stream>` (the `build/` symlink
  breaks Qt automoc). Never write build trees or other large files under `/tmp` (it is RAM-backed).
- Protobuf files are shared: make additive edits only (new messages with unique names; new fields inside existing
  messages only from your assigned field-number range), never renumber or remove, and rebuild `rws_proto` after editing.
- Other streams are editing their own directories at the same time; a transient build break in a module you do not own
  is expected — retry after a minute rather than fixing someone else's file.
