// Fit modes and item<->remote coordinate transform (design §11.8, §11.9, §13.2).
// Interim home; libs/layout will own the canonical implementation and this becomes a thin adapter.
#pragma once
#include <optional>

namespace rws::render {

enum class FitMode { Contain = 0, Cover = 1, OneToOne = 2, Stretch = 3 };

struct RectD {
    double x = 0, y = 0, w = 0, h = 0;
    bool empty() const { return !(w > 0 && h > 0); }
};
struct PointD {
    double x = 0, y = 0;
};

struct FitResult {
    bool valid = false;
    RectD dest;  // where pixels land, in item coordinates (always inside the item)
    RectD src;   // which remote pixels are shown, in remote framebuffer coordinates
};

// source: region of the remote framebuffer to present (whole surface or a seamless-window crop).
// devicePixelRatio: OneToOne maps one remote pixel to one device pixel.
FitResult computeFit(const RectD& source, double itemW, double itemH, FitMode mode, double devicePixelRatio = 1.0);

// Item point -> remote framebuffer pixel. nullopt when outside the presented image (letterbox) unless
// clampToEdge is set, in which case the nearest edge pixel is returned (used while a button is held).
std::optional<PointD> itemToRemote(const FitResult& fit, double ix, double iy, bool clampToEdge = false);
PointD remoteToItem(const FitResult& fit, double rx, double ry);

}  // namespace rws::render
