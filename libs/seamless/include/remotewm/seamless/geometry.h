// Coordinate mapping for a carved seamless window (ADR 0009; same convention as design §13.2).
#pragma once
#include <optional>

#include "remotewm/seamless/types.h"

namespace remotewm::seamless {

struct PointF {
    double x = 0, y = 0;
};
struct SizeF {
    double w = 0, h = 0;
};

// A local window's content area shows `source` (remote desktop px) scaled by `scale` (local px per remote px).
// Local points are relative to the content area's top-left (the host-coloured frame is outside it).
struct CarveMapping {
    Rect source;         // region of the remote desktop framebuffer being shown (already clipped to the desktop)
    double scale = 1.0;  // > 0

    bool valid() const noexcept { return !source.empty() && scale > 0.0; }
    SizeF localSize() const noexcept { return {source.w * scale, source.h * scale}; }

    // Local content point -> remote desktop pixel. nullopt when the point is outside the content area
    // (never forward input for a point that is not over this window's pixels) or the mapping is invalid.
    std::optional<Point> localToRemote(PointF local) const noexcept;
    // As above but clamps to the nearest edge pixel (for pointer drags that leave the window).
    std::optional<Point> localToRemoteClamped(PointF local) const noexcept;
    // Remote desktop pixel -> local content point (pixel centre is not added; top-left of the pixel).
    PointF remoteToLocal(Point remote) const noexcept;
};

// Region to carve for a window: client rect, optionally including the remote WM frame, clipped to the
// remote desktop. nullopt when nothing of the window is on the desktop.
std::optional<CarveMapping> carveFor(const RemoteWindow& window, std::int32_t desktopWidth, std::int32_t desktopHeight,
                                     bool includeRemoteFrame, double scale = 1.0) noexcept;

// Local content-area rect (local px, relative to the local window's content origin at the moment the
// mapping was made) -> requested remote client rect for a move/resize gesture.
Rect localDeltaToRemoteRect(const Rect& remoteRect, double scale, double localDx, double localDy, double localDw,
                            double localDh) noexcept;

}  // namespace remotewm::seamless
