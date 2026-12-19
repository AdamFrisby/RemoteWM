# remotewm-shell

Qt Quick workspace UI for RemoteWM (design §10–§13, §20.2, §27, §28, §36).
The shell uses `remotewm::layout` to position one window per local display. Local keyboard and pointer
events go through `remotewm::input::InputRouter`. The optional [MCP interface](../../docs/protocol/mcp.md) checks
the current focus and input permissions before sending remote events through `ShellBackend`.

## Build

    scripts/dev.sh cmake -S . -B /mnt/data/RemoteWM/build/shell -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DREMOTEWM_MODULES="libs/base;schemas/proto;libs/ipc;libs/frame;libs/layout;libs/input;libs/seamless;libs/render;apps/shell"
    scripts/dev.sh cmake --build /mnt/data/RemoteWM/build/shell
    scripts/dev.sh ctest --test-dir /mnt/data/RemoteWM/build/shell --output-on-failure

`libs/render` depends on `libs/layout` (fit and pointer mapping are `remotewm::layout::computeFit` / `tileToRemote`).

## Run

| Option | What it does |
|---|---|
| *(none)* | Connects to `remotewm-core` (`--socket <path>`, else `$REMOTEWM_CORE_SOCKET`, else the runtime dir). Reconnects automatically; while core is away nothing is shown as live and no input is forwarded. |
| `--agent-endpoint <uuid>` | Allow [MCP observation](../../docs/protocol/mcp.md) of this endpoint for this launch. Repeat for additional endpoints. |
| `--agent-control` | Allow the agent to connect, launch apps, manage windows and send input to granted endpoints. |
| `--agent-transfers` | Allow retrieval, relay and cancellation of file transfers involving granted endpoints. |
| `--agent-share <directory>` | Allow uploads from this controller directory. Requires `--agent-transfers`. |
| `--demo` | Built-in demo backend: 7 fake endpoints, 3 workspaces saved for the displays present at start, animated test surfaces. Nothing is persisted. |
| `--demo-ring /shm-name` | With `--demo`: the first tile shows a real shared-memory frame ring. |
| `--fullscreen` / `--windowed` | Override the saved window state for this launch. One window covers each participating display in fullscreen. |
| `--immersive` | Start in fullscreen Desktop mode. An explicit `--mode` still takes priority. |
| `--onboarding` | Open the first-run setup (also opens by itself until it was finished once; palette: "Set up RemoteWM"). |
| `--report-problem` | Open "Report a problem" (palette: same name). |
| `--no-tray` / `--new-instance` | No tray icon / run even when another `remotewm-shell` of this user runs (tests; otherwise the second start hands its request to the first). |
| `--displays all\|primary` | `primary`: only the primary display takes part; tiles saved for other displays collapse onto it. |
| `--size WxH` | Size of the primary display's window (windowed mode) or of the headless display. |
| `--topology <name\|file.json>` | Simulate a display arrangement (`laptop`, `dual-4k`, `ultrawide-only`, `ultrawide-portraits`, `laptop-external`, … or `remotewm::layout` topology JSON) instead of the real screens. |
| `--debounce-ms N` | Display hot-plug settle time (default 1500). |
| `--leader <chord>` | Leader chord, e.g. `Ctrl+Space` (default) or `F13`. |
| `--inhibit-shortcuts` / `--no-inhibit-shortcuts` | Request capture in windowed mode too, or disable it entirely. The host-first preference also disables capture. |
| `--hover-focus` | Hover focus with dwell (default is click to focus). |
| `--high-contrast`, `--reduced-motion`, `--text-scale F` | Accessibility options; also in the palette. |
| `--config <path>` | Settings file (default `$XDG_CONFIG_HOME/remotewm/shell.json`; not used with `--demo` / `--screenshot` unless given). |
| `--screenshot out.png [--after-ms N] [--script "..."]` | Headless render (offscreen QPA, software scene graph) of every shell window composed at its display position, then exit. |

Script steps, separated by `;`: `leader`, `key <Qt key sequence>`, `hold <seq>`, `release <seq>`, `text <chars>`
(keys, through the input router), `type <text>` / `typefile <path>` (text for the focused local text field;
`typefile` keeps a one-time code out of the command line), `clip <text>` (a local clipboard copy), `click <x> <y>`,
`move <x> <y>` (window coordinates), `cmd <command-id> [k=v ...]` (`endpointId=<name>` is resolved), `display <n>`,
`topology <name|file>` (simulated hot-plug), `activate <window>`, `window <window> <action> [x y w h]`,
`wpointer <window> <move|press|release> <x> <y>` (`<window>` = row id or `<endpoint>/<title part>`), `shot <png>`,
`state [label]` (JSON on stderr), `wait <ms>`. Scripted keys carry the native scancode a Linux platform would
deliver, so they take the production path. `--script` also works without `--screenshot`. `state` includes
`pointerCaptured`, `pointerRelative`, the `platform` capability lines and, per endpoint row, kind / state /
freshness / audio; with remotewm-core also `openSurfaces` and `ringsFromFd`.

    remotewm-shell --demo --screenshot palette.png --script "leader; key P; text prod"
    remotewm-shell --demo --topology ultrawide-portraits --debounce-ms 300 --screenshot undocked.png --script "topology laptop; wait 900"

`docs/screenshots/capture.sh` regenerates the demo-backend screenshots, `docs/screenshots/capture-core.sh` the
`core-*.png` ones against `scripts/demo.sh up` (see Screenshots).

## Desktop controls

Open **Settings** on the taskbar or search the command palette for the following actions.

| Action | What it does |
| --- | --- |
| Search | Find commands, open windows and apps. Add a separate @machine term to search one machine, for example “notes @forge”. The launcher also accepts this filter and favours pinned and frequently used apps. |
| Overview | Type part of a title, close a window, or drag a thumbnail to a local virtual desktop or another display. |
| Settings | Search by name or keyword, then press Enter to jump to the first matching section. Tab and Shift+Tab move between controls. Enter and Space activate buttons. Escape cancels a pending reset or closes Settings. Adjust frame size, taskbar position and auto-hide, contrast, motion, sampling and the global Leader. Shortcut editing checks for conflicts with the Leader and other desktop shortcuts. |
| Sessions and rules | Save up to 32 catalogue windows, including multiple instances of one app. Restore reconnects or wakes machines, matches existing windows and requests missing apps. You can cancel or choose a saved session for startup. Documents and command lines are omitted. Undo can recover up to ten session and rule removals. This temporary list clears on shield or reload. Single-instance apps may reuse an existing window. Right-click a title bar to remember that app's position, display, desktop and snap slot on this display arrangement. |
| Help | Find connection, window, clipboard and playback troubleshooting steps. Open the relevant settings, Overview or the local problem-report dialog directly from this page. |
| Notifications | Review the last 50 shell notices. The shield clears this list. |
| Clipboard history | Search up to 32 recent remote offers by machine, format, zone or time. The list omits sensitive offers, retains no text and clears on shield or disconnect. **Copy here** asks the broker for that exact item. Expired offers can no longer be fetched. |
| Performance overlay | Show the focused window's age since the last local frame update and its stream tier. Render p95 and presentation counts cover all surfaces. Workers provide decode, drop, bandwidth and latency counters when available. Native stream also supplies the codec and latest frame intervals. |

In **Settings → Appearance → Desktop wallpaper**, choose a local PNG, JPEG or BMP (up to 64 megapixels).
**Fill** crops to each display and **Fit** shows the entire picture. **Restore default** brings back
the theme background. The controller remembers the file location in its own preferences, so keep the
image in place. This applies to all RemoteWM desktops on this computer and leaves each operating
system's wallpaper alone.

**Machines** shows connection details, identity review, wake and retry actions. A short reconnect keeps
window positions for up to 30 seconds when the same window IDs return. The old surfaces and input targets
are detached while the connection is down. For a locked machine, the sign-in action needs a native
desktop stream with the relevant Host grants.

In desktop mode, Meta+R opens the launcher. Meta+E tries a known file manager in the active machine's
catalogue and opens the launcher if none is found. Ctrl+Shift+Esc opens Machines. A local desktop
environment may reserve these keys. To create a Windows or Linux desktop shortcut, right-click a launcher
entry and choose **Create local desktop shortcut**. The shortcut calls the CLI beside the shell using the
specific machine and catalogue IDs. Connect the machine first. Existing files are left untouched.

Hover over a taskbar button, then move over a thumbnail or list entry to peek at the window at its
desktop size. Moving away restores the previous view, including minimised windows. The keyboard stays
with the active app until you click a preview. Taskbar labels use the machine's application catalogue
when available. Individual previews keep their window titles.

When you are the only controller, a newly opened foreground app or unowned modal dialog on the active
machine can come forward, including a file manager's image viewer or a portal folder picker. Existing
windows brought forward on the Host do not redirect your typing. Reconnects import windows quietly.
When an unrelated window opens on another Host, its taskbar button pulses (or shows a steady highlight with
reduced motion). A confirmation dialog belonging to the active window can take focus. A background
dialog signals its parent application instead. A launch from this controller can focus one matching
application window for 15 seconds, unless you resume typing or select another window first.

Right-click a virtual desktop in the taskbar and select **Automatically tile windows**. You can also
toggle this for the current desktop under **Settings → General**. Each monitor fills its own work area
in opening order. The controller fits the app image into its tile without resizing the Host window.
Dialogs, sticky and always-on-top windows float. Turn off tiling to restore floating placements and
manual dragging, resizing and snapping. Dedicated whole-machine desktops keep their own layout.

Hover over maximise to choose a snap position. Turn on snap suggestions to choose a second window after
snapping left or right. Compact controls keep local minimise and move the other actions to the title-bar menu.
On Windows Hosts that advertise app audio control, this menu can also mute or unmute the window's process
on the Host's default playback device. The change affects everyone listening there. Apps that play audio
in a separate process may have no matching session.

### Fullscreen and login

Use **Meta+F11** to toggle fullscreen on all participating displays. **F11** still reaches the focused
application. The shell remembers changes made from the keyboard, the command palette or **Settings → General**.
The palette also has **Toggle fullscreen** for desktops that reserve the key combination.

For a dedicated desktop, enable **Immersive startup** and **Start shell at login** in General. These are independent
choices. Immersive startup always opens the shell in fullscreen Desktop mode, even if you switched to Tiles or
left fullscreen before quitting. Use `remotewm-shell --windowed` to override this once. Use `--displays primary`
to leave other monitors free.

**Ctrl+Alt+Home** releases held input and pointer capture, gives system shortcuts back to the host and minimises
the shell windows. Choose RemoteWM again from the host to resume. This also works during exclusive capture.
The shortcut depends on the host delivering the keys to RemoteWM. **Leader then Esc** releases held input
without minimising.

### Choose where shortcuts go

The default Leader is **Ctrl+Space**. In **First-run setup → Choose your Leader key**, select
**Tap Windows key** on Windows, or choose **Use another key** and tap Meta. Click **Next** to apply.
Tap and release either Windows key, then press a command key such as P for the palette.
Holding Meta with another key keeps the existing shortcut routing. The tap takes precedence over
the launcher and the guest tap preference until you choose another Leader. A double tap passes
Meta to the guest. This option works only while RemoteWM has focus and receives system keys.
The global shortcut preference is retained for other Leaders.

For a programmable keyboard, **Use another key** accepts standard F13 through F24 events.
Extra buttons labelled G1 through G18 may send macros, ordinary shortcuts or vendor-specific
events. Check the key shown during setup before choosing **Next**. Windows has no standard
F25 through F30 virtual keys.

In **Settings → Shortcuts**, click the destination next to any Desktop binding to switch between **RemoteWM**
and **Guest**. Sending a tap of Meta to the guest is a separate option. Tiles already sends system shortcuts to
the focused remote when the host allows capture. The Leader stays local in either mode.

Enable **Let the host handle system shortcuts first** to stop asking for shortcut capture in both modes.
Wayland and X11 apply this choice to the whole window. Windows also offers a separate exception for
**Alt+Tab** and **Alt+Shift+Tab**. The host can reserve some shortcuts regardless of these settings.

### Personalise the shell

In **Settings → Appearance**, select **Dark**, **Light** or **System** and an accent colour. The system
accent uses the local highlight hue with an adjusted lightness for contrast. The default is dark with amber
highlights. Machine badges keep their own colours.

**Match new Linux apps** is off by default. When enabled, the shell sends its current light or dark mode
with catalogue launches for Linux endpoints. An updated Linux seamless agent selects the corresponding
GTK Adwaita variant for the new process only. Existing instances, applications that ignore GTK theme
overrides, older agents and other operating systems may keep their usual appearance. The setting leaves
the remote desktop preferences alone. Accent colours stay local.

### Open a local file or link on another machine

In **Settings → General**, turn on **Offer RemoteWM in Open With for files and web links**.
This adds a per-user choice on Linux and Windows and leaves the current defaults alone.
Turn it off in the same place. You can also run `remotewm-shell --open` followed by one
absolute file path or HTTP(S) URL. The chooser asks for a destination each time.

- **Send copy** drops one readable local file at the centre of a running Host window.
  Pick an app that accepts drops. Edits stay on the remote machine. To bring the edited
  copy back, drag it out using the transfer tray.
- **Open link** asks the selected Windows Host to open its default browser. On that Host,
  enable **Allow opening web links until disconnect** in the RemoteWM tray menu first.
  Use a DNS name or IPv4 address. The chooser displays the full URL, including any query
  string. Check it before sending. URLs containing embedded login details are refused.

### Clipboard and sound with the Windows Host

1. Connect with **Application windows** or **Both**. For an older machine entry, check **Edit** and
   enable clipboard sharing if desired, then reconnect.
2. With one controller connected, open the RemoteWM tray menu on the Windows Host. Choose **Share new
   clipboard items until disconnect** or **Share all desktop playback until disconnect**. Each is
   independent. Check **Settings → Machines** for the current sharing status.
3. Copy new text on the Host, then use **Clipboard → Copy here** on the controller. A local copy can
   be pasted with Ctrl+V into a focused Host window when local offers are enabled. If a confirmation
   or a focus change interrupts automatic paste, follow the notification and paste in the target app.
   Use Leader then V to send a broker item to the focused machine. Clipboard items are limited to
   1 MiB on this channel. The controller prefers plain text. For items without plain
   text it can copy PNG or HTML in either direction within the same eligible trust zone.
   The receiving app must accept the offered format. Images and HTML are capped at 1 MiB.
   The shell lists the format without previewing the item.
4. In desktop mode, pasting local files asks for confirmation before starting a file drop at the
   window centre. The usual file transfer and trust-zone checks apply. Drag directly onto the intended
   control for precise placement. A target must support file drops.
5. **App volume → Playback on this computer** adjusts each session's local volume, pinning, mixing,
   focus and mute. Native playback includes the entire default output device, including notifications.
   **Playback on remote Hosts** adjusts remote process volumes for everyone using that machine.
   Choose **Listen to this app only** to hear just the selected process and its children on
   this controller. If the source becomes unavailable, playback goes silent. Choose **All
   desktop sound** to return to the full mix.

### Share your microphone with a Windows Host

Microphone capture starts off. The controller needs a working Windows recording device or
PulseAudio input. The Host needs a compatible virtual audio cable already installed. RemoteWM
does not install drivers. Apps using the same cable can hear the shared audio.

1. With one controller connected, use the Host tray to allow the controller microphone on
   the cable input. Select the matching cable output as the recording device in the remote app.
2. On the controller, go to **Settings → App volume → Controller microphone**. Check the machine
   name, choose **Share microphone…** and confirm **Start sharing microphone**.
3. Use the visible microphone control to stop. Hiding the desktop, raising the shield, losing
   the session or revoking permission stops capture. Reconnecting requires fresh consent.

Microphone and browser sharing are unavailable for production and untrusted machines.

### Windows controller

The Windows controller can start at sign-in, hand a second launch to the running shell in the same Windows
session and register the Leader globally. If Windows reserves a shortcut, choose a different combination.
To export a completed incoming transfer, drag its icon from the transfer tray or use **Copy** and paste in
Explorer. Windows Host v4 supports copy in both directions with ordinary files on local drives.
Wait for confirmation and staging to finish. Virtual files and move operations are unsupported.

**Settings → App volume** groups windows by Host and process. The slider changes the level at the
Host when you release it. Mute applies to all playback sessions for that process on the default device.

In the native Host setup, **Find nearby Hosts** listens for IPv4 announcements on your subnet for
30 seconds. Choose the Host tray option **Show code and announce on LAN**. Selecting an announcement
fills the address and port. Verify both on the Host before entering its one-time code. Discovery
does not enrol a computer or establish trust.

## Desktop integration (Linux; docs/testing/kde-controller.md)

- **App id** `io.remotewm.Shell` (`QGuiApplication::desktopFileName`): Wayland `app_id` and icon; registered with the
  host portal registry before the first portal request (Plasma's GlobalShortcuts portal refuses a connection without
  an app id, and Qt registers only on its own first portal use).
- **Single instance** (`platform/desktop_integration.*`): the first shell owns `io.remotewm.Shell` on the session bus;
  a second start (`remotewm-shell`, `--onboarding`, `--report-problem`, the launcher actions) raises it / hands the
  command over (`Activate()`, `Invoke(command)`; only `onboarding.open` and `support.report` are accepted).
- **Global Leader**: the Leader is bound as global shortcut `leader` through the XDG GlobalShortcuts portal (setting
  `input.global_leader`, default on; bound after the setup, not at the very first start). The desktop may show its
  own confirmation (Plasma: "Global Shortcuts Requested") and keeps the user's assignment from then on; a lone Caps
  Lock / Hyper cannot be a desktop shortcut, the portal's trigger then stays Ctrl+Space (or what the user set in
  System Settings › Shortcuts). An activation while RemoteWM is in the background raises its window and enters the Leader:
  with the portal's xdg-activation token where it sends one; Plasma 6.6 sends none and KWin's focus stealing
  prevention would keep the other application focused, so the shell asks KWin to activate its window through a
  one-shot KWin script (`org.kde.KWin /Scripting`, allowed for unsandboxed applications). While a remote has the keyboard and the compositor honours
  the shortcut inhibition, the compositor does not fire global shortcuts: the key reaches the shell as usual.
  State: palette › "Show what the host lets the shell capture".
- **Host shortcuts** such as Alt+Tab, Meta and Alt+F4 can reach RemoteWM even in a window. Desktop mode uses
  its shortcut preferences. Tiles forwards the keys while a remote owns input. KWin keeps Meta+Shift+Esc
  available to restore the compositor shortcuts.
- **Tray** (`platform/tray_icon.*`, StatusNotifierItem through Qt): status ("2 of 3 machines live · 1 needs
  attention"), Show, Connect ▸ per machine, Command palette, Set up, Report a problem, Quit. With a tray, closing the
  window keeps RemoteWM running (setting `desktop.tray_icon`, `--no-tray`).
- **Notifications**: errors and warnings that arrive while RemoteWM is not the active application also go to
  `org.freedesktop.Notifications` (desktop-entry hint `io.remotewm.Shell`); received files too.
- **remotewm-core service**: when no core answers 1.5 s after start, the shell asks the systemd user manager to
  start `remotewm-core.service` (packaged installs).

## First-run setup and "Report a problem"

`OnboardingDialog.qml` + `onboarding.*`: Leader (Caps Lock as Hyper / a chord / a function key / a two-key
prefix, or "press the key you want"; on KDE a button sets Caps Lock as Hyper through kxkbrc with KConfig's change
notification), display mode, clipboard default for new machines (by trust zone (default) / off / on), first machine
(protocol auto-detection: RDP 3389, VNC 5900 with its RFB greeting, RemoteWM host 47810; pairing code for a
RemoteWM host; console vs session explained), a connection test with plain-language results and the action that
fixes it (review the certificate, edit the machine), start at login. Keys: Enter next, Alt+← back, Tab, Esc.

`ReportDialog.qml` + `problem_report.*`: `~/.local/share/remotewm/reports/report-<time>.tar.gz` (and the folder):
`shell.log` (ring of the shell's log lines and Qt messages), `shell-state.json`, `versions.json`, optional
`screenshot.png`, `core-diagnostics.zip` (`remotewm diagnostics collect`: core and worker logs, counters, sessions,
audit, redacted by core), `manifest.json`. Machine names, host names, addresses and user names are replaced by
aliases unless "Include machine names" is ticked (addresses and user names are replaced either way).

## What the shell reads from and sends to remotewm-core

The contract is the "Shell contract" section of `apps/core/README.md`; `src/core_backend.*` is its only user.

- **Frame rings.** `Subscribe{accepts_fd_rings, window_surfaces}`. A `surface_changed` with `ring_fd_attached`
  carries one sealed memfd: it is taken in the (direct) message slot and opened with `ShmFrameSource::openFd`,
  which always consumes it; whatever is not claimed is closed when the message handler returns. A named ring
  (`shm_name`) is the fallback for peers that still publish one. Identity is surface id + generation: a higher
  generation replaces the ring, `removed` drops it, a metadata-only copy (snapshot, `session_changed`) keeps the
  ring of the same generation and drops a stale one. Every ring is dropped when the connection to core is lost.
- **Freshness.** `Session.freshness` / `stale` decide what a tile may look like: `stale` never renders as live even
  while the transport is up; the overlay counts the age of the last frame from `last_frame_age_ms`.
- **Focus.** Core activates a workspace (connecting and waking what its tiles need) with the input focus at none.
  The shell neither restores a remembered focus nor picks a primary tile on activation or at start; focus only
  follows an explicit choice (`<Leader> 1…9`, a click, the palette) or a focus core reports.
- **Input.** Envelopes are stamped with `CLOCK_MONOTONIC` (`monotonic_time_ns`). An event for a seamless window
  that has its own surface carries `window_id`, the window's `surface_id` and surface-local coordinates (keys: a
  keysym for the symbol the key produces, the same one on release, beside the physical HID usage). There is no desktop-coordinate fallback.
- **Displays.** One-off resize = `session.resize`; its outcome is the `display_request_result` event (toast, and
  "Last resize" in the inspector). `monitor_layout_changed` fills "Remote monitors".
- **Audio.** `audio.follow_focus`, `audio.pin.toggle`, `audio.mute_all`; the desktop mixer also offers per-session gain and mixing. Each tile, the rail and the inspector show
  `Session.audio` (playing / muted and why / pinned / unsupported). Pinning an endpoint whose connection mode has
  no audio (VNC) is refused with core's reason and is not sent.
- **Clipboard.** Nothing crosses a trust zone without an explicit action. A local copy is announced to the broker
  as a content-free offer (size only; `clipboard.local_offers.toggle` turns even that off). Core's request for the
  text is only noted; the text is read from the local clipboard and handed over when the user pastes
  (`<Leader> V`) and the controller's item is the newest one. `clipboard_confirmation` opens the confirmation
  card; the answer is `clipboard.confirm`. Remote → this computer happens only through
  `clipboard.copy_to_local` and is confirmed the same way when zones differ.
- **Seamless input role.** `EndpointStatus.seamless_detail` ends in `; input=owner|observer|unavailable[: reason]`
  (rows: `seamlessInput`, `seamlessInputReason`; window rows: `inputRole`, `viewOnly`). An observer's windows are
  titled "view only (another controller owns input)". Window input always leaves window-targeted and
  surface-local; the shell never reroutes it to the session's desktop (core drops it in observer state). Keys
  carry `physical_usage` and `active_modifiers`; a modifier is its own key event and never carries text.
- **Per-topology workspace variants** live in core: a variant is a `Workspace` with `variant_of` = the base
  workspace's id and `topology_profile_id` = the topology it is for (own id, own zone / tile ids, slot 0). The
  shell shows a family as one row and solves the member for the topology it is on; core activates the same member
  (`workspace.activate` result `workspace_id`, and the unsolicited `workspace_changed{activated}` after a
  dock / undock), which the shell follows for focus and tile reports. `exact=true` is passed through.
  `workspace_variants` left in `shell.json` by older shells are upserted into core once and removed from the file
  as core acknowledges them; entries whose workspace or topology core does not know stay in the file.

## Displays and layout

- **One window per display.** The topology is built from `QGuiApplication::screens()` (connector, manufacturer, model,
  serial, logical geometry, device pixel ratio, rotation, primary, internal panel). Each window reports its *stage*
  (window minus rail and banner); `remotewm::layout::solve` runs against those stages, so tile rectangles are DIP inside
  the stage of the display they belong to.
- **Topology profiles.** The current topology is matched against the stored profiles (`selectProfile`, fuzzy, learns
  renamed connectors). An unknown arrangement gets a derived profile. Profiles are stored through the backend
  (`UpsertTopology` in remotewm-core, display alias in `DisplayInfo.key`).
- **Workspaces.** A saved workspace is its zones + tiles (`Zone.display_key` = profile display alias). A workspace
  without tiles shows every connected endpoint in an automatic template (66/34 or thirds on an ultrawide, spread over
  all displays); it becomes a saved workspace when you edit or save it.
- **Home topology and variants.** A workspace is bound to the topology it was saved on. On another topology it is
  shown remapped by the solver (primary endpoint in the main area, others in a compact strip or overview only); the
  saved layout is never rewritten. Editing zones there stores a *variant for that topology* in the backend
  (remotewm-core; memory only with `--demo`); "Revert layout" on a variant deletes it.
- **Projections are tiles.** A published Desktop Projection is a row of the endpoint model (`kind = projection`):
  it gets a tile in the automatic layout, the first direct-focus slot the endpoints left free, an overview card
  and, in a saved workspace that has no tile for it yet, a floating tile until `Save layout` adopts it
  (`Tile.projection_id`).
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
| `E` | `session.inspect` | Endpoint inspector (`W` `R` `D`, `Tab` / `G` virtual desktops, `A` pin audio, `M` edit, `C` enrol companion, `I` review identity) |
| `Q` | `session.output.toggle` | Suppress / resume output |
| `S` | `session.special_key.send` | Send special key… |
| `Backspace` | `security.shield` | Shield: hide all remote pixels, forward nothing (`Enter` unlocks) |
| `A` / `Shift+A` / `U` | `audio.follow_focus` / `audio.pin.toggle` / `audio.mute_all` | Audio |
| `C` / `V` | `clipboard.history` / `clipboard.paste` | Clipboard |
| `Ctrl+Shift+L` | `workspace.edit.toggle` | Lock / unlock workspace editing |

Palette only: `workspace.layout.save`, `.revert`, `.export`, `endpoint.add`, `endpoint.edit`, `companion.enrol`,
`projection.stop`, `clipboard.copy_to_local`, `clipboard.local_offers.toggle`, `identity.review`,
`input.hover_focus.toggle`, `input.modifiers.cycle`, `input.capabilities`, `view.high_contrast.toggle`,
`view.reduced_motion.toggle`, `view.large_target.toggle`, `view.text.larger` / `.smaller`,
`seamless.follow_remote.toggle`. `tile.move` opens a searchable destination picker. Save the layout to keep the exchange, or revert to undo it.
Leader bindings, the palette, on-screen buttons and commands forwarded by remotewm-core all go through
`ShellController::invoke`.

## Input

- Keys are identified by `nativeScanCode` → USB HID usage (`remotewm::input` keymap); events without a scancode fall back
  to the Qt key's US position, then to committed text.
- The router owns the single input-ownership state shown in the rail (`LocalCommand`, `RemoteFocused`,
  `RemoteExclusive`, `NoTarget`, `Shielded`). A focus change releases every key and button held on the old session
  before the new one becomes the target, and the shell tells core with `ReportFocus`.
- A modifier that is physically held across a focus change is not applied to the new target until it is pressed again.
- Click to focus; the focusing click is not forwarded. Hover never moves focus unless hover focus is enabled, and then
  only after a dwell, never during a drag; the candidate tile is marked before routing changes.
- Pointer positions are mapped to remote pixels with `remotewm::layout::tileToRemote`; the letterbox is not part of the
  remote, a drag that leaves the content is clamped to its edge.
- **Modifier profiles** per endpoint (`physical`, `native`, `mac-from-pc`, `pc-from-mac`, `pc-from-mac-cmd-ctrl`):
  `input.modifiers.cycle`, stored in the settings file.
- **Send special key** lists `remotewm::input::specialKeySequence` for the focused endpoint's OS and protocol; entries that
  have no meaning there are disabled with the reason.
- **Pointer capture** (`<Leader> B`): exclusive input, shown in the rail and on the tile; relative motion when both the
  endpoint and the platform support it. `<Leader> Esc` always releases it.

### What the host platform lets the shell capture

`input.capabilities` shows this for the running platform.

| Platform | Host shortcuts while a remote owns input | Pointer capture | Global shortcuts |
|---|---|---|---|
| Windows | Foreground RemoteWM window only. Ctrl+Alt+Delete and Win+L stay with Windows. | Yes | See Windows controller |
| X11 (xcb) | Inhibited with a keyboard grab when requested (`--fullscreen` or `--inhibit-shortcuts`) | Yes (pointer grab) | No |
| Wayland | Inhibited with `keyboard-shortcuts-inhibit` when requested and **when the compositor advertises and grants it** | `pointer-constraints` lock + `relative-pointer` (confinement when the endpoint has no relative mode), when advertised | No |
| offscreen | No | No | No |

The guaranteed escape chord of shell mode (own compositor session) is not provided by this application mode.

### Wayland

Qt 6.10 has no API for these protocols, so the shell speaks them itself on Qt's connection
(`src/platform/wayland_capture*`). Nothing is assumed: at start the shell binds what the compositor advertises, and
`input.capabilities` shows each protocol as *not available* (with the missing interface name), *available*,
*requested, not in effect* or *active*.

- **Shortcut inhibition** (`zwp_keyboard_shortcuts_inhibit_manager_v1`). Desktop requests it for the focused
  shell window so its own bindings work even without an active guest. Tiles requests it while a remote owns input.
  Leaving the application releases the request. The compositor decides whether the request takes effect and tells the shell (`active` / `inactive`);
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
  protocol XML is vendored in `third_party/wayland-protocols`. `-DREMOTEWM_SHELL_WAYLAND=AUTO|ON|OFF` (default `AUTO`:
  built when everything is present). Without it the shell still runs on Wayland and reports all of the above as
  unavailable.

Tests: `remotewm_shell_wayland_tests` (protocol transitions against an in-process mock compositor),
`remotewm_shell_wayland_compositor` (the shell under weston on Xvfb with real pointer and key input from xdotool: lock,
relative motion, `<Leader> Esc`, focus loss) and `remotewm_shell_wayland_kwin` (the shell under `kwin_wayland --virtual`:
inhibitor lifetime). The last two carry the `integration` label and are skipped when the compositor is not installed.

## Server identity review

A session whose server identity is not trusted shows no remote pixels and receives no input.

- **Identity not yet trusted** (amber): first connection. `<Leader> E` on the tile, or a click on it, opens
  the review with host, protocol and the SHA-256 fingerprint. `T` trusts, pins and connects; `R` rejects; `Esc` decides later.
- **Identity changed** (red): the fingerprint differs from the pinned one. The same review opens, but replacing the
  pin requires typing `REPLACE` and pressing `Enter`; `N` rejects.

If core holds no pending decision the shell issues `session.reconnect` first and opens the review when core asks.

## Endpoints, gateways, companions

Choose **Add endpoint → RemoteWM Host** and select an enrolled Host, or enter its address, port
(default 47810) and one-time code. **Test and enrol** exchanges the code and pins the certificate.
Review the granted scopes before choosing **Add and connect**.

| View | Required scope | Result |
| --- | --- | --- |
| Application windows | `seamless` | Individual windows with no desktop connection |
| Desktop | `stream` | The physical console through the native stream worker |
| Both | `seamless` and `stream` | Application windows plus a virtual desktop for the console |

The Host uses the signed-in console. Local users can see the actions. A Host entry has no RDP or VNC
login profile. To keep an existing RDP or VNC connection, add the Host as a separate endpoint.
If the console stream is unavailable, **Both** can still open application windows.

`endpoint.add` / `endpoint.edit` (inspector `M`) open the same dialog. RDP endpoints have an optional **gateway**
(host, port, its own user / domain and its own password: a second vault entry, never "the same credentials") and
**drive redirection** (off / read-only / read-write: only core's per-endpoint transfer folder; always read-only in
the production zone). When editing, an empty password keeps the stored credential. The dialog also selects the
companion that runs on the endpoint.

`companion.enrol` (inspector `C`) enrols a companion on an endpoint, or a wake relay: address, your name for it,
what to ask for (projection, seamless tunnel) and the one-time code from `remotewm-companion enrol-code`. The code is
typed into a password field, passed to core in one request (sent with `sendSensitive`) and cleared; it is never
stored or logged. The result lists what the code granted and, separately, what it did not.

## Virtual desktop projection (UC-113)

Inspector → **Virtual desktops / workspaces** (`Tab` or `G`) lists what the endpoint's companion enumerated: name,
the mode label (`Independent`, `Active-only`, `Dedicated virtual output`, `Permission required`, `Unsupported`) and
provenance (provider, how stable the desktop's identity is, when it was observed, whether the answer is cached);
`U` asks again. `G` on a desktop opens **Publish as screen**: name (default `<endpoint> / <desktop>`), canonical
size, input or view-only; `Enter` publishes. A source that changes the endpoint's own console needs a second,
explicit `Y`, and for as long as it is published its tile and the rail carry a console-impact marker.

The projection then is an ordinary tile tagged `⧉ PROJECTION OF <endpoint>`, with the lifecycle shown as core
reports it: Starting, Live, Suspended (endpoint locked: pixels hidden), Stale (transport lost: last frame at most,
never live; core's automatic re-attach round is shown as "attempt n of m" with one pip per attempt,
`core-projection-reattach.png`), Needs confirmation (`READY` + `ready_but_inactive`: nothing attaches until `R`
then `Y` in its inspector, which sends `projection.publish confirm=true`; a plain reconnect is refused locally,
`core-projection-confirm.png`), Unbound, Permission required, Stopped, Error. Both screenshots come from
`REMOTEWM_SHELL_SHOT_DIR=<dir> remotewm_shell_tests --gtest_filter='CoreBackendProjection.Stale*'` (scripted core). Its pixels only ever come from the surface of its own
transport session; when that is gone the tile says so and never shows the endpoint's console (or any other
desktop) in its place. `D` in its inspector, `projection.stop` or `G` on the published desktop stop it: the
transport closes, the desktop and its applications keep running. `R` publishes it again; `X` removes the
definition.

## Seamless windows

`<Leader> X` shows each remote application window core reports as its own local top-level window: frameless, with a
frame, title strip and trust-zone badge drawn locally in the owning endpoint's colour, titled
`<window title> — <host>` in the taskbar. When core provides a per-window surface (`▣ own surface` in the strip)
the local window shows that surface whole, so a remote window that is covered on the remote desktop is still
complete here; pointer events then carry the window id and surface-local coordinates, and the window reports its
stream tier to core (focused while it owns input, visible, hidden when minimised; everything hidden while seamless
mode is off). Without a surface the window is a crop of the session surface, as before. Menus and other popups
that have their own surface are borderless children with a one-pixel host-coloured edge, placed relative to their
parent's local window and scaled with it. You place and size the local window; the content is scaled to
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
| `src/shell_backend.h` | Backend interface: endpoints, saved workspaces and profiles as `remotewm::layout` values, input envelopes, reports |
| `src/core_backend.*` | `remotewm-core` IPC backend |
| `src/demo_backend.*` | Demo backend |
| `src/workspace_controller.*` | Topology → profile → `solve`; focus, temporary geometry, zone editor, hot-plug debounce, resize governors |
| `src/shell_controller.*` | `InputRouter` wiring, the command path, palette search, local UI state |
| `src/window_manager.*` | One `QQuickWindow` per display, screen hot-plug, composed screenshots |
| `src/qt_input.*` | Qt events → `remotewm::input` values; `IInputPlatformAdapter` for the Qt platform (selects X11 grabs or the native backend at run time) |
| `src/platform/native_capture.*` | Interface of a native capture backend and its factory (returns nothing when compiled out) |
| `src/platform/wayland_capture.*` | Wayland protocol core without Qt: inhibitor, pointer lock / confinement, relative pointer |
| `src/platform/wayland_capture_backend.cpp` | Qt glue: `wl_display` / seat / surface from Qt, surface lifetime, focus |
| `src/shell_settings.*` | Accessibility, input and clipboard preferences; legacy workspace variants (read-only, imported into core) |
| `qml/` | UI (`DisplayWindow.qml` per display, `SeamlessWindow.qml` per remote window or popup, `InspectorPanel.qml`, `AddEndpointDialog.qml`, `EnrolDialog.qml`, `Theme.qml` design tokens) |
| `tests/` | Topology → solve integration, input-router wiring against a recording backend, multi-window model sharing, `core_backend_test.cpp` (CoreBackend against a scripted core on a real IPC socket: ring descriptors incl. 50 surface replacements with `/proc/self/fd` and mapping counts, projections, per-window surfaces and input, freshness, audio, clipboard, endpoint edit, enrolment), Wayland capture (mock compositor, weston, KWin) |
| `../../libs/render` | `RemoteSurface` item, frame sources (`ShmFrameSource::openFd` for sealed memfd rings, `open` for named ones), fit adapter over `remotewm::layout` |

## Screenshots (`docs/screenshots`)

Demo backend (`capture.sh`): `workspace`, `overview`, `palette`, `leader-hud`, `special-keys`, `zone-editor*`,
`inspector`, `inspector-desktops`, `inspector-publish`, `inspector-publish-confirm` (active-only confirmation),
`enrol-companion`, `add-endpoint`, `seamless`, `shield`, `clipboard-confirm`, `maximised`, `pip`, `high-contrast`,
`workspaces`, `incident`, `topology-*`.

Real remotewm-core and the dockerised endpoints (`capture-core.sh` after `scripts/demo.sh up`):

| File | Shows |
|---|---|
| `core-identity-review.png`, `core-identity-accepted.png` | First-connection identity review of the RDP endpoint; all five endpoints live after acceptance |
| `core-workspace.png` | Five endpoints (VNC, VNC/TLS, VNC none, RDP, RDP shadow), one focused (= `docs/architecture/e2e-demo-five-endpoints.png`) |
| `core-seamless-real.png`, `core-seamless-desktop.png` | Per-window surfaces: the remote clock is mostly covered by another window on the remote desktop (second file), yet both are complete in their own local windows (first file) |
| `core-audio.png` | VNC refuses an audio pin with the reason; RDP session muted by mute-all; inspector audio rows |
| `core-clipboard-confirm.png` | A local copy pasted into another trust zone waits for confirmation |
| `core-endpoint-edit.png` | Edit dialog with RDP gateway and drive redirection |
| `core-enrol.png` | Companion enrolled through the dialog (granted and not-granted scopes; code field empty) |
| `core-projection-desktops.png`, `-publish.png`, `-inspector.png` | Desktops of the endpoint's companion (real `remotewm-companion` + Xvnc provider), the publish form, the published state |
| `core-projection-live.png`, `-overview.png`, `-stopped.png` | The projection as a live tile with input (text typed into it), in the overview, and after stop |
| `core-zone-saved.png`, `xcb-real-keys.png` | Zone editor saved through core; real X key events (xdotool, Xvfb) routed to two endpoints |
