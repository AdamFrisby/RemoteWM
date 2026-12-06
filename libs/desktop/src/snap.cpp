#include "remotewm/desktop/snap.h"

#include <array>
#include <cmath>

namespace remotewm::desktop {

namespace {
struct SlotName {
    SnapSlot slot;
    const char* name;
};
constexpr std::array<SlotName, 15> kNames{{{SnapSlot::None, "none"},
                                           {SnapSlot::Left, "left"},
                                           {SnapSlot::Right, "right"},
                                           {SnapSlot::Top, "top"},
                                           {SnapSlot::Bottom, "bottom"},
                                           {SnapSlot::TopLeft, "top-left"},
                                           {SnapSlot::TopRight, "top-right"},
                                           {SnapSlot::BottomLeft, "bottom-left"},
                                           {SnapSlot::BottomRight, "bottom-right"},
                                           {SnapSlot::ThirdLeft, "third-left"},
                                           {SnapSlot::ThirdCentre, "third-centre"},
                                           {SnapSlot::ThirdRight, "third-right"},
                                           {SnapSlot::TwoThirdsLeft, "two-thirds-left"},
                                           {SnapSlot::TwoThirdsRight, "two-thirds-right"},
                                           {SnapSlot::Maximised, "maximised"}}};
}  // namespace

const char* toString(SnapSlot slot) noexcept {
    for (const SlotName& n : kNames)
        if (n.slot == slot)
            return n.name;
    return "none";
}

SnapSlot snapSlotFromString(std::string_view name) noexcept {
    for (const SlotName& n : kNames)
        if (name == n.name)
            return n.slot;
    return SnapSlot::None;
}

Size applySizeHints(Size wanted, const SizeHints& hints) noexcept {
    // Mirrors remotewm::seamless::constrainSize (what the agent applies), so the frame predicts the size it will get.
    const auto axis = [](int v, int mn, int mx, int inc, int base) {
        mn = std::max(mn, 1);
        v = std::max(v, mn);
        if (mx >= mn)
            v = std::min(v, mx);
        if (inc > 1) {
            if (base <= 0)
                base = mn;  // ICCCM: the minimum size stands in for a missing base size
            if (v >= base) {
                int r = base + (v - base) / inc * inc;
                if (r < mn && (mx < mn || r <= mx - inc))
                    r += inc;
                v = std::max(r, 1);
            }
        }
        return v;
    };
    return {axis(wanted.w, hints.min.w, hints.max.w, hints.inc.w, hints.base.w),
            axis(wanted.h, hints.min.h, hints.max.h, hints.inc.h, hints.base.h)};
}

Rect Display::workArea() const noexcept {
    const int l = std::max(0, strutLeft), t = std::max(0, strutTop), r = std::max(0, strutRight),
              b = std::max(0, strutBottom);
    Rect a{geometry.x + l, geometry.y + t, geometry.w - l - r, geometry.h - t - b};
    if (a.w < 1 || a.h < 1)
        return geometry;  // struts larger than the display are ignored
    return a;
}

Rect snapRect(SnapSlot slot, const Rect& a) noexcept {
    const int hw = a.w / 2, hh = a.h / 2;        // left / top halves; the right / bottom ones take the remainder
    const int t1 = a.w / 3, t2 = a.w - a.w / 3;  // x offsets of the thirds' boundaries
    switch (slot) {
        case SnapSlot::None:
        case SnapSlot::Maximised:
            return a;
        case SnapSlot::Left:
            return {a.x, a.y, hw, a.h};
        case SnapSlot::Right:
            return {a.x + hw, a.y, a.w - hw, a.h};
        case SnapSlot::Top:
            return {a.x, a.y, a.w, hh};
        case SnapSlot::Bottom:
            return {a.x, a.y + hh, a.w, a.h - hh};
        case SnapSlot::TopLeft:
            return {a.x, a.y, hw, hh};
        case SnapSlot::TopRight:
            return {a.x + hw, a.y, a.w - hw, hh};
        case SnapSlot::BottomLeft:
            return {a.x, a.y + hh, hw, a.h - hh};
        case SnapSlot::BottomRight:
            return {a.x + hw, a.y + hh, a.w - hw, a.h - hh};
        case SnapSlot::ThirdLeft:
            return {a.x, a.y, t1, a.h};
        case SnapSlot::ThirdCentre:
            return {a.x + t1, a.y, t2 - t1, a.h};
        case SnapSlot::ThirdRight:
            return {a.x + t2, a.y, a.w - t2, a.h};
        case SnapSlot::TwoThirdsLeft:
            return {a.x, a.y, t2, a.h};
        case SnapSlot::TwoThirdsRight:
            return {a.x + t1, a.y, a.w - t1, a.h};
    }
    return a;
}

bool isUltrawide(const Rect& a) noexcept {
    return a.h > 0 && static_cast<double>(a.w) / a.h >= 2.1;
}

std::optional<EdgeSnap> detectEdgeSnap(Point p, const std::vector<Display>& displays, int threshold,
                                       int corner) noexcept {
    const Display* d = nullptr;
    for (const Display& c : displays)
        if (c.geometry.contains(p))
            d = &c;
    if (!d)
        return std::nullopt;
    const Rect g = d->geometry;
    // An edge is "outer" at the pointer when no other display continues just beyond it.
    auto outer = [&](Point beyond) {
        for (const Display& c : displays)
            if (&c != d && c.geometry.contains(beyond))
                return false;
        return true;
    };
    const bool left = p.x < g.x + threshold && outer({g.x - 1, p.y});
    const bool right = p.x >= g.right() - threshold && outer({g.right(), p.y});
    const bool top = p.y < g.y + threshold && outer({p.x, g.y - 1});
    const bool bottom = p.y >= g.bottom() - threshold && outer({p.x, g.bottom()});
    const bool nearTop = p.y < g.y + corner, nearBottom = p.y >= g.bottom() - corner;
    const bool nearLeft = p.x < g.x + corner, nearRight = p.x >= g.right() - corner;
    SnapSlot slot = SnapSlot::None;
    if ((left && nearTop) || (top && nearLeft && outer({g.x - 1, p.y})))
        slot = SnapSlot::TopLeft;
    else if ((right && nearTop) || (top && nearRight && outer({g.right(), p.y})))
        slot = SnapSlot::TopRight;
    else if ((left && nearBottom) || (bottom && nearLeft && outer({g.x - 1, p.y})))
        slot = SnapSlot::BottomLeft;
    else if ((right && nearBottom) || (bottom && nearRight && outer({g.right(), p.y})))
        slot = SnapSlot::BottomRight;
    else if (top)
        slot = SnapSlot::Maximised;
    else if (left)
        slot = SnapSlot::Left;
    else if (right)
        slot = SnapSlot::Right;
    if (slot == SnapSlot::None)
        return std::nullopt;
    return EdgeSnap{slot, snapRect(slot, d->workArea()), d->id};
}

KeySnap keyboardSnap(SnapSlot current, bool maximised, SnapKey key, bool ultrawide) noexcept {
    using A = KeySnap::Action;
    using S = SnapSlot;
    const auto snap = [](S s) { return KeySnap{A::Snap, s}; };
    const KeySnap none{}, restore{A::Restore, S::None}, maximise{A::Maximise, S::None}, minimise{A::Minimise, S::None};
    if (maximised) {
        switch (key) {
            case SnapKey::Left:
                return snap(S::Left);
            case SnapKey::Right:
                return snap(S::Right);
            case SnapKey::Down:
                return restore;
            case SnapKey::Up:
                return none;
        }
    }
    const bool l = key == SnapKey::Left, r = key == SnapKey::Right, u = key == SnapKey::Up;
    switch (current) {
        case S::None:
        case S::Maximised:
            return l ? snap(S::Left) : r ? snap(S::Right) : u ? maximise : minimise;
        case S::Left:
            return l   ? (ultrawide ? snap(S::ThirdLeft) : none)
                   : r ? restore
                   : u ? snap(S::TopLeft)
                       : snap(S::BottomLeft);
        case S::Right:
            return r   ? (ultrawide ? snap(S::ThirdRight) : none)
                   : l ? restore
                   : u ? snap(S::TopRight)
                       : snap(S::BottomRight);
        case S::ThirdLeft:
            return l ? snap(S::TwoThirdsLeft) : r ? snap(S::ThirdCentre) : u ? maximise : restore;
        case S::ThirdRight:
            return r ? snap(S::TwoThirdsRight) : l ? snap(S::ThirdCentre) : u ? maximise : restore;
        case S::ThirdCentre:
            return l ? snap(S::ThirdLeft) : r ? snap(S::ThirdRight) : u ? maximise : restore;
        case S::TwoThirdsLeft:
            return l ? snap(S::Left) : r ? restore : u ? maximise : restore;
        case S::TwoThirdsRight:
            return r ? snap(S::Right) : l ? restore : u ? maximise : restore;
        case S::TopLeft:
            return l ? none : r ? snap(S::TopRight) : u ? maximise : snap(S::Left);
        case S::TopRight:
            return r ? none : l ? snap(S::TopLeft) : u ? maximise : snap(S::Right);
        case S::BottomLeft:
            return l ? none : r ? snap(S::BottomRight) : u ? snap(S::Left) : minimise;
        case S::BottomRight:
            return r ? none : l ? snap(S::BottomLeft) : u ? snap(S::Right) : minimise;
        case S::Top:
            return l ? snap(S::TopLeft) : r ? snap(S::TopRight) : u ? maximise : restore;
        case S::Bottom:
            return l ? snap(S::BottomLeft) : r ? snap(S::BottomRight) : u ? restore : minimise;
    }
    return none;
}

Presentation fitContent(Size remote, const Rect& area, bool centred) noexcept {
    Presentation p;
    if (remote.empty() || area.empty()) {
        p.dest = {area.x, area.y, 0, 0};
        p.letterboxed = !area.empty();
        return p;
    }
    const double s = std::min({1.0, static_cast<double>(area.w) / remote.w, static_cast<double>(area.h) / remote.h});
    const int w = std::clamp(static_cast<int>(std::lround(remote.w * s)), 1, area.w);
    const int h = std::clamp(static_cast<int>(std::lround(remote.h * s)), 1, area.h);
    p.scale = s;
    p.dest = centred ? Rect{area.x + (area.w - w) / 2, area.y + (area.h - h) / 2, w, h} : Rect{area.x, area.y, w, h};
    p.letterboxed = w < area.w || h < area.h;
    return p;
}

Rect resizeFrame(const Rect& start, unsigned edges, int dx, int dy, const SizeHints& hints,
                 const FrameMetrics& m) noexcept {
    Size content = m.content(start.size());
    if (edges & EdgeLeft)
        content.w -= dx;
    else if (edges & EdgeRight)
        content.w += dx;
    if (edges & EdgeTop)
        content.h -= dy;
    else if (edges & EdgeBottom)
        content.h += dy;
    const Size outer = m.outer(applySizeHints(content, hints));
    Rect r{start.x, start.y, outer.w, outer.h};
    if (edges & EdgeLeft)
        r.x = start.right() - outer.w;
    if (edges & EdgeTop)
        r.y = start.bottom() - outer.h;
    return r;
}

}  // namespace remotewm::desktop
