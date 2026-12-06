// Placement history matching (ADR 0010 decision 5). History is local to this client and keyed by
// (endpoint, app key, role/title key, ordinal) plus the display-topology fingerprint. When a window appears the
// best match is applied: the exact topology first, then the nearest topology scaled proportionally, then a
// cascade position. A stored SIZE is shared state: it is only sent to the endpoint when this client is the only
// one attached or the user asks ("Apply my layout").
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/desktop/geometry.h"
#include "remotewm/desktop/snap.h"

namespace remotewm::desktop {

struct Placement {
    std::string id;
    std::string endpointId, appKey, titleKey;
    int ordinal = 0;       // n-th window of the same app on the same endpoint
    std::string topology;  // topologyFingerprint() of the displays it was stored for
    int displayId = 0;
    Point pos;  // frame top-left
    Size size;  // content size (what the endpoint is asked for)
    int desktop = 0;
    SnapSlot snap = SnapSlot::None;
    bool minimised = false, maximised = false;
    std::int64_t lastUsedMs = 0;
};

struct WindowKey {
    std::string endpointId, appKey, titleKey;
    int ordinal = 0;
};

// Self-describing fingerprint, e.g. "2560x1440+0+0;1920x1080+2560+0" (displays ordered by position). It can be
// parsed back, which is what makes "nearest topology, scaled" possible without storing topologies separately.
std::string topologyFingerprint(const std::vector<Display>& displays);
std::optional<std::vector<Display>> parseTopologyFingerprint(std::string_view fingerprint);  // ids = order
// 0 for identical arrangements; grows with differing display counts, sizes and positions.
double topologyDistance(const std::vector<Display>& a, const std::vector<Display>& b);

// App key: stable identity of an application on an endpoint (desktop file stem, else WM class, else instance,
// else the app name), lower-cased.
std::string makeAppKey(std::string_view desktopFile, std::string_view wmClass, std::string_view instance,
                       std::string_view appName);
// Title key: the window role when there is one; otherwise the trailing " - Application" part of the title
// (documents change, the application suffix does not); lower-cased, bounded.
std::string makeTitleKey(std::string_view role, std::string_view title);
// Lowest ordinal not in `used`.
int nextOrdinal(const std::vector<int>& used);

bool mayApplyStoredSize(bool onlyClientAttached, bool explicitRequest) noexcept;
// Cascade slot `index` inside a work area for a frame of the given outer size.
Point cascadePosition(const Rect& workArea, Size outer, int index, int step = 32) noexcept;

struct PlacementContext {
    std::vector<Display> displays;  // current topology (with struts)
    FrameMetrics metrics;
    int desktopCount = 1;
    int currentDesktop = 0;
    Size currentSize;            // the window's shared size right now
    bool onlyClient = true;      // no other client is attached to the endpoint
    bool explicitApply = false;  // "Apply my layout"
    int cascadeIndex = 0;        // how many windows were cascaded before this one
};

struct PlacementDecision {
    enum class Source : std::uint8_t { Exact, Scaled, Cascade };
    Source source = Source::Cascade;
    std::string placementId;  // matched history row ("" for cascade)
    Point pos;
    int display = 0;
    int desktop = 0;
    SnapSlot snap = SnapSlot::None;
    bool minimised = false, maximised = false;
    Size storedSize;                  // size history wants (scaled for a different topology)
    std::optional<Size> requestSize;  // set when that size may be sent to the endpoint and differs from the current
    bool sizeWithheld = false;        // history wants another size but another client is attached
};

PlacementDecision decidePlacement(const std::vector<Placement>& history, const WindowKey& key,
                                  const PlacementContext& ctx);

// Where a transient (a dialog of `parentFrame`'s window) opens: centred over its parent, then moved so that the
// whole frame lies inside the work area of the display that shows most of the parent (Linux VM finding 2: Mousepad's
// "Save As", larger than room was left of its parent, opened at x = -108). A frame larger than the work area is
// pinned to the work area's top-left corner (its title bar stays reachable). Returns the frame's top-left.
Point placeTransient(const Rect& parentFrame, Size outer, const std::vector<Display>& displays) noexcept;

}  // namespace remotewm::desktop
