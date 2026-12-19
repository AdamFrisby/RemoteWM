// Diffs successive remote window snapshots into Added/Changed/Removed events with stable local ids.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include "remotewm/seamless/types.h"

namespace remotewm::seamless {

enum class SurfaceRole {
    TopLevel,      // gets its own local window with host-coloured frame
    ChildSurface,  // menu/popup/tooltip: drawn attached to `attachedTo`, no own frame, no taskbar entry
    Ignored,       // dock, desktop, unmapped, ... : never shown
};

struct TrackerOptions {
    bool ignoreDocks = true;
    bool ignoreDesktop = true;
    bool ignoreTooltips = true;  // false: tooltips become child surfaces
    bool ignoreNotifications = true;
    bool keepMinimised = true;     // minimised top-levels stay tracked (local window is minimised too)
    std::int32_t minSize = 1;      // windows smaller than this in either dimension are ignored
    std::size_t maxTracked = 512;  // extra windows are ignored (bottom-most first kept)
};

// Stable controller-side id: constant for the life of one remote window; a reused remote id after
// removal gets a NEW local id, so a local window is never silently re-bound to a different remote window.
using LocalSurfaceId = std::uint64_t;

enum ChangeBits : std::uint32_t {
    kChangedGeometry = 1u << 0,
    kChangedTitle = 1u << 1,
    kChangedState = 1u << 2,
    kChangedStacking = 1u << 3,
    kChangedParent = 1u << 4,  // parent / attachedTo
    kChangedOther = 1u << 5,   // appId, pid, type, frame extents
    kChangedRole = 1u << 6,
    kChangedMeta =
        1u << 7,  // v3: class/instance, role, transient-for, size hints, icon serial, desktop file, app audio
    kChangedFocusClient = 1u << 8,  // v3: RemoteWindow::focusClient
};

struct TrackedWindow {
    LocalSurfaceId localId = 0;
    SurfaceRole role = SurfaceRole::TopLevel;
    RemoteWindowId attachedTo = 0;  // for ChildSurface: remote id of the top-level it belongs to (0 = none)
    RemoteWindow window;
};

// Where a child surface (menu / popup) sits relative to the client area of the window it is attached to.
// Local child windows are positioned with this offset from their parent's content origin.
inline Point childSurfaceOffset(const TrackedWindow& child, const TrackedWindow& parent) noexcept {
    return Point{child.window.rect.x - parent.window.rect.x, child.window.rect.y - parent.window.rect.y};
}

struct WindowEvent {
    enum class Kind { Added, Changed, Removed } kind = Kind::Added;
    std::uint32_t changed = 0;  // ChangeBits, for Changed
    TrackedWindow tracked;      // new state (last known state for Removed)
    bool fromSnapshot = false;  // already present when this agent connection was enumerated
};

class WindowTracker {
public:
    explicit WindowTracker(SessionId session = {}, EndpointId endpoint = {}, TrackerOptions options = {});

    // Role a window would get given the option set (attachment is resolved in apply()).
    SurfaceRole classify(const RemoteWindow&) const noexcept;

    // Full replacement. Events are ordered: Removed, then Added (bottom-most first), then Changed.
    std::vector<WindowEvent> applySnapshot(const DesktopSnapshot& snapshot);
    // Incremental updates (window_added / window_changed are both upserts; window_removed).
    std::vector<WindowEvent> upsert(const RemoteWindow& window);
    std::vector<WindowEvent> remove(RemoteWindowId id);
    // Session ended: everything is removed.
    std::vector<WindowEvent> reset();

    const std::map<RemoteWindowId, TrackedWindow>& windows() const noexcept { return tracked_; }
    const TrackedWindow* find(RemoteWindowId id) const noexcept;
    const TrackedWindow* findLocal(LocalSurfaceId id) const noexcept;
    std::optional<RemoteWindowId> focused() const noexcept;

private:
    std::vector<WindowEvent> rebuild();
    SessionId session_;
    EndpointId endpoint_;
    TrackerOptions options_;
    std::map<RemoteWindowId, RemoteWindow> raw_;  // everything the agent reported (bounded by maxTracked * 2)
    std::map<RemoteWindowId, TrackedWindow> tracked_;
    LocalSurfaceId nextLocal_ = 1;
};

}  // namespace remotewm::seamless
