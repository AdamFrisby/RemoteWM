#include "remotewm/frame/dirty_rects.h"

#include <algorithm>
#include <limits>

namespace remotewm::frame {

Rect clampRect(Rect r, std::uint32_t bw, std::uint32_t bh) noexcept {
    if (r.empty() || r.x >= bw || r.y >= bh)
        return Rect{};
    const std::uint64_t x2 = std::min<std::uint64_t>(std::uint64_t{r.x} + r.width, bw);
    const std::uint64_t y2 = std::min<std::uint64_t>(std::uint64_t{r.y} + r.height, bh);
    return Rect{r.x, r.y, static_cast<std::uint32_t>(x2 - r.x), static_cast<std::uint32_t>(y2 - r.y)};
}

Rect unionRect(Rect a, Rect b) noexcept {
    if (a.empty())
        return b.empty() ? Rect{} : b;
    if (b.empty())
        return a;
    const std::uint64_t maxv = std::numeric_limits<std::uint32_t>::max();
    const std::uint32_t x1 = std::min(a.x, b.x);
    const std::uint32_t y1 = std::min(a.y, b.y);
    const std::uint64_t x2 = std::min(std::max(std::uint64_t{a.x} + a.width, std::uint64_t{b.x} + b.width), maxv);
    const std::uint64_t y2 = std::min(std::max(std::uint64_t{a.y} + a.height, std::uint64_t{b.y} + b.height), maxv);
    return Rect{x1, y1, static_cast<std::uint32_t>(x2 - x1), static_cast<std::uint32_t>(y2 - y1)};
}

void coalesceRects(std::vector<Rect>& rects, std::size_t maxCount) {
    if (maxCount == 0)
        maxCount = 1;
    std::erase_if(rects, [](const Rect& r) { return r.empty(); });
    if (rects.empty())
        return;

    // Bound the quadratic work below for pathological inputs.
    constexpr std::size_t kWorkCap = 256;
    if (rects.size() > kWorkCap) {
        Rect all{};
        for (const Rect& r : rects)
            all = unionRect(all, r);
        rects.assign(1, all);
        return;
    }

    // Lossless merges.
    bool merged = true;
    while (merged && rects.size() > 1) {
        merged = false;
        for (std::size_t i = 0; i < rects.size() && !merged; ++i) {
            for (std::size_t j = i + 1; j < rects.size(); ++j) {
                const Rect u = unionRect(rects[i], rects[j]);
                if (u.area() <= rects[i].area() + rects[j].area()) {
                    rects[i] = u;
                    rects.erase(rects.begin() + static_cast<std::ptrdiff_t>(j));
                    merged = true;
                    break;
                }
            }
        }
    }

    // Lossy merges until under the cap: cheapest pair first.
    while (rects.size() > maxCount) {
        std::size_t bi = 0, bj = 1;
        std::uint64_t bestWaste = std::numeric_limits<std::uint64_t>::max();
        for (std::size_t i = 0; i < rects.size(); ++i) {
            for (std::size_t j = i + 1; j < rects.size(); ++j) {
                const std::uint64_t ua = unionRect(rects[i], rects[j]).area();
                const std::uint64_t sum = rects[i].area() + rects[j].area();
                const std::uint64_t waste = ua > sum ? ua - sum : 0;
                if (waste < bestWaste) {
                    bestWaste = waste;
                    bi = i;
                    bj = j;
                }
            }
        }
        rects[bi] = unionRect(rects[bi], rects[bj]);
        rects.erase(rects.begin() + static_cast<std::ptrdiff_t>(bj));
    }
}

Damage normalizeDamage(std::span<const Rect> rects, bool full, std::uint32_t bw, std::uint32_t bh,
                       std::size_t maxCount) {
    if (full)
        return Damage::fullFrame();
    Damage d;
    d.rects.reserve(std::min<std::size_t>(rects.size(), 257));
    for (const Rect& r : rects) {
        const Rect c = clampRect(r, bw, bh);
        if (!c.empty())
            d.rects.push_back(c);
    }
    coalesceRects(d.rects, maxCount);
    if (d.rects.size() == 1 && d.rects[0] == Rect{0, 0, bw, bh})
        return Damage::fullFrame();
    return d;
}

void mergeDamage(Damage& a, const Damage& b, std::size_t maxCount) {
    if (a.full)
        return;
    if (b.full) {
        a = Damage::fullFrame();
        return;
    }
    a.rects.insert(a.rects.end(), b.rects.begin(), b.rects.end());
    coalesceRects(a.rects, maxCount);
}

UploadPlan planUpload(std::span<const Rect> rects, bool full, std::uint32_t width, std::uint32_t height,
                      const UploadPolicy& policy) {
    UploadPlan plan;
    if (width == 0 || height == 0)
        return plan;
    Damage d = normalizeDamage(rects, full, width, height, std::max<std::size_t>(policy.maxRects, 1));
    if (d.full) {
        plan.full = true;
        return plan;
    }
    std::uint64_t damaged = 0;
    for (const Rect& r : d.rects)
        damaged += r.area();  // post-coalesce; overlap only over-estimates
    const double total = static_cast<double>(std::uint64_t{width} * height);
    if (static_cast<double>(damaged) > policy.fullUploadAreaFraction * total) {
        plan.full = true;
        return plan;
    }
    plan.rects = std::move(d.rects);
    return plan;
}

}  // namespace remotewm::frame
