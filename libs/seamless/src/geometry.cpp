#include "remotewm/seamless/geometry.h"

#include <algorithm>
#include <cmath>

namespace remotewm::seamless {

namespace {
std::int32_t sat(double v) {
    if (!(v == v))
        return 0;
    return static_cast<std::int32_t>(std::clamp(v, -16777216.0, 16777216.0));
}
}  // namespace

std::optional<Point> CarveMapping::localToRemote(PointF local) const noexcept {
    if (!valid() || !std::isfinite(local.x) || !std::isfinite(local.y))
        return std::nullopt;
    const SizeF size = localSize();
    if (local.x < 0 || local.y < 0 || local.x >= size.w || local.y >= size.h)
        return std::nullopt;
    return localToRemoteClamped(local);
}

std::optional<Point> CarveMapping::localToRemoteClamped(PointF local) const noexcept {
    if (!valid() || !std::isfinite(local.x) || !std::isfinite(local.y))
        return std::nullopt;
    const double rx = std::floor(local.x / scale), ry = std::floor(local.y / scale);
    const std::int32_t px = std::clamp(sat(rx), 0, source.w - 1), py = std::clamp(sat(ry), 0, source.h - 1);
    return Point{source.x + px, source.y + py};
}

PointF CarveMapping::remoteToLocal(Point remote) const noexcept {
    return {(static_cast<double>(remote.x) - source.x) * scale, (static_cast<double>(remote.y) - source.y) * scale};
}

std::optional<CarveMapping> carveFor(const RemoteWindow& window, std::int32_t desktopWidth, std::int32_t desktopHeight,
                                     bool includeRemoteFrame, double scale) noexcept {
    if (!(scale > 0.0) || !std::isfinite(scale) || desktopWidth <= 0 || desktopHeight <= 0)
        return std::nullopt;
    const Rect r =
        intersect(includeRemoteFrame ? window.frameRect() : window.rect, Rect{0, 0, desktopWidth, desktopHeight});
    if (r.empty())
        return std::nullopt;
    return CarveMapping{r, scale};
}

Rect localDeltaToRemoteRect(const Rect& remoteRect, double scale, double dx, double dy, double dw, double dh) noexcept {
    if (!(scale > 0.0) || !std::isfinite(scale))
        return remoteRect;
    Rect out;
    out.x = sat(remoteRect.x + std::round(dx / scale));
    out.y = sat(remoteRect.y + std::round(dy / scale));
    out.w = std::clamp(sat(remoteRect.w + std::round(dw / scale)), 1, 32767);
    out.h = std::clamp(sat(remoteRect.h + std::round(dh / scale)), 1, 32767);
    return out;
}

}  // namespace remotewm::seamless
