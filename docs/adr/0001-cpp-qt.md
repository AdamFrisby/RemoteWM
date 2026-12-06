# ADR 0001: C++23 with Qt 6 Quick

Status: Accepted (implementation in progress)

## Context

The product needs low-copy frame handling, direct use of FreeRDP's C API, native input and secure-store APIs, multi-display support and a high-quality GPU-composited UI on Linux, Windows and macOS (design 21.1-21.3). Mixed-language stacks add FFI boundaries on hot paths and complicate agent-driven development.

## Decision

Use C++23 (GCC 15 in the dev image) for shell, core, workers, relay and CLI, with RAII for all handles, strong typed IDs, `std::expected`-based `remotewm::Result` errors and no exceptions across IPC or C-callback boundaries. Use Qt 6 Quick/QML (pinned to the 6.10 series available in the dev image; the minimum supported Qt remains an open decision, design 50.2) for the shell, rendering remote frames through the scene graph/QRhi. Domain and protocol libraries stay Qt-free (module-map Qt policy). Qt is used only through LGPL-licensed modules, linked dynamically; Qt Wayland Compositor is not required.

## Consequences

- One language and toolchain; sanitizers, clang-tidy and fuzzing apply uniformly.
- Qt LGPL obligations apply: dynamic linking, notices, replaceability; GPL-only Qt modules must not be pulled in (checked by `scripts/check-licenses.sh` and the manifest).
- Manual memory discipline needed around C libraries; mitigated by wrappers and ASan/UBSan CI.
- Qt-free domain code keeps logic testable without a display.
