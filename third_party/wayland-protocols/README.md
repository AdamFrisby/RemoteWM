# Vendored Wayland protocol definitions

Unmodified XML files from the freedesktop.org `wayland-protocols` project
(https://gitlab.freedesktop.org/wayland/wayland-protocols, directory `unstable/`):

| File | Protocol | Used for |
|---|---|---|
| `keyboard-shortcuts-inhibit-unstable-v1.xml` | `zwp_keyboard_shortcuts_inhibit_manager_v1` | Host-shortcut inhibition while a remote owns input |
| `pointer-constraints-unstable-v1.xml` | `zwp_pointer_constraints_v1` | Pointer lock / confinement (exclusive input) |
| `relative-pointer-unstable-v1.xml` | `zwp_relative_pointer_manager_v1` | Relative pointer motion while locked |

They are vendored because the `remotewm-dev` image has `wayland-scanner` but not the `wayland-protocols` package.
`apps/shell/CMakeLists.txt` runs `wayland-scanner` on them at build time (client glue for `remotewm-shell`, server
glue for the mock compositor in the tests); no generated code is checked in.

Licence: MIT (the "Expat" variant). Each file carries its own copyright notice and the full permission text in
its `<copyright>` element; keep that element intact when updating a file. Listed in `../manifest.lock`.

To update: replace a file with the same path from a newer `wayland-protocols` release. These three have been
frozen as "unstable v1" for years; a stable successor would be a new file and a new interface name.
