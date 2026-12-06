#include "remotewm/render/fit.h"

#include <algorithm>
#include <cmath>

namespace remotewm::render {

namespace {
remotewm::layout::FitMode toLayout(FitMode m) {
    switch (m) {
        case FitMode::Cover:
            return remotewm::layout::FitMode::Cover;
        case FitMode::OneToOne:
            return remotewm::layout::FitMode::OneToOne;
        case FitMode::Stretch:
            return remotewm::layout::FitMode::Stretch;
        case FitMode::Contain:
            break;
    }
    return remotewm::layout::FitMode::Contain;
}
}  // namespace

FitResult computeFit(const RectD& source, double itemW, double itemH, FitMode mode, double dpr, PointD pan) {
    FitResult out;
    if (source.empty() || !(itemW > 0) || !(itemH > 0) || !std::isfinite(source.x) || !std::isfinite(source.y) ||
        !std::isfinite(source.w) || !std::isfinite(source.h) || !std::isfinite(itemW) || !std::isfinite(itemH) ||
        source.w > 65536 || source.h > 65536)
        return out;
    if (!(dpr > 0) || !std::isfinite(dpr))
        dpr = 1.0;
    remotewm::layout::FitParams p;
    p.mode = toLayout(mode);
    p.tile = {itemW, itemH};
    p.remote = {std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(source.w))),
                std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(source.h)))};
    p.scale = dpr;
    p.pan = {std::isfinite(pan.x) ? pan.x : 0.5, std::isfinite(pan.y) ? pan.y : 0.5};
    out.mapping = remotewm::layout::computeFit(p);
    if (!out.mapping.valid())
        return out;
    out.originX = source.x;
    out.originY = source.y;
    out.dest = {out.mapping.visible.x, out.mapping.visible.y, out.mapping.visible.w, out.mapping.visible.h};
    out.src = {source.x + out.mapping.source.x, source.y + out.mapping.source.y, out.mapping.source.w,
               out.mapping.source.h};
    out.valid = !out.dest.empty() && !out.src.empty();
    return out;
}

std::optional<PointD> itemToRemote(const FitResult& fit, double ix, double iy, bool clampToEdge) {
    if (!fit.valid)
        return std::nullopt;
    const auto r = remotewm::layout::tileToRemote(fit.mapping, remotewm::layout::TileLocalPoint{ix, iy}, clampToEdge);
    if (!r)
        return std::nullopt;
    return PointD{std::floor(fit.originX) + r->x, std::floor(fit.originY) + r->y};
}

PointD remoteToItem(const FitResult& fit, double rx, double ry) {
    if (!fit.valid)
        return {};
    // Top-left corner of the remote pixel (cursor hotspots are placed by corner, not by pixel centre).
    return {fit.mapping.content.x + (rx - fit.originX) / fit.mapping.remotePerDipX,
            fit.mapping.content.y + (ry - fit.originY) / fit.mapping.remotePerDipY};
}

}  // namespace remotewm::render
