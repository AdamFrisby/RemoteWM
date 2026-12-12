// Value types for seamless application windows (ADR 0009).
// Everything here describes REMOTE state reported by an endpoint-side agent: treat as untrusted.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/ids.h"

namespace remotewm::seamless {

// Agent-scoped window id (X11 XID on X11 endpoints). Unique only within one agent session; 0 = none.
using RemoteWindowId = std::uint64_t;

struct Point {
    std::int32_t x = 0, y = 0;
    bool operator==(const Point&) const = default;
};

// Remote desktop pixels, origin top-left of the remote desktop.
struct Rect {
    std::int32_t x = 0, y = 0, w = 0, h = 0;
    bool empty() const noexcept { return w <= 0 || h <= 0; }
    bool contains(Point p) const noexcept { return p.x >= x && p.y >= y && p.x - x < w && p.y - y < h; }
    bool operator==(const Rect&) const = default;
};
Rect intersect(const Rect& a, const Rect& b) noexcept;  // empty Rect{} when disjoint

// Window-manager decoration around the client area (_NET_FRAME_EXTENTS).
struct FrameExtents {
    std::int32_t left = 0, right = 0, top = 0, bottom = 0;
    bool operator==(const FrameExtents&) const = default;
};

struct Size {
    std::int32_t w = 0, h = 0;
    bool empty() const noexcept { return w <= 0 || h <= 0; }
    bool operator==(const Size&) const = default;
};

// WM_NORMAL_HINTS of a window (protocol v3), client-area pixels. A {0,0} member means "not set".
// A size the window accepts is base + n * inc (per axis, n >= 0), within [min, max].
struct SizeHints {
    Size min, max, inc, base;
    bool operator==(const SizeHints&) const = default;
};
// The nearest size not larger than `wanted` that the hints accept (never below min, or 1x1).
Size constrainSize(const SizeHints& hints, Size wanted) noexcept;

enum class WindowType : std::uint8_t {
    Normal,
    Dialog,
    Utility,
    Toolbar,
    Splash,
    Menu,
    DropdownMenu,
    PopupMenu,
    Tooltip,
    Combo,
    Notification,
    Dnd,
    Dock,
    Desktop,
    Unknown,
};
const char* toString(WindowType) noexcept;
WindowType windowTypeFromString(std::string_view) noexcept;  // Unknown when unrecognised

struct WindowState {
    bool mapped = true;
    bool minimised = false;
    bool maximised = false;
    bool fullscreen = false;
    bool focused = false;
    bool modal = false;
    bool overrideRedirect = false;
    // Some part of the window is covered by a window above it on the remote desktop.
    // In RegionCarved mode the covered part shows the covering window's pixels.
    bool occluded = false;
    // Protocol v3: the window asks for attention (WM_HINTS urgency / _NET_WM_STATE_DEMANDS_ATTENTION).
    bool urgent = false;
    bool operator==(const WindowState&) const = default;
};

struct RemoteWindow {
    RemoteWindowId id = 0;
    SessionId session{};    // stamped by the controller, never taken from the wire
    EndpointId endpoint{};  // stamped by the controller, never taken from the wire
    std::string title;      // UTF-8, control characters stripped, capped
    std::string appId;      // WM_CLASS class / app id
    std::uint32_t pid = 0;  // 0 = unknown; remote-claimed, informational only
    Rect rect;              // client area in remote desktop px
    FrameExtents frame;
    WindowState state;
    std::uint32_t stacking = 0;  // 0 = bottom-most
    RemoteWindowId parent = 0;   // transient-for / owner, 0 = none
    WindowType type = WindowType::Normal;
    // --- Protocol v3 metadata (ADR 0010). Empty / zero when the agent or the negotiated version lacks it. ---
    std::string wmClass;              // WM_CLASS class (the same source as appId)
    std::string wmInstance;           // WM_CLASS instance
    std::string role;                 // WM_WINDOW_ROLE
    RemoteWindowId transientFor = 0;  // WM_TRANSIENT_FOR target window, 0 = none
    SizeHints hints;
    std::uint32_t iconSerial = 0;  // changes whenever the window's icon changes; 0 = the window has no icon
    std::string desktopFile;       // best-effort desktop entry id ("firefox.desktop"), "" = unknown
    // Id of the client (controller) that last gave this window the remote keyboard focus; "" = nobody / the
    // endpoint itself / a controller without an identity (v1, v2).
    std::string focusClient;
    int volumePercent = -1;  // no playback session unless advertised
    bool audioMuted = false;
    bool operator==(const RemoteWindow&) const = default;

    Rect frameRect() const noexcept;  // rect grown by frame extents
};

struct DesktopSnapshot {
    std::uint64_t seq = 0;
    std::int32_t desktopWidth = 0, desktopHeight = 0;
    std::vector<RemoteWindow> windows;
};

// Sets state.occluded on every mapped, non-minimised window whose frame rect intersects the frame
// rect of a mapped, non-minimised window with a higher stacking value. O(n^2), n is capped by the protocol.
void computeOcclusion(std::vector<RemoteWindow>& windows) noexcept;

}  // namespace remotewm::seamless
