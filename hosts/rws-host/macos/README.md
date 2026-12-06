# rws-host for macOS (not implemented yet)

Implements `hosts/rws-host/common/include/rws/host/backend.h` (`HostBackend`) and links the portable core
(`rws::host_core`: `AgentEngine`, `CaptureManager`, `HostCompanionServer`) exactly like `../windows/`:

| Backend call | macOS API (public only, design §31.5) |
|---|---|
| `snapshot()`, `takeWindowsChanged()` | `CGWindowListCopyWindowInfo` + AX observers (`kAXWindowCreatedNotification`, moved, resized, title, focus) |
| window requests | Accessibility (`AXUIElement`: raise, minimise, `AXPosition`/`AXSize`, close button press) |
| `captureWindow()` | ScreenCaptureKit `SCStream` per window (dirty rects → `CapturedWindow::damage`) |
| `cursorImage()` | `NSCursor.currentSystem` |
| `pointer()` / `key()` | `CGEventPost` (keysym → virtual key via the current `TISInputSource` layout) |
| `appCatalogue()` / `launch()` | `NSWorkspace` / LaunchServices (`/Applications`, `~/Applications`), launch by bundle id only |
| `hostStats()` | `host_statistics64`, `sysctl` (`getloadavg` gives a real load average) |
| `wait()` / `wake()` | `CFRunLoop` with `CFSocket` sources (or a kqueue) |
| `controllersChanged()` | menu bar status item + `UNUserNotificationCenter` |

Packaging: an app bundle run as a login item; Screen Recording and Accessibility permissions are requested from
the user. It cannot be built or tested on the Linux development host (ADR 0011).
