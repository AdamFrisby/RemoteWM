# rws-shell

Qt Quick workspace UI for the Remote Workspace Shell (design §10–§13, §20.2, §27, §28, §36).
One window per local display; geometry comes from `rws::layout`, every key and pointer event goes
through `rws::input::InputRouter`, and everything else is reached only through `ShellBackend`.

## Build

    scripts/dev.sh cmake -S . -B /mnt/data/RemoteWM/build/shell -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DRWS_MODULES="libs/base;schemas/proto;libs/ipc;libs/frame;libs/layout;libs/input;libs/seamless;libs/render;apps/shell"
    scripts/dev.sh cmake --build /mnt/data/RemoteWM/build/shell
    scripts/dev.sh ctest --test-dir /mnt/data/RemoteWM/build/shell --output-on-failure

`libs/render` depends on `libs/layout` (fit and pointer mapping are `rws::layout::computeFit` / `tileToRemote`).

## Run

| Option | What it does |
|---|---|
| *(none)* | Connects to `rws-core` (`--socket <path>`, else `$RWS_CORE_SOCKET`, else the runtime dir). Reconnects automatically; while core is away nothing is shown as live and no input is forwarded. |
| `--demo` | Built-in demo backend: 7 fake endpoints, 3 workspaces saved for the displays present at start, animated test surfaces. Nothing is persisted. |
| `--demo-ring /shm-name` | With `--demo`: the first tile shows a real shared-memory frame ring. |
| `--fullscreen` | One frameless full-screen window per display; asks the platform to inhibit host shortcuts while a remote owns input. |
| `--displays all\|primary` | `primary`: only the primary display takes part; tiles saved for other displays collapse onto it. |
| `--size WxH` | Size of the primary display's window (windowed mode) or of the headless display. |
| `--topology <name\|file.json>` | Simulate a display arrangement (`laptop`, `dual-4k`, `ultrawide-only`, `ultrawide-portraits`, `laptop-external`, … or `rws::layout` topology JSON) instead of the real screens. |
| `--debounce-ms N` | Display hot-plug settle time (default 1500). |
| `--leader <chord>` | Leader chord, e.g. `Ctrl+Space` (default) or `F13`. |
| `--inhibit-shortcuts` / `--no-inhibit-shortcuts` | Force host-shortcut inhibition on or off. |
| `--hover-focus` | Hover focus with dwell (default is click to focus). |
| `--high-contrast`, `--reduced-motion`, `--text-scale F` | Accessibility options; also in the palette. |
| `--config <path>` | Settings file (default `$XDG_CONFIG_HOME/rws/shell.json`; not used with `--demo` / `--screenshot` unless given). |
| `--screenshot out.png [--after-ms N] [--script "..."]` | Headless render (offscreen QPA, software scene graph) of every shell window composed at its display position, then exit. |

Script steps, separated by `;`: `leader`, `key <Qt key sequence>`, `hold <seq>`, `release <seq>`, `text <chars>`,
`click <x> <y>`, `move <x> <y>` (window coordinates), `cmd <command-id> [k=v ...]`, `display <n>`,
`topology <name|file>` (simulated hot-plug), `activate <seamless-window-id>`, `shot <png>`, `state [label]`
(JSON on stderr), `wait <ms>`. Scripted keys carry the native scancode a Linux platform would deliver, so they take
the production path. `--script` also works without `--screenshot`. `state` includes `pointerCaptured`,
`pointerRelative` and the `platform` capability lines.

    rws-shell --demo --screenshot palette.png --script "leader; key P; text prod"
    rws-shell --demo --topology ultrawide-portraits --debounce-ms 300 --screenshot undocked.png --script "topology laptop; wait 900"

`docs/screenshots/capture.sh` regenerates the reference screenshots.

## Displays and layout

- **One window per display.** The topology is built from `QGuiApplication::screens()` (connector, manufacturer, model,
  serial, logical geometry, device pixel ratio, rotation, primary, internal panel). Each window reports its *stage*
  (window minus rail and banner); `rws::layout::solve` runs against those stages, so tile rectangles are DIP inside
  the stage of the display they belong to.
- **Topology profiles.** The current topology is matched against the stored profiles (`selectProfile`, fuzzy, learns
  renamed connectors). An unknown arrangement gets a derived profile. Profiles are stored through the backend
  (`UpsertTopology` in rws-core, display alias in `DisplayInfo.key`).
- **Workspaces.** A saved workspace is its zones + tiles (`Zone.display_key` = profile display alias). A workspace
  without tiles shows every connected endpoint in an automatic template (66/34 or thirds on an ultrawide, spread over
  all displays); it becomes a saved workspace when you edit or save it.
- **Home topology and variants.** A workspace is bound to the topology it was saved on. On another topology it is
  shown remapped by the solver (primary endpoint in the main area, others in a compact strip or overview only); the
  saved layout is never rewritten. Editing zones there stores a *variant for that topology* in the shell settings
  file — rws-core has no field for per-topology variants yet.
- **Hot-plug.** `screenAdded/Removed/geometryChanged` feed `TopologyDebouncer`. Until the arrangement settles the rail
  shows `DISPLAYS SETTLING…`, remote resizes are frozen and nothing moves. Then windows are reconciled (kept, created,
  destroyed), tiles re-solved and focus kept only if its tile is still drawn. Sessions are not touched.
- **Temporary geometry.** Maximise, peek, picture-in-picture and swap live in `TemporaryState`; they are never saved.
  `Save layout` commits a swap.
- **Zone editor** (`<Leader> T`, per display): `1`…`9` template, `Tab` next zone, `H J K L` move the selected zone's
  edge 1 % (`Shift` 5 %, snapping to other edges, quarters, thirds, halves), `S` / `Shift+S` split, `M` merge, `R`
  rename, `P` percentages `x y w h`, `Enter` apply and save, `Esc` cancel. Minimum zone size 10 %.
- **Fit modes** per tile: contain (default), cover, 1:1, stretch (`<Leader> F`, saved with the tile).
- **Remote resolution.** Stable Canvas is the default: local geometry changes never resize the remote desktop.
  `<Leader> Shift+Enter` asks once for a resize to the tile's pixel size (`ResizeGovernor::requestOneOff`).

## Keys

`<Leader>` is consumed locally and never forwarded. After it, one key runs a command; the HUD listing the keys
appears after 350 ms. Prefix mode times out after 3 s. `<Leader>` followed by the full Leader chord again sends
the chord to the focused endpoint.

| Keys after `<Leader>` | Command id | Action |
|---|---|---|
| `1`…`9` | `tile.focus.slot` | Focus endpoint slot |
| `Shift+1`…`9` | `workspace.activate` | Activate workspace slot |
| `H J K L` / arrows | `tile.focus.direction` | Focus left / down / up / right (spatial, across displays) |
| `` ` `` / `Tab` | `tile.focus.previous` / `tile.focus.cycle_recent` | Previous endpoint / cycle |
| `Space` | `workspace.overview` | Overview |
| `P` | `palette.open` | Command palette |
| `N` | `workspace.switcher` | Workspace switcher |
| `0` | `input.focus.clear` | Clear input focus |
| `Esc` | `security.input.release` | Release capture and held keys, close local UI (always available) |
| `Enter` | `tile.zoom.toggle` | Maximise / restore (temporary) |
| `Shift+Enter` | `tile.remote_resize` | One-off remote resize to this tile |
| `Z` / `I` | `tile.peek` / `tile.pip.toggle` | Peek / picture-in-picture (temporary) |
| `Shift+H/J/K/L` | `tile.swap` | Swap with the neighbour (temporary until Save layout) |
| `Ctrl+H/J/K/L` | `tile.resize` | Move the tile's zone edge 2 % (saved) |
| `F` | `tile.fit.toggle` | Cycle fit mode |
| `T` | `layout.zones.edit` | Zone editor for this display |
| `X` | `view.seamless.toggle` | Seamless windows |
| `B` | `input.capture.toggle` | Capture the pointer (exclusive input) |
| `W` / `R` / `D` | `session.wake` / `session.reconnect` / `session.disconnect` | Wake / connect / disconnect |
| `E` | `session.inspect` | Endpoint inspector (`W` `R` `D`, `G` publish desktop, `I` review identity) |
| `Q` | `session.output.toggle` | Suppress / resume output |
| `S` | `session.special_key.send` | Send special key… |
| `Backspace` | `security.shield` | Shield: hide all remote pixels, forward nothing (`Enter` unlocks) |
| `A` / `Shift+A` / `U` | `audio.follow_focus` / `audio.pin.toggle` / `audio.mute_all` | Audio |
| `C` / `V` | `clipboard.history` / `clipboard.paste` | Clipboard |
| `Ctrl+Shift+L` | `workspace.edit.toggle` | Lock / unlock workspace editing |

Palette only: `workspace.layout.save`, `.revert`, `.export`, `endpoint.add`, `identity.review`,
`input.hover_focus.toggle`, `input.modifiers.cycle`, `input.capabilities`, `view.high_contrast.toggle`,
`view.reduced_motion.toggle`, `view.large_target.toggle`, `view.text.larger` / `.smaller`,
`seamless.follow_remote.toggle`. `tile.move` is listed disabled (not implemented).
Leader bindings, the palette, on-screen buttons and commands forwarded by rws-core all go through
`ShellController::invoke`.

## Input

- Keys are identified by `nativeScanCode` → USB HID usage (`rws::input` keymap); events without a scancode fall back
  to the Qt key's US position, then to committed text.
- The router owns the single input-ownership state shown in the rail (`LocalCommand`, `RemoteFocused`,
  `RemoteExclusive`, `NoTarget`, `Shielded`). A focus change releases every key and button held on the old session
  before the new one becomes the target, and the shell tells core with `ReportFocus`.
- A modifier that is physically held across a focus change is not applied to the new target until it is pressed again.
- Click to focus; the focusing click is not forwarded. Hover never moves focus unless hover focus is enabled, and then
  only after a dwell, never during a drag; the candidate tile is marked before routing changes.
- Pointer positions are mapped to remote pixels with `rws::layout::tileToRemote`; the letterbox is not part of the
  remote, a drag that leaves the content is clamped to its edge.
- **Modifier profiles** per endpoint (`physical`, `native`, `mac-from-pc`, `pc-from-mac`, `pc-from-mac-cmd-ctrl`):
  `input.modifiers.cycle`, stored in the settings file.
- **Send special key** lists `rws::input::specialKeySequence` for the focused endpoint's OS and protocol; entries that
  have no meaning there are disabled with the reason.
- **Pointer capture** (`<Leader> B`): exclusive input, shown in the rail and on the tile; relative motion when both the
  endpoint and the platform support it. `<Leader> Esc` always releases it.

### What the host platform lets the shell capture

`input.capabilities` shows this for the running platform.

| Platform | Host shortcuts while a remote owns input | Pointer capture | Global shortcuts |
|---|---|---|---|
| X11 (xcb) | Inhibited with a keyboard grab when requested (`--fullscreen` or `--inhibit-shortcuts`) | Yes (pointer grab) | No |
| Wayland | Inhibited with `keyboard-shortcuts-inhibit` when requested and **when the compositor advertises and grants it** | `pointer-constraints` lock + `relative-pointer` (confinement when the endpoint has no relative mode), when advertised | No |
| offscreen | No | No | No |

The guaranteed escape chord of shell mode (own compositor session) is not provided by this application mode.

### Wayland

Qt 6.10 has no API for these protocols, so the shell speaks them itself on Qt's connection
(`src/platform/wayland_capture*`). Nothing is assumed: at start the shell binds what the compositor advertises, and
`input.capabilities` shows each protocol as *not available* (with the missing interface name), *available*,
*requested, not in effect* or *active*.

- **Shortcut inhibition** (`zwp_keyboard_shortcuts_inhibit_manager_v1`). Requested only while a remote endpoint owns
  input *and* the shell window has focus. The inhibitor is destroyed in Leader mode, while local UI (palette,
  overview, …) is open, under the shield and when the window loses focus, so compositor shortcuts work again in all
  of those. The compositor decides whether the request takes effect and tells the shell (`active` / `inactive`);
  until then the state reads *requested, not in effect* and the capability is reported as absent.
  KWin grants it at once, without a prompt or indicator, to the focused window (verified with KWin 6.6.6). GNOME
  Shell is documented to ask the user the first time and to keep its own shortcut for restoring compositor
  shortcuts (not verified here). Compositors without the protocol (weston 14) keep every shortcut; the shell says
  so. Secure attention, VT switching and power keys are never inhibited.
- **Pointer capture** (`<Leader> B`). Relative mode locks the pointer (`zwp_pointer_constraints_v1.lock_pointer`,
  one-shot) and forwards `zwp_relative_pointer_v1` motion (unaccelerated deltas when the compositor provides them)
  to the endpoint; the cursor is hidden while locked. An endpoint without relative mode gets a confinement to the
  window instead. The lock takes effect when the compositor confirms it (the pointer has to be over the focused
  window); until then no motion is forwarded.
- **Escape.** `<Leader> Esc` releases the capture and held keys; it is handled by the shell and always works while
  the shell has the keyboard. Independently, the compositor can end the lock at any time (focus change, its own
  gesture — KWin is documented to release pointer constraints when `Esc` is held for a few seconds; not verified
  here); the shell then leaves captured mode immediately and never re-locks on its own (verified with weston: another
  client taking the focus).
- **Not implemented:** global shortcuts while the shell is not focused (XDG GlobalShortcuts portal) and the Input
  Capture portal. A global Leader would also need the shell to raise itself from the portal's activation token.
  `registerGlobalShortcut` returns `Unsupported`.
- **Build.** The component needs `wayland-client`, `wayland-scanner` and Qt's QPA headers (`Qt6::GuiPrivate`); the
  protocol XML is vendored in `third_party/wayland-protocols`. `-DRWS_SHELL_WAYLAND=AUTO|ON|OFF` (default `AUTO`:
  built when everything is present). Without it the shell still runs on Wayland and reports all of the above as
  unavailable.

Tests: `rws_shell_wayland_tests` (protocol transitions against an in-process mock compositor),
`rws_shell_wayland_compositor` (the shell under weston on Xvfb with real pointer and key input from xdotool: lock,
relative motion, `<Leader> Esc`, focus loss) and `rws_shell_wayland_kwin` (the shell under `kwin_wayland --virtual`:
inhibitor lifetime). The last two carry the `integration` label and are skipped when the compositor is not installed.

## Server identity review

A session whose server identity is not trusted shows no remote pixels and receives no input.

- **Identity not yet trusted** (amber): first connection. `<Leader> E` on the tile, or a click on it, opens
  the review with host, protocol and the SHA-256 fingerprint. `T` trusts, pins and connects; `R` rejects; `Esc` decides later.
- **Identity changed** (red): the fingerprint differs from the pinned one. The same review opens, but replacing the
  pin requires typing `REPLACE` and pressing `Enter`; `N` rejects.

If core holds no pending decision the shell issues `session.reconnect` first and opens the review when core asks.

## Seamless windows

`<Leader> X` shows each remote application window core reports as its own local top-level window: frameless, with a
frame, title strip and trust-zone badge drawn locally in the owning endpoint's colour, titled
`<window title> — <host>` in the taskbar. Pixels come from a crop of the session surface, or from the window's own
surface when the backend provides one (`pixelSource`). You place and size the local window; the content is scaled to
fit. `⤢` (or a double click on the strip) resizes the remote window to the local size, `–` and `✕` send minimise and
close to the remote window, and minimising or restoring the local window does the same. With
`seamless.follow_remote.toggle` the local window tracks the remote window's rectangle and local moves are sent to it.
Activating a window makes its session the input target with that window id; the main window lists the windows per host.

## Accessibility

Every local control has an accessible role and name, and the status of each tile (endpoint, state, trust zone, input
target, temporary geometry) is exposed as text. Remote pixels are marked as not accessible: the shell does not claim
semantic access to remote applications. `--high-contrast` adds focus markers that do not depend on the host colour
and raises chrome contrast; `--reduced-motion` removes geometry animation and the target flash;
`view.large_target.toggle` keeps a large input-target label on the focused tile; text scales from 0.8 to 2.0.

## Source map

| Path | Contents |
|---|---|
| `src/shell_backend.h` | Backend interface: endpoints, saved workspaces and profiles as `rws::layout` values, input envelopes, reports |
| `src/core_backend.*` | `rws-core` IPC backend |
| `src/demo_backend.*` | Demo backend |
| `src/workspace_controller.*` | Topology → profile → `solve`; focus, temporary geometry, zone editor, hot-plug debounce, resize governors |
| `src/shell_controller.*` | `InputRouter` wiring, the command path, palette search, local UI state |
| `src/window_manager.*` | One `QQuickWindow` per display, screen hot-plug, composed screenshots |
| `src/qt_input.*` | Qt events → `rws::input` values; `IInputPlatformAdapter` for the Qt platform (selects X11 grabs or the native backend at run time) |
| `src/platform/native_capture.*` | Interface of a native capture backend and its factory (returns nothing when compiled out) |
| `src/platform/wayland_capture.*` | Wayland protocol core without Qt: inhibitor, pointer lock / confinement, relative pointer |
| `src/platform/wayland_capture_backend.cpp` | Qt glue: `wl_display` / seat / surface from Qt, surface lifetime, focus |
| `src/shell_settings.*` | Accessibility and input preferences, per-topology workspace variants |
| `qml/` | UI (`DisplayWindow.qml` per display, `SeamlessWindow.qml` per remote window, `Theme.qml` design tokens) |
| `tests/` | Topology → solve integration, input-router wiring against a recording backend, multi-window model sharing, Wayland capture (mock compositor, weston, KWin) |
| `../../libs/render` | `RemoteSurface` item, frame sources, fit adapter over `rws::layout` |
