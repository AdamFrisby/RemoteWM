// Fit modes and item<->remote coordinate transform (design §11.8, §11.9, §13.2).
// Thin adapter over remotewm::layout (computeFit / tileToRemote), which owns the canonical implementation; this adds
// the source-crop offset used by seamless windows.
#pragma once
#include <optional>

#include "remotewm/layout/transform.h"

namespace remotewm::render {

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
    RectD dest;                                // where pixels land, in item coordinates (always inside the item)
    RectD src;                                 // which remote pixels are shown, in remote framebuffer coordinates
    remotewm::layout::ContentMapping mapping;  // relative to the source crop's top-left
    double originX = 0, originY = 0;           // top-left of the source crop in remote framebuffer pixels
};

// source: region of the remote framebuffer to present (whole surface or a seamless-window crop).
// devicePixelRatio: OneToOne maps one remote pixel to one device pixel.
// pan (0..1): which part of the overflow is shown when the content is larger than the item (Cover / OneToOne).
FitResult computeFit(const RectD& source, double itemW, double itemH, FitMode mode, double devicePixelRatio = 1.0,
                     PointD pan = {0.5, 0.5});

// Item point -> remote framebuffer pixel. nullopt when outside the presented image (letterbox) unless
// clampToEdge is set, in which case the nearest edge pixel is returned (used while a button is held).
std::optional<PointD> itemToRemote(const FitResult& fit, double ix, double iy, bool clampToEdge = false);
PointD remoteToItem(const FitResult& fit, double rx, double ry);

}  // namespace remotewm::render
