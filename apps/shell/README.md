# rws-shell

Qt Quick workspace UI for the Remote Workspace Shell (design §10, §12, §20.2, §21.3).
It renders remote surfaces, owns the Leader state machine and input routing, and talks to
everything else only through `ShellBackend` (`src/shell_backend.h`).

## Build

    scripts/dev.sh cmake -S . -B build/shell -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DRWS_MODULES="libs/base;libs/frame;schemas/proto;libs/ipc;libs/input;libs/render;apps/shell"
    scripts/dev.sh cmake --build build/shell
    scripts/dev.sh ctest --test-dir build/shell --output-on-failure

## Run

| Command | What it does |
|---|---|
| `rws-shell` | Connects to `rws-core` (`--socket <path>`, else `$RWS_CORE_SOCKET`, else the runtime dir). Reconnects automatically; while core is away nothing is shown as live and no input is forwarded. |
| `rws-shell --demo` | Built-in demo backend: 7 fake endpoints, 3 workspaces, animated test surfaces. No core needed. |
| `rws-shell --demo --demo-ring /shm-name` | Demo, but the first tile shows a real shared-memory frame ring (e.g. from `rws-frame-pattern --name /shm-name`). |
| `--leader <chord>` | Leader chord, e.g. `Ctrl+Space` (default) or `F13`. |
| `--size WxH` | Initial window size. |
| `--screenshot out.png [--after-ms N] [--script "..."]` | Headless render (offscreen QPA, software scene graph), then exit. |

Script steps are separated by `;`: `leader`, `key <Qt key sequence>`, `text <chars>`,
`click <x> <y>`, `move <x> <y>` (window coordinates), `cmd <command-id> [k=v ...]`, `wait <ms>`. Example:

    rws-shell --demo --screenshot palette.png --script "leader; key P; text prod"

`docs/screenshots/capture.sh` regenerates the reference screenshots.

## Keys

`<Leader>` is consumed locally and never forwarded. After it, one key runs a command; the HUD
listing the keys appears after 350 ms. Prefix mode times out after 3 s. Pressing the Leader chord
twice sends it to the focused endpoint.

| Keys after `<Leader>` | Action |
|---|---|
| `1`…`9` | Focus endpoint slot |
| `Shift+1`…`9` | Activate workspace slot |
| `H` `J` `K` `L` or arrows | Focus left / down / up / right |
| `` ` `` / `Tab` | Previous endpoint / cycle endpoints |
| `Space` | Overview |
| `P` | Command palette |
| `N` | Workspace switcher |
| `0` | Clear input focus |
| `Esc` | Release input, close local UI |
| `Enter` | Maximise / restore (temporary; saved layout is untouched) |
| `Shift+H/J/K/L` | Swap tile toward direction |
| `Ctrl+H/J/K/L` | Resize toward direction |
| `F` | Cycle fit mode (contain, cover, 1:1, stretch) |
| `T` | Zone editor: `1`…`7` template, `H`/`L` move divider, `Tab` next divider, `Enter` apply |
| `X` | Seamless windows mode |
| `Z` / `M` / `I` | Peek / move mode / picture-in-picture |
| `W` / `R` / `D` | Wake / connect / disconnect |
| `E` | Endpoint inspector (`W` `R` `D` actions, `G` publish desktop, `I` review identity) |
| `Q` | Suppress / resume output |
| `S` | Send special key |
| `Backspace` | Shield: hide all remote pixels, forward nothing (`Enter` unlocks) |
| `A` / `Shift+A` / `U` | Audio follows focus / pin audio / mute all |
| `C` / `V` | Clipboard provenance / paste into focused endpoint |

Outside prefix mode, keys and pointer events over the focused tile go to that endpoint only.
Clicking another tile focuses it; that click is not forwarded. Hover never moves keyboard focus.

## Server identity review

A session whose server identity is not trusted shows no remote pixels and receives no input.

- **Identity not yet trusted** (amber): first connection. `<Leader> E` on the tile, or a click on it, opens
  the review with host, protocol and the SHA-256 fingerprint. `T` trusts, pins and connects; `R` rejects; `Esc` decides later.
- **Identity changed** (red): the fingerprint differs from the pinned one. The same review opens, but replacing the
  pin requires typing `REPLACE` and pressing `Enter`; `N` rejects.

If core holds no pending decision the shell issues `session.reconnect` first and opens the review when core asks.

## Seamless windows

`<Leader> X` shows each remote application window core reports as its own frameless local window, framed and
titled in the owning endpoint's colour, cropping the session surface at the window's remote rectangle. Pointer
and keys in such a window go to the owning session in remote desktop pixels. The main window lists the windows per host.

## Source map

| Path | Contents |
|---|---|
| `src/shell_backend.h` | Backend interface and model row shapes |
| `src/core_backend.*` | `rws-core` IPC backend |
| `src/demo_backend.*` | Demo backend |
| `src/shell_controller.*` | Local UI state, input ownership, key/pointer routing, palette search |
| `src/leader_machine.*` | Leader prefix state machine and default bindings |
| `qml/` | UI (`Theme.qml` holds the design tokens) |
| `../../libs/render` | `RemoteSurface` item, `IFrameSource`, `ShmFrameSource`, `TestPatternFrameSource`, fit transform |
