// KWin's view of the session as the agent's KWin script reports it (ADR 0015 decision 2), and its translation into
// the seamless protocol's window model. Pure (no D-Bus, no Wayland): unit-tested with recorded JSON.
//
// The script sends, on every relevant change, one JSON object (kwin_bridge.cpp, kScript):
//   {"serial":12,"active":"{uuid}","screens":[{"name":"Virtual-1","geometry":[x,y,w,h],"area":[x,y,w,h],"scale":1}],
//    "windows":[{"id":"{uuid}","title":"..","cls":"org.kde.kate","inst":"kate","pid":42,"desktop":"org.kde.kate",
//                "role":"","kind":"normal","frame":[x,y,w,h],"client":[x,y,w,h],"min":[w,h],"max":[w,h],"modal":false,
//                "minimized":false,"maximize":0,"fullscreen":false,"attention":false,"transientFor":"","special":false,
//                "skipTaskbar":false,"hidden":false}, ...]}         windows bottom-to-top (workspace.stackingOrder)
// Geometry is in KWin's LOGICAL compositor coordinates and may be fractional. Everything is untrusted-ish (it comes
// over the session bus, checked to be from org.kde.KWin's owner) and parsed with caps.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/seamless/types.h"

namespace remotewm::kwin {

struct RectF {
    double x = 0, y = 0, w = 0, h = 0;
    bool operator==(const RectF&) const = default;
};

struct KWinWindow {
    std::string id;  // KWin internalId, "{xxxxxxxx-....}"
    std::string title, cls, inst, desktop, role, kind, transientFor;
    std::uint32_t pid = 0;
    RectF frame, client;
    std::int32_t minW = 0, minH = 0, maxW = 0, maxH = 0;
    bool modal = false, minimized = false, fullscreen = false, attention = false, special = false, skipTaskbar = false,
         hidden = false;
    int maximize = 0;  // KWin MaximizeMode: 0 restored, 1 vertical, 2 horizontal, 3 full
    bool popup() const noexcept;
};

struct KWinScreen {
    std::string name;
    RectF geometry, area;
    double scale = 1;
};

struct KWinState {
    std::uint64_t serial = 0;
    std::string active;
    std::vector<KWinScreen> screens;
    std::vector<KWinWindow> windows;  // bottom to top
};

inline constexpr std::size_t kMaxStateBytes = 4u << 20;

Result<KWinState> parseKWinState(std::string_view json);

// Desktop, panel, notification / OSD windows and anything without a size are not published.
bool publishable(const KWinWindow& w) noexcept;

// Protocol window ids for KWin's UUIDs: a hash of the UUID (the same across agent restarts), never reused within a run.
class WindowIds {
public:
    seamless::RemoteWindowId idFor(const std::string& uuid);
    std::optional<seamless::RemoteWindowId> find(const std::string& uuid) const;
    const std::string* uuidOf(seamless::RemoteWindowId id) const;
    // Forget every uuid not in `alive`.
    void retain(const std::vector<std::string>& alive);

private:
    std::map<std::string, seamless::RemoteWindowId> byUuid_;
    std::map<seamless::RemoteWindowId, std::string> byId_;
    std::set<seamless::RemoteWindowId> retired_;
};

// Uniform scale used for the protocol's "desktop pixels" = logical coordinates * scale (the first screen's scale).
double desktopScale(const KWinState& s) noexcept;
seamless::Rect toDesktop(const RectF& r, double scale) noexcept;

// The protocol snapshot (bottom to top, stacking / occlusion / focus_client left to the engine). `iconSerial` and
// `desktopFile` are filled by the caller (they need the app catalogue).
seamless::DesktopSnapshot buildSnapshot(const KWinState& s, WindowIds& ids);
// Usable area of the first screen (desktop pixels).
seamless::Rect workArea(const KWinState& s) noexcept;
const KWinWindow* findWindow(const KWinState& s, std::string_view uuid) noexcept;

}  // namespace remotewm::kwin
