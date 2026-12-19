// Portable (Linux-testable) window model of the macOS remotewm-host backend: everything between "what CoreGraphics /
// Accessibility / ScreenCaptureKit report" and "what the engine wants" that needs no macOS API.
//
// Coordinate spaces:
//   global points   CoreGraphics global display coordinates (kCGWindowBounds, AXPosition/AXSize, CGEvent
//                   locations): origin at the top-left of the main display, y down, in points (not pixels).
//   desktop pixels  the protocol's remote desktop: origin at the top-left of the union of all displays, scaled by
//                   ONE factor (DesktopMapper::scale, the largest backing scale of the attached displays unless
//                   configured otherwise), so Retina windows are streamed at full resolution. A window on a 1x
//                   display next to a 2x one is captured at 2x (slightly soft); see VERIFY.md.
//
// macOS windows draw their own title bar: the whole window (CGWindow bounds = AX frame) is the "client area" the
// protocol streams, and frame extents are zero. The traffic-light buttons are part of the streamed pixels.
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/seamless/types.h"

namespace remotewm::host::mac {

struct RectD {
    double x = 0, y = 0, w = 0, h = 0;
    bool empty() const noexcept { return w <= 0 || h <= 0; }
    bool operator==(const RectD&) const = default;
};
struct PointD {
    double x = 0, y = 0;
    bool operator==(const PointD&) const = default;
};

class DesktopMapper {
public:
    DesktopMapper() = default;
    // `displays`: the bounds of every active display in global points; `scale` >= 1 (rounded to 1/4 steps).
    DesktopMapper(const std::vector<RectD>& displays, double scale);
    double scale() const noexcept { return scale_; }
    PointD origin() const noexcept { return {originX_, originY_}; }
    seamless::Size desktopSize() const noexcept { return size_; }
    // Global points -> desktop pixels. Edges are rounded independently so adjacent windows stay adjacent.
    seamless::Rect toDesktop(const RectD& global) const noexcept;
    // Desktop pixels -> global points (exact inverse of toDesktop for a rect's corner).
    PointD toGlobal(seamless::Point p) const noexcept;
    PointD toGlobal(double px, double py) const noexcept;
    double toPoints(std::int32_t pixels) const noexcept { return static_cast<double>(pixels) / scale_; }

private:
    double originX_ = 0, originY_ = 0, scale_ = 1;
    seamless::Size size_;
};

// ---- CoreGraphics window list entries -> managed windows / popups ---------------------------------------------
// One kCGWindowList* dictionary, already decoded.
struct CgWindow {
    std::uint32_t number = 0;   // kCGWindowNumber (CGWindowID): the protocol window id
    std::int32_t pid = 0;       // kCGWindowOwnerPID
    std::int32_t layer = 0;     // kCGWindowLayer (0 = normal application windows)
    RectD bounds;               // kCGWindowBounds, global points
    double alpha = 1;           // kCGWindowAlpha
    bool onscreen = false;      // kCGWindowIsOnscreen
    std::string owner;          // kCGWindowOwnerName
    std::string name;           // kCGWindowName (needs Screen Recording permission since 10.15; "" otherwise)
};

enum class WindowClass : std::uint8_t { Skip, Managed, Popup };
struct Classification {
    WindowClass cls = WindowClass::Skip;
    seamless::WindowType type = seamless::WindowType::Normal;
};
// CGWindowLevelKey values (CGWindowLevel.h) the classification uses.
inline constexpr std::int32_t kLevelNormal = 0, kLevelFloating = 3, kLevelModalPanel = 8, kLevelDock = 20,
                              kLevelMainMenu = 24, kLevelStatus = 25, kLevelPopUpMenu = 101, kLevelOverlay = 102,
                              kLevelScreenSaver = 1000;
// `ownPid`: remotewm-host itself (its indicator window is never listed). `ownerHasManaged`: the owner process has a
// managed window (popups of processes without one are left out). `axMatched`: nullopt when Accessibility is not
// available; false when it is and no AX window of the owner matched this CG window: a window above the normal
// layer without an AX counterpart (tooltips, drag images, overlays) is a popup, not a managed window.
Classification classify(const CgWindow& w, std::int32_t ownPid, bool ownerHasManaged, std::optional<bool> axMatched = std::nullopt);
// Processes whose windows are system UI, never application windows.
bool systemOwner(const std::string& ownerName);

// ---- Accessibility windows <-> CoreGraphics windows ---------------------------------------------------------
// There is no PUBLIC API mapping an AXUIElementRef to its CGWindowID (_AXUIElementGetWindow is private, design
// §31.5 forbids it). Windows of one process are matched by frame and title instead.
struct AxWindowInfo {
    RectD frame;           // AXPosition + AXSize, global points
    std::string title;     // AXTitle
    bool minimised = false;
    bool standard = false;  // non-modal AXStandardWindow
};
// For each AX window of a process (same order as `ax`), the index into `cg` (windows of the same process) it was
// matched to, or nullopt. Greedy and one-to-one: frame within 1 pt AND equal title, then frame alone, then title
// alone (minimised windows keep their last frame in both APIs, but be safe).
std::vector<std::optional<std::size_t>> matchAxToCg(const std::vector<AxWindowInfo>& ax, const std::vector<CgWindow>& cg);

// Per-process CG indices of auxiliary surfaces. Keep every window if AX geometry is incomplete.
std::vector<std::size_t> auxiliaryWindows(const std::vector<CgWindow>& cg, const std::vector<AxWindowInfo>& ax,
                                          const std::vector<std::optional<std::size_t>>& matches, bool complete);

// Only a verified AX hit may pass through a known shell overlay. Unmatched popup
// surfaces can still receive direct clicks when their own CG window is topmost.
enum class AxHit { Exact, Unverified, DirectPopup };
bool clickTargetsWindow(const std::vector<CgWindow>& frontToBack, PointD global, std::uint64_t id,
                        std::int32_t pid, RectD expected, AxHit hit,
                        const std::function<bool(const CgWindow&)>& isShellOverlay);

// True when `rect` fills the work area (macOS has no maximised state; a "zoomed" window fills the visible frame).
bool fillsWorkArea(const seamless::Rect& rect, const seamless::Rect& workArea, std::int32_t tolerance);

// ---- ScreenCaptureKit frames -------------------------------------------------------------------------------
// Unit of SCStreamFrameInfoContentRect / SCStreamFrameInfoDirtyRects. Apple's reference does not state it; the
// WWDC22 "Take ScreenCaptureKit to the next level" sample treats the content rect as POINTS (pixels = rect *
// SCStreamFrameInfoScaleFactor). The stream is configured with the window's aspect ratio, so the content always
// spans the surface in at least one axis: the multiplier (1 or scaleFactor) under which it does is the right one.
double frameInfoMultiplier(const RectD& contentRect, double scaleFactor, std::int32_t surfaceW, std::int32_t surfaceH);
RectD scaled(const RectD& r, double k);
// The part of a captured surface that holds the window (SCStreamFrameInfoContentRect, surface pixels) rounded to
// whole pixels inside the surface; empty when nothing usable.
seamless::Rect contentPixels(const RectD& contentRect, std::int32_t surfaceW, std::int32_t surfaceH);
// SCStreamFrameInfoDirtyRects (surface pixels) -> damage in the coordinates of the cropped `content` rect:
// clipped, rounded outward, at most `maxRects` (beyond that: one bounding box).
std::vector<seamless::Rect> mapDirtyRects(const std::vector<RectD>& dirty, const seamless::Rect& content, std::size_t maxRects = 64);
// Union of two damage lists (accumulated between captures), capped like mapDirtyRects.
void accumulateDamage(std::vector<seamless::Rect>& into, const std::vector<seamless::Rect>& more, std::size_t maxRects = 64);
// Copies `crop` out of a 32-bit BGRA surface with `bytesPerRow` padding into a tightly packed buffer.
// False (and nothing written) when the crop is not inside the surface or the stride is too small.
bool copyBgra(const std::uint8_t* base, std::size_t bytesPerRow, std::int32_t surfaceW, std::int32_t surfaceH,
              const seamless::Rect& crop, std::vector<std::uint8_t>& out);

// 32-bit FNV-1a, never 0 (serials, ids).
std::uint32_t fnv1a(std::string_view data, std::uint32_t seed = 2166136261u);

}  // namespace remotewm::host::mac
