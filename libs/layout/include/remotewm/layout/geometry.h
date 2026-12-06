// Typed geometry and coordinate-space value types (design §11.9). Qt-free.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace remotewm::layout {

// --- typed points: no component may infer a space from an unlabelled pair (§11.9) ---
struct PhysicalPixelPoint {
    std::int32_t x = 0;
    std::int32_t y = 0;
};  // display-local physical pixels
struct LocalDipPoint {
    double x = 0;
    double y = 0;
};  // display-local device-independent px
struct WorkspacePoint {
    double x = 0;
    double y = 0;
};  // workspace logical (global DIP)
struct TileLocalPoint {
    double x = 0;
    double y = 0;
};  // DIP relative to tile top-left
struct RemotePixelPoint {
    std::int32_t x = 0;
    std::int32_t y = 0;
};  // remote framebuffer pixels
struct NormalizedPoint {
    double x = 0;
    double y = 0;
};  // 0..1

struct Size {
    double w = 0, h = 0;
    bool operator==(const Size&) const = default;
};
struct PixelSize {
    std::int32_t w = 0, h = 0;
    bool operator==(const PixelSize&) const = default;
};

// Logical rectangle (doubles, DIP / workspace logical coordinates).
struct Rect {
    double x = 0, y = 0, w = 0, h = 0;
    double right() const { return x + w; }
    double bottom() const { return y + h; }
    double cx() const { return x + w / 2; }
    double cy() const { return y + h / 2; }
    double area() const { return w > 0 && h > 0 ? w * h : 0; }
    bool empty() const { return w <= 0 || h <= 0; }
    bool contains(double px, double py) const { return px >= x && py >= y && px < right() && py < bottom(); }
    bool operator==(const Rect&) const = default;
};
struct PixelRect {
    std::int32_t x = 0, y = 0, w = 0, h = 0;
    bool operator==(const PixelRect&) const = default;
};
// Rectangle normalised (0..1) relative to a parent display / display group / zone (§8.9).
struct NormRect {
    double x = 0, y = 0, w = 1, h = 1;
    double right() const { return x + w; }
    double bottom() const { return y + h; }
    double area() const { return w > 0 && h > 0 ? w * h : 0; }
    bool operator==(const NormRect&) const = default;
};

inline Rect intersect(const Rect& a, const Rect& b) {
    const double x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    const double x1 = std::min(a.right(), b.right()), y1 = std::min(a.bottom(), b.bottom());
    return (x1 <= x0 || y1 <= y0) ? Rect{} : Rect{x0, y0, x1 - x0, y1 - y0};
}
inline Rect unite(const Rect& a, const Rect& b) {
    if (a.empty())
        return b;
    if (b.empty())
        return a;
    const double x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
    return Rect{x0, y0, std::max(a.right(), b.right()) - x0, std::max(a.bottom(), b.bottom()) - y0};
}
inline NormRect intersect(const NormRect& a, const NormRect& b) {
    const double x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    const double x1 = std::min(a.right(), b.right()), y1 = std::min(a.bottom(), b.bottom());
    return (x1 <= x0 || y1 <= y0) ? NormRect{0, 0, 0, 0} : NormRect{x0, y0, x1 - x0, y1 - y0};
}
inline Rect resolve(const NormRect& n, const Rect& parent) {
    return Rect{parent.x + n.x * parent.w, parent.y + n.y * parent.h, n.w * parent.w, n.h * parent.h};
}
inline NormRect normalise(const Rect& r, const Rect& parent) {
    if (parent.empty())
        return NormRect{0, 0, 0, 0};
    return NormRect{(r.x - parent.x) / parent.w, (r.y - parent.y) / parent.h, r.w / parent.w, r.h / parent.h};
}
inline bool nearlyEqual(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}
inline bool nearlyEqual(const Rect& a, const Rect& b, double eps = 1e-6) {
    return nearlyEqual(a.x, b.x, eps) && nearlyEqual(a.y, b.y, eps) && nearlyEqual(a.w, b.w, eps) &&
           nearlyEqual(a.h, b.h, eps);
}
inline bool nearlyEqual(const NormRect& a, const NormRect& b, double eps = 1e-6) {
    return nearlyEqual(a.x, b.x, eps) && nearlyEqual(a.y, b.y, eps) && nearlyEqual(a.w, b.w, eps) &&
           nearlyEqual(a.h, b.h, eps);
}
// Rounds edges (not sizes) so adjacent rects stay gap-free in pixels.
inline PixelRect toPixels(const Rect& r, double scale) {
    const auto x0 = static_cast<std::int32_t>(std::lround(r.x * scale));
    const auto y0 = static_cast<std::int32_t>(std::lround(r.y * scale));
    const auto x1 = static_cast<std::int32_t>(std::lround(r.right() * scale));
    const auto y1 = static_cast<std::int32_t>(std::lround(r.bottom() * scale));
    return PixelRect{x0, y0, x1 - x0, y1 - y0};
}

enum class Rotation { R0 = 0, R90 = 90, R180 = 180, R270 = 270 };
enum class Orientation { Landscape, Portrait };
enum class FitMode { Contain, Cover, OneToOne, Stretch, SmartPan };  // §11.8
enum class Axis { Vertical, Horizontal };                            // Vertical = a vertical divider (left|right)
enum class Edge { Left, Right, Top, Bottom };
enum class Direction { Left, Right, Up, Down };

const char* toString(FitMode) noexcept;
const char* toString(Orientation) noexcept;

}  // namespace remotewm::layout
