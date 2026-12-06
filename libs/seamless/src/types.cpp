#include "remotewm/seamless/types.h"

#include <algorithm>
#include <array>
#include <utility>

namespace remotewm::seamless {

Rect intersect(const Rect& a, const Rect& b) noexcept {
    if (a.empty() || b.empty())
        return {};
    const std::int64_t x0 = std::max<std::int64_t>(a.x, b.x), y0 = std::max<std::int64_t>(a.y, b.y);
    const std::int64_t x1 = std::min<std::int64_t>(std::int64_t{a.x} + a.w, std::int64_t{b.x} + b.w);
    const std::int64_t y1 = std::min<std::int64_t>(std::int64_t{a.y} + a.h, std::int64_t{b.y} + b.h);
    if (x1 <= x0 || y1 <= y0)
        return {};
    return Rect{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0), static_cast<std::int32_t>(x1 - x0),
                static_cast<std::int32_t>(y1 - y0)};
}

namespace {
constexpr std::array<std::pair<WindowType, const char*>, 15> kTypes{{
    {WindowType::Normal, "normal"},
    {WindowType::Dialog, "dialog"},
    {WindowType::Utility, "utility"},
    {WindowType::Toolbar, "toolbar"},
    {WindowType::Splash, "splash"},
    {WindowType::Menu, "menu"},
    {WindowType::DropdownMenu, "dropdown_menu"},
    {WindowType::PopupMenu, "popup_menu"},
    {WindowType::Tooltip, "tooltip"},
    {WindowType::Combo, "combo"},
    {WindowType::Notification, "notification"},
    {WindowType::Dnd, "dnd"},
    {WindowType::Dock, "dock"},
    {WindowType::Desktop, "desktop"},
    {WindowType::Unknown, "unknown"},
}};
}

const char* toString(WindowType t) noexcept {
    for (const auto& [k, v] : kTypes)
        if (k == t)
            return v;
    return "unknown";
}

WindowType windowTypeFromString(std::string_view s) noexcept {
    for (const auto& [k, v] : kTypes)
        if (s == v)
            return k;
    return WindowType::Unknown;
}

Rect RemoteWindow::frameRect() const noexcept {
    // Extents are capped by the protocol parser; clamp anyway so hostile values cannot overflow.
    auto c = [](std::int32_t v) { return std::clamp(v, 0, 4096); };
    const std::int64_t x = std::int64_t{rect.x} - c(frame.left), y = std::int64_t{rect.y} - c(frame.top);
    const std::int64_t w = std::int64_t{rect.w} + c(frame.left) + c(frame.right);
    const std::int64_t h = std::int64_t{rect.h} + c(frame.top) + c(frame.bottom);
    auto s = [](std::int64_t v) { return static_cast<std::int32_t>(std::clamp<std::int64_t>(v, -(1 << 24), 1 << 24)); };
    return Rect{s(x), s(y), s(w), s(h)};
}

Size constrainSize(const SizeHints& hints, Size wanted) noexcept {
    auto axis = [](std::int32_t v, std::int32_t mn, std::int32_t mx, std::int32_t inc, std::int32_t base) {
        mn = std::max<std::int32_t>(mn, 1);
        v = std::max(v, mn);
        if (mx >= mn)
            v = std::min(v, mx);
        if (inc > 1) {
            if (base <= 0)
                base = mn;  // ICCCM: the minimum size stands in for a missing base size
            if (v >= base) {
                std::int32_t r = base + ((v - base) / inc) * inc;
                if (r < mn && (mx < mn || r <= mx - inc))
                    r += inc;
                v = std::max(r, 1);
            }
        }
        return v;
    };
    return Size{axis(wanted.w, hints.min.w, hints.max.w, hints.inc.w, hints.base.w),
                axis(wanted.h, hints.min.h, hints.max.h, hints.inc.h, hints.base.h)};
}

void computeOcclusion(std::vector<RemoteWindow>& windows) noexcept {
    auto visible = [](const RemoteWindow& w) { return w.state.mapped && !w.state.minimised; };
    for (auto& w : windows) {
        w.state.occluded = false;
        if (!visible(w))
            continue;
        const Rect mine = w.frameRect();
        for (const auto& o : windows) {
            if (&o == &w || !visible(o) || o.stacking <= w.stacking)
                continue;
            if (!intersect(mine, o.frameRect()).empty()) {
                w.state.occluded = true;
                break;
            }
        }
    }
}

}  // namespace remotewm::seamless
