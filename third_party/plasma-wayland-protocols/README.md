# Vendored KDE Plasma Wayland protocol definitions

Unmodified XML files from KDE's `plasma-wayland-protocols` 1.20.0 (https://invent.kde.org/libraries/plasma-wayland-protocols,
directory `src/protocols/`; taken from Ubuntu 26.04's `plasma-wayland-protocols_1.20.0-2_all.deb`):

| File | Protocol | Used for |
|---|---|---|
| `zkde-screencast-unstable-v1.xml` | `zkde_screencast_unstable_v1` (v5) | KWin's privileged screencast: one PipeWire stream per window (`stream_window`), per output (`stream_output`) or a virtual output (`stream_virtual_output`) — ADR 0015 capture |
| `fake-input.xml` | `org_kde_kwin_fake_input` (v6) | KWin's privileged input injection: absolute pointer, buttons, axis, evdev keys, keysyms — ADR 0015 input |

They are vendored because the `remotewm-dev` image does not have the `plasma-wayland-protocols` package.
`hosts/remotewm-host/linux/CMakeLists.txt` runs `wayland-scanner` on them at build time; no generated code is checked in.

Licence: **LGPL-2.1-or-later** (SPDX header inside each file; copyright Martin Gräßlin 2015, Aleix Pol Gonzalez
2020-2021). The generated glue (interface tables + inline request stubs) is compiled into a separate **shared library**
`libremotewm-kwin-protocols.so` that the RemoteWM programs link dynamically, so it can be replaced/relinked as the LGPL
requires; no RemoteWM code is put under the LGPL. Listed in `../manifest.lock`.

KWin only hands these globals to a client whose executable is named in a desktop file's `X-KDE-Wayland-Interfaces=`
key (see `hosts/remotewm-host/linux/README.md`).
