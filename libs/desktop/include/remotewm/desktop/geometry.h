// Integer geometry for desktop mode (ADR 0010). Coordinates are logical pixels of the controller's desktop: one
// space spanning every local display, x to the right, y down.
#pragma once
#include <algorithm>

namespace remotewm::desktop {

struct Point {
    int x = 0, y = 0;
    friend bool operator==(const Point&, const Point&) = default;
};

struct Size {
    int w = 0, h = 0;
    bool empty() const { return w <= 0 || h <= 0; }
    friend bool operator==(const Size&, const Size&) = default;
};

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    int right() const { return x + w; }   // exclusive
    int bottom() const { return y + h; }  // exclusive
    Point topLeft() const { return {x, y}; }
    Size size() const { return {w, h}; }
    Point centre() const { return {x + w / 2, y + h / 2}; }
    bool empty() const { return w <= 0 || h <= 0; }
    bool contains(Point p) const { return p.x >= x && p.x < right() && p.y >= y && p.y < bottom(); }
    bool intersects(const Rect& o) const {
        return !empty() && !o.empty() && x < o.right() && o.x < right() && y < o.bottom() && o.y < bottom();
    }
    Rect intersected(const Rect& o) const {
        const int l = std::max(x, o.x), t = std::max(y, o.y);
        const int r = std::min(right(), o.right()), b = std::min(bottom(), o.bottom());
        return r > l && b > t ? Rect{l, t, r - l, b - t} : Rect{};
    }
    long long area() const { return empty() ? 0 : static_cast<long long>(w) * h; }
    friend bool operator==(const Rect&, const Rect&) = default;
};

// Local decoration drawn around the remote pixels: a title bar above and a border on the other three sides (and
// above the title bar). A maximised or fullscreen frame has no border; a fullscreen one no title bar either.
struct FrameMetrics {
    int title = 30;
    int border = 2;
    Size outer(Size content) const { return {content.w + 2 * border, content.h + title + 2 * border}; }
    Size content(Size outerSize) const {
        return {std::max(1, outerSize.w - 2 * border), std::max(1, outerSize.h - title - 2 * border)};
    }
};

}  // namespace remotewm::desktop
