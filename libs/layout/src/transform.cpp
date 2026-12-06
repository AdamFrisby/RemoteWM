#include "remotewm/layout/transform.h"

#include <algorithm>
#include <cmath>

namespace remotewm::layout {

ContentMapping computeFit(const FitParams& p) {
    ContentMapping m;
    m.remote = p.remote;
    if (p.tile.w <= 0 || p.tile.h <= 0 || p.remote.w <= 0 || p.remote.h <= 0 || !(p.scale > 0))
        return m;
    const double rw = p.remote.w, rh = p.remote.h;
    double sx = 1, sy = 1;  // DIP per remote pixel
    switch (p.mode) {
        case FitMode::Contain:
            sx = sy = std::min(p.tile.w / rw, p.tile.h / rh);
            break;
        case FitMode::Cover:
            sx = sy = std::max(p.tile.w / rw, p.tile.h / rh);
            break;
        case FitMode::OneToOne:
        case FitMode::SmartPan:
            sx = sy = 1.0 / p.scale;
            break;  // 1 remote px == 1 physical px
        case FitMode::Stretch:
            sx = p.tile.w / rw;
            sy = p.tile.h / rh;
            break;
    }
    const double cw = rw * sx, ch = rh * sy;
    const double panX = std::clamp(p.pan.x, 0.0, 1.0), panY = std::clamp(p.pan.y, 0.0, 1.0);
    // Smaller than the tile: centre (letterbox). Larger: pan selects the visible part.
    const double x = cw <= p.tile.w ? (p.tile.w - cw) / 2 : (p.tile.w - cw) * panX;
    const double y = ch <= p.tile.h ? (p.tile.h - ch) / 2 : (p.tile.h - ch) * panY;
    m.content = Rect{x, y, cw, ch};
    m.visible = intersect(m.content, Rect{0, 0, p.tile.w, p.tile.h});
    m.remotePerDipX = 1.0 / sx;
    m.remotePerDipY = 1.0 / sy;
    m.source = Rect{(m.visible.x - x) * m.remotePerDipX, (m.visible.y - y) * m.remotePerDipY,
                    m.visible.w * m.remotePerDipX, m.visible.h * m.remotePerDipY};
    return m;
}

NormalizedPoint panForFocus(const FitParams& p, RemotePixelPoint focus) {
    FitParams q = p;
    q.pan = {0.5, 0.5};
    const ContentMapping m = computeFit(q);
    NormalizedPoint pan{0.5, 0.5};
    if (!m.valid())
        return pan;
    const double overX = p.tile.w - m.content.w, overY = p.tile.h - m.content.h;
    if (overX < 0)
        pan.x = std::clamp((p.tile.w / 2 - (focus.x + 0.5) / m.remotePerDipX) / overX, 0.0, 1.0);
    if (overY < 0)
        pan.y = std::clamp((p.tile.h / 2 - (focus.y + 0.5) / m.remotePerDipY) / overY, 0.0, 1.0);
    return pan;
}

std::optional<RemotePixelPoint> tileToRemote(const ContentMapping& m, TileLocalPoint p, bool clampOutside) {
    if (!m.valid())
        return std::nullopt;
    if (!std::isfinite(p.x) || !std::isfinite(p.y))
        return std::nullopt;
    if (!m.visible.contains(p.x, p.y)) {
        if (!clampOutside)
            return std::nullopt;  // letterbox / outside: not on remote (§13.2)
        p.x = std::clamp(p.x, m.visible.x, m.visible.right());
        p.y = std::clamp(p.y, m.visible.y, m.visible.bottom());
    }
    const double rx = std::floor((p.x - m.content.x) * m.remotePerDipX + 1e-9);
    const double ry = std::floor((p.y - m.content.y) * m.remotePerDipY + 1e-9);
    // Clamp to the visible source so a clamped drag never addresses cropped-away pixels beyond the edge pixel.
    const double minX = std::floor(m.source.x + 1e-9), minY = std::floor(m.source.y + 1e-9);
    const double maxX = std::min<double>(m.remote.w - 1, std::ceil(m.source.right() - 1e-9) - 1);
    const double maxY = std::min<double>(m.remote.h - 1, std::ceil(m.source.bottom() - 1e-9) - 1);
    return RemotePixelPoint{static_cast<std::int32_t>(std::clamp(rx, std::max(0.0, minX), std::max(0.0, maxX))),
                            static_cast<std::int32_t>(std::clamp(ry, std::max(0.0, minY), std::max(0.0, maxY)))};
}

TileLocalPoint remoteToTile(const ContentMapping& m, RemotePixelPoint r) {
    if (!m.valid())
        return {};
    return TileLocalPoint{m.content.x + (r.x + 0.5) / m.remotePerDipX, m.content.y + (r.y + 0.5) / m.remotePerDipY};
}

LocalDipPoint PointerTransform::physicalToDip(PhysicalPixelPoint p) const {
    // pixel centre, so the round trip through DIP is exact for fractional scales
    return LocalDipPoint{(p.x + 0.5) / displayScale, (p.y + 0.5) / displayScale};
}
PhysicalPixelPoint PointerTransform::dipToPhysical(LocalDipPoint p) const {
    return PhysicalPixelPoint{static_cast<std::int32_t>(std::floor(p.x * displayScale + 1e-9)),
                              static_cast<std::int32_t>(std::floor(p.y * displayScale + 1e-9))};
}
WorkspacePoint PointerTransform::dipToWorkspace(LocalDipPoint p) const {
    return WorkspacePoint{displayLogical.x + p.x, displayLogical.y + p.y};
}
LocalDipPoint PointerTransform::workspaceToDip(WorkspacePoint p) const {
    return LocalDipPoint{p.x - displayLogical.x, p.y - displayLogical.y};
}
TileLocalPoint PointerTransform::workspaceToTile(WorkspacePoint p) const {
    return TileLocalPoint{p.x - tile.x, p.y - tile.y};
}
WorkspacePoint PointerTransform::tileToWorkspace(TileLocalPoint p) const {
    return WorkspacePoint{p.x + tile.x, p.y + tile.y};
}
bool PointerTransform::insideTile(WorkspacePoint p) const {
    return tile.contains(p.x, p.y);
}

std::optional<RemotePixelPoint> PointerTransform::workspaceToRemote(WorkspacePoint p, bool clampOutside) const {
    if (!clampOutside && !insideTile(p))
        return std::nullopt;
    return tileToRemote(mapping, workspaceToTile(p), clampOutside);
}
std::optional<RemotePixelPoint> PointerTransform::physicalToRemote(PhysicalPixelPoint p, bool clampOutside) const {
    return workspaceToRemote(dipToWorkspace(physicalToDip(p)), clampOutside);
}
PhysicalPixelPoint PointerTransform::remoteToPhysical(RemotePixelPoint r) const {
    return dipToPhysical(workspaceToDip(tileToWorkspace(remoteToTile(mapping, r))));
}

}  // namespace remotewm::layout
