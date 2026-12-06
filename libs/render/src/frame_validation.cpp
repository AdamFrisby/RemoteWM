#include <algorithm>

#include "remotewm/render/frame_source.h"

namespace remotewm::render {

bool validateFrame(const FrameView& v, std::string* why) {
    auto fail = [&](const char* m) {
        if (why)
            *why = m;
        return false;
    };
    if (!v.data)
        return fail("null data");
    if (v.width == 0 || v.height == 0)
        return fail("empty frame");
    if (v.width > kMaxFrameDimension || v.height > kMaxFrameDimension)
        return fail("dimension exceeds limit");
    if (v.format != PixelFormat::Bgrx8888)
        return fail("unsupported pixel format");
    const std::uint64_t rowBytes = std::uint64_t{v.width} * 4u;
    if (v.stride < rowBytes)
        return fail("stride smaller than row");
    if (v.stride > std::uint64_t{kMaxFrameDimension} * 8u)
        return fail("stride exceeds limit");
    const std::uint64_t needed =
        std::uint64_t{v.stride} * (v.height - 1u) + rowBytes;  // cannot overflow: bounded above
    if (needed > v.size)
        return fail("buffer too small for declared geometry");
    return true;
}

std::optional<DirtyRect> clampDirtyRect(const DirtyRect& r, std::uint32_t width, std::uint32_t height) {
    const std::int64_t W = width, H = height;
    std::int64_t x0 = r.x, y0 = r.y;
    std::int64_t x1 = x0 + std::int64_t{r.w}, y1 = y0 + std::int64_t{r.h};
    if (r.w <= 0 || r.h <= 0)
        return std::nullopt;
    x0 = std::clamp<std::int64_t>(x0, 0, W);
    y0 = std::clamp<std::int64_t>(y0, 0, H);
    x1 = std::clamp<std::int64_t>(x1, 0, W);
    y1 = std::clamp<std::int64_t>(y1, 0, H);
    if (x1 <= x0 || y1 <= y0)
        return std::nullopt;
    return DirtyRect{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0), static_cast<std::int32_t>(x1 - x0),
                     static_cast<std::int32_t>(y1 - y0)};
}

}  // namespace remotewm::render
