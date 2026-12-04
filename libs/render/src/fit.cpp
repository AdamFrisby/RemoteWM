#include "rws/render/fit.h"

#include <algorithm>
#include <cmath>

namespace rws::render {

FitResult computeFit(const RectD& source, double itemW, double itemH, FitMode mode, double dpr) {
    FitResult out;
    if (source.empty() || !(itemW > 0) || !(itemH > 0) || !std::isfinite(source.w) || !std::isfinite(source.h) ||
        !std::isfinite(itemW) || !std::isfinite(itemH))
        return out;
    if (!(dpr > 0) || !std::isfinite(dpr)) dpr = 1.0;
    double sx = 1.0, sy = 1.0;
    switch (mode) {
        case FitMode::Contain: sx = sy = std::min(itemW / source.w, itemH / source.h); break;
        case FitMode::Cover: sx = sy = std::max(itemW / source.w, itemH / source.h); break;
        case FitMode::OneToOne: sx = sy = 1.0 / dpr; break;
        case FitMode::Stretch: sx = itemW / source.w; sy = itemH / source.h; break;
    }
    if (!(sx > 0) || !(sy > 0)) return out;
    RectD dest{(itemW - source.w * sx) / 2.0, (itemH - source.h * sy) / 2.0, source.w * sx, source.h * sy};
    RectD src = source;
    if (dest.x < 0) {  // crop horizontally, centred
        src.x += -dest.x / sx;
        src.w = itemW / sx;
        dest.x = 0;
        dest.w = itemW;
    }
    if (dest.y < 0) {
        src.y += -dest.y / sy;
        src.h = itemH / sy;
        dest.y = 0;
        dest.h = itemH;
    }
    out.valid = !dest.empty() && !src.empty();
    out.dest = dest;
    out.src = src;
    return out;
}

std::optional<PointD> itemToRemote(const FitResult& fit, double ix, double iy, bool clampToEdge) {
    if (!fit.valid) return std::nullopt;
    const bool inside = ix >= fit.dest.x && iy >= fit.dest.y && ix < fit.dest.x + fit.dest.w && iy < fit.dest.y + fit.dest.h;
    if (!inside && !clampToEdge) return std::nullopt;
    double u = (ix - fit.dest.x) / fit.dest.w;
    double v = (iy - fit.dest.y) / fit.dest.h;
    PointD p{fit.src.x + u * fit.src.w, fit.src.y + v * fit.src.h};
    // Clamp to the last addressable pixel of the presented region.
    p.x = std::clamp(std::floor(p.x), std::floor(fit.src.x), std::max(std::floor(fit.src.x), std::ceil(fit.src.x + fit.src.w) - 1));
    p.y = std::clamp(std::floor(p.y), std::floor(fit.src.y), std::max(std::floor(fit.src.y), std::ceil(fit.src.y + fit.src.h) - 1));
    return p;
}

PointD remoteToItem(const FitResult& fit, double rx, double ry) {
    if (!fit.valid) return {};
    return {fit.dest.x + (rx - fit.src.x) / fit.src.w * fit.dest.w, fit.dest.y + (ry - fit.src.y) / fit.src.h * fit.dest.h};
}

}  // namespace rws::render
