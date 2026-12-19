# remotewm-host for macOS (experimental)

The signed Host has been tested on a Mac with the native Windows controller. Pairing, reconnecting,
live per-window video and remote input worked. Updates signed with the same development identity
retained pairing, Accessibility and Screen & System Audio Recording access in this test.
Application audio passed synthetic sample and filter checks. Live listening and interaction with
protected system prompts remain unverified.

Implements `hosts/remotewm-host/common/include/remotewm/host/backend.h` (`HostBackend`) and links the portable core
(`remotewm::host_core`: `AgentEngine`, `CaptureManager`, `HostCompanionServer`) exactly like `../windows/`. Public APIs
only (design §31.5). See ADR 0011 for the original design.
The platform-free logic is unit-tested on Linux; everything else is checked by `VERIFY.md` on a real Mac and by the
manual CI job `.github/workflows/macos-host.yml` (compile + tests only, no GUI session).

## Application audio

**RemoteWM → Allow Application Audio** is checked by default. The checkmark means that a
controller can request sound. No audio stream starts until the controller selects **Listen**
on a window. This uses the existing **Screen & System Audio Recording** permission and requires
one input-enabled controller with Accessibility access.

**Listen** shares the selected application's audio, including its other windows and tabs.
Sound from separate helper processes may be absent. Deselect the source to stop listening.
Uncheck **Allow Application Audio** on the Mac to stop playback and block future requests.
The Host remembers this choice across restarts. An unset preference allows selection, and a
saved false value stays off. The previous session-only menu wrote no persistent default.

Losing either permission, disconnecting, or adding another controller stops the stream without
changing the saved choice. A new **Listen** selection is required to start again.

One [ScreenCaptureKit application filter](https://developer.apple.com/videos/play/wwdc2022/10156/?time=341)
limits playback to the selected owner. The video streams remain silent. The Host never falls back to a
desktop mix or microphone. The controller must support independent desktop packets and explicit app
selection. This capability is separate from remote application volume controls. See [VERIFY.md](VERIFY.md)
for the optional isolation test.

| Path | What |
|---|---|
| `portable/` | plain C++, built everywhere, tested on Linux by `remotewm_host_mac_tests` (`tests/`): keysym → virtual key + CGEventFlags, reverse keyboard-layout map with dead keys, `KeyPlanner` (which CGEvents to post for a key), window classification / AX↔CG matching / hit testing, points↔pixels mapping, ScreenCaptureKit damage and crop arithmetic, pointer event types and click counting, app catalogue model, statistics arithmetic, permission texts, command line |
| `src/mac_backend.*` | `MacBackend : HostBackend` (window model, actions, input, stats, event loop) |
| `src/sck_capture.*` | per-window ScreenCaptureKit streams (+ `CGWindowListCreateImage` fallback via `dlsym`) |
| `src/keyboard_layout.*` | `TISInputSource` + `UCKeyTranslate` → `LayoutMap` |
| `src/app_catalogue.*` | bundle scan, icons, launch by id |
| `src/status_ui.*` | menu bar status item, on-screen indicator, notifications, permissions window |
| `src/main.mm` | CLI verbs (same as `remotewm-host.exe`), install / login item, run loop, user-initiated restart after setup |
| `bundle/` | `Info.plist.in` (`LSUIElement`, `LSMinimumSystemVersion` 13.0, `NSScreenCaptureUsageDescription`), hardened-runtime entitlements |
| `build.sh` | configure + build on a Mac (Homebrew deps, deployment target 13.0) |
| `ci/` | **stopgap** Darwin shim for Linux-only calls in other modules (see "Needed elsewhere") |

## API map

| Backend call | macOS API |
|---|---|
| `snapshot()` | `CGWindowListCopyWindowInfo(kCGWindowListOptionAll \| ExcludeDesktopElements)` (ids = `CGWindowID`, front-to-back order, bounds, layer, pid) joined per process with `AXUIElement` windows (`kAXWindowsAttribute`, one `AXUIElementCopyMultipleAttributeValues` per window: position, size, title, minimised, subrole, modal, `AXFullScreen`) by frame + title — there is no public AX → `CGWindowID` API (`_AXUIElementGetWindow` is private). Layer 0 = normal, 3 = utility, 8 = dialog, 101 = popup menu, other layers of a listed app without an AX window = popups. Off-screen windows are listed only when AX says they are minimised (other Spaces / hidden apps are left out). |
| `takeWindowsChanged()` | `AXObserver` per app (window created / moved / resized / (de)miniaturised / focused / main, app hidden / shown; per window: destroyed, title), `NSWorkspace` launch / terminate / activate / hide / Space notifications, `CGDisplayRegisterReconfigurationCallback`, and a 500 ms on-screen `CGWindowList` signature poll as a safety net |
| `workArea()` | primary `NSScreen.visibleFrame` (menu bar and Dock excluded) |
| focus / raise / close / minimise | `kAXFrontmostAttribute` on the app (fallback `-[NSRunningApplication activateWithOptions:]`) + `kAXMainAttribute` + `kAXRaiseAction`; `kAXCloseButtonAttribute` → `kAXPressAction` (polite close only); `kAXMinimizedAttribute` |
| maximise / restore | `nativeMaximise = false`: the engine emulates maximise with `setClientRect` at the work area (the green button's zoom is app-defined "fit content"). `restore()` deminiaturises, leaves full screen, or presses the zoom button of a window the user zoomed to fill the screen |
| `setFullscreen()` | `"AXFullScreen"` attribute (no public constant; settable on windows with a full-screen button) |
| `setClientRect()` | `kAXSizeAttribute`, `kAXPositionAttribute`, size again (macOS clamps to the current display before a move) |
| `captureWindow()` | ScreenCaptureKit: `SCContentFilter initWithDesktopIndependentWindow:`, `SCStreamConfiguration` (window size in pixels, 32BGRA, sRGB, no cursor, `queueDepth` 3, ≤ 30 fps, `ignoreShadowsSingleWindow` on 14+); newest complete frame cropped to `SCStreamFrameInfoContentRect`, `SCStreamFrameInfoDirtyRects` → `CapturedWindow::damage`; premultiplied alpha (rounded corners stay transparent). First call starts the stream (nullopt until the first frame), idle streams stop after 3 s. `CGWindowListCreateImage` (deprecated 14, obsoleted for 15+ targets, resolved with `dlsym`) only when forced or after three non-permission stream failures |
| `cursorImage()` | `+[NSCursor currentSystemCursor]` rendered at the desktop scale; serial = hash of pixels + hot spot |
| `pointer()` | `CGEventCreateMouseEvent` + `CGEventPost(kCGHIDEventTap)`; `*Dragged` types while buttons are held, `kCGMouseEventClickState` from `ClickTracker` (`NSEvent.doubleClickInterval`), `CGEventCreateScrollWheelEvent2` in lines; a click whose point is covered by another process's window answers `occluded` |
| `key()` | `KeyPlanner` over the current layout's `LayoutMap`: `CGEventCreateKeyboardEvent` with explicit `CGEventFlags` (incl. left/right device bits), dead-key sequences, `CGEventKeyboardSetUnicodeString` for characters the layout cannot type; the target app is made frontmost first (`focus_failed` otherwise) |
| `appCatalogue()` / `launch()` | `.app` bundles in `/Applications`, `/System/Applications`, `~/Applications` (+ one sub-folder level), `NSBundle` info, `LSApplicationCategoryType` → freedesktop categories, `-[NSWorkspace iconForFile:]` → PNG ≤ 64 px; launch = the enumerated bundle URL after re-checking its `CFBundleIdentifier`, `openApplicationAtURL:configuration:completionHandler:` |
| `hostStats()` / `cpuTimes()` | `host_statistics64(HOST_VM_INFO64)`, `host_statistics(HOST_CPU_LOAD_INFO)`, `sysctl` `hw.memsize` / `vm.swapusage` / `kern.boottime`, **real** `getloadavg()` |
| `wait()` / `wake()` | sockets in a `kqueue` wrapped in a `CFFileDescriptor` on the main run loop; `nextEventMatchingMask:` pumps AppKit (status item, windows, AX callbacks, workspace notifications); `wake()` signals a `CFRunLoopSource` that posts an application-defined `NSEvent` |
| `controllersChanged()` | `NSStatusItem` ("RemoteWM" / orange "RemoteWM ●", names in the menu and tooltip), a click-through indicator panel at the top of the main display on every Space (`NSWindowSharingNone`: not in captures), `UNUserNotificationCenter` notification per new controller |

Coordinates: desktop pixels = CoreGraphics global points × one scale factor (the largest `backingScaleFactor`,
override `REMOTEWM_HOST_MAC_SCALE`). A whole window (title bar included: macOS apps draw their own) is the streamed
"client area"; frame extents are 0.

Modifiers: protocol Shift / Control / Alt / Super = Shift / Control / **Option** / **Command**. Keysyms `Super_*`,
`Meta_*` = Command, `Alt_*` = Option, `ISO_Level3_Shift` / `Mode_switch` = right Option. Insert = Help, Print /
Scroll_Lock / Pause = F13 / F14 / F15, Num_Lock = keypad Clear. A controller that wants Ctrl+C to copy on a Mac must
send Super+C (a controller-side mapping, not the agent's).

## Permissions (TCC)

| Permission | Needed for | Without it |
|---|---|---|
| Screen Recording | window pixels, window titles from CoreGraphics, cursor | `per_window_pixels` / `cursor` not offered; hello_ack `reason` starts with `screen_recording_permission_required` |
| Accessibility | window actions, AX metadata (minimised windows, focus, subrole), `CGEventPost` input | input not offered (`accessibility_permission_required`); window requests answer `accessibility_required` |

The engine negotiates capabilities at startup. The Permissions window refreshes on activation and every two
seconds. Each missing permission starts with **Request Access**, then offers **Open System Settings**. Use
**Reveal in Finder** to identify this exact copy. After granting both permissions, use **Restart RemoteWM Host**
once if needed. The button remains available even if macOS still reports a denial. The Host does not relaunch
automatically when a switch changes. A revoked permission stops the corresponding functionality.
See [Signing](VERIFY.md#2-signing-do-this-before-granting-permissions) before updating a local installation.

## Install, files, CLI

Per user, no administrator rights: `remotewm-host.app/Contents/MacOS/remotewm-host --install [--port N] [--no-start]` copies the
bundle to `~/Applications/RemoteWM Host.app`, registers it as a login item with `SMAppService.mainAppService` (macOS 13+;
the installed copy registers itself) or, if that is refused (typically an ad-hoc signed build), writes
`~/Library/LaunchAgents/<bundle id>.plist` (Aqua session, `RunAtLoad`). Other verbs as on Windows: `--enrol`,
`--list-controllers`, `--revoke`, `--fingerprint`, `--status`, `--uninstall [--purge]`, plus `--permissions`;
`--out FILE` everywhere.

Files: `~/Library/Application Support/RemoteWM Host/` (`config.json`, `state/` = identity key, enrolled controllers,
pending codes, audit log — 0600 files in a 0700 directory, written by the shared `StateStore`; **not in the Keychain**,
see below), `~/Library/Logs/RemoteWM Host/remotewm-host.log` (JSON lines, metadata only, rotated at 5 MiB).

## Limits and known gaps

- Unverified end to end (VERIFY.md). Most likely to need adjustment on first contact: the unit of
  `SCStreamFrameInfoContentRect` / dirty rects (handled by a fit heuristic, `portable/window_model.h`), AX ↔ CG window
  matching for apps with several same-sized untitled windows, activation of other apps on macOS 14+ (cooperative
  activation), and posting events with a private `CGEventSource` (`REMOTEWM_HOST_MAC_EVENT_SOURCE=hid` switches).
- Mixed-DPI multi-display: one scale for the whole desktop; windows on a 1x display are captured at 2x.
- No per-window `urgent` state (Dock bounce has no public observable), no projection, no wake relay.
- Protocol v4 supports application playback independently of file transfers. Protocol v3 remains available for older clients.
- `launch()` is asynchronous: an app that fails to start is only logged (`launch.failed`).
- Sheets attached to a window are separate CG windows without an AX window entry: listed as ordinary windows.
- Several users logged in at once each run their own remotewm-host: give each a different `port` in `config.json`.

## Needed elsewhere (not changed by this stream)

1. **Keychain for the identity key**: `StateStore` (apps/companion/server/state.*) writes `key.pem` as a 0600 file.
   A pluggable key store (load/save callbacks) would let remotewm-host keep it in the login Keychain
   (`SecItemAdd` with `kSecClassKey`, `kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`).
2. Capabilities are read once by `AgentEngine`; a "capabilities changed" hook would avoid the restart on permission
   changes.
