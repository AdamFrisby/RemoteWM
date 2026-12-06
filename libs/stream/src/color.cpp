#include "remotewm/stream/color.h"

#include <algorithm>

#include "remotewm/stream/parallel.h"

namespace remotewm::stream {
namespace {

constexpr std::uint32_t kBand = 16;  // rows per parallel task (even)

inline std::uint8_t clamp8(int v) {
    return static_cast<std::uint8_t>(std::clamp(v, 0, 255));
}
inline std::uint8_t lumaOf(int r, int g, int b) {
    return static_cast<std::uint8_t>(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
}

template <typename Fn>
void bands(std::uint32_t h, ParallelFor* pool, Fn&& fn) {
    const std::uint32_t n = (h + kBand - 1) / kBand;
    auto task = [&](std::size_t i) {
        const auto y0 = static_cast<std::uint32_t>(i) * kBand;
        fn(y0, std::min(h, y0 + kBand));
    };
    if (pool)
        pool->run(n, task);
    else
        for (std::size_t i = 0; i < n; ++i)
            task(i);
}

// Shared core: writes luma for rows [y0,y1) and chroma (Cb, Cr) per 2x2 block through `put`.
template <typename PutChroma>
void toYuv420(const std::uint8_t* src, std::uint32_t ss, std::uint32_t w, std::uint32_t y0, std::uint32_t y1,
              std::uint8_t* Y, std::uint32_t ys, PutChroma&& put) {
    for (std::uint32_t row = y0; row < y1; row += 2) {
        const std::uint8_t* s0 = src + std::size_t{row} * ss;
        const std::uint8_t* s1 = s0 + ss;
        std::uint8_t* d0 = Y + std::size_t{row} * ys;
        std::uint8_t* d1 = d0 + ys;
        for (std::uint32_t x = 0; x < w; x += 2) {
            const std::uint8_t* p00 = s0 + x * 4;
            const std::uint8_t* p01 = p00 + 4;
            const std::uint8_t* p10 = s1 + x * 4;
            const std::uint8_t* p11 = p10 + 4;
            d0[x] = lumaOf(p00[2], p00[1], p00[0]);
            d0[x + 1] = lumaOf(p01[2], p01[1], p01[0]);
            d1[x] = lumaOf(p10[2], p10[1], p10[0]);
            d1[x + 1] = lumaOf(p11[2], p11[1], p11[0]);
            const int b = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
            const int g = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
            const int r = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;
            const auto cb = clamp8(((-26 * r - 87 * g + 113 * b + 128) >> 8) + 128);
            const auto cr = clamp8(((113 * r - 103 * g - 10 * b + 128) >> 8) + 128);
            put(row / 2, x / 2, cb, cr);
        }
    }
}

inline void yuvToBgrx(int yy, int cb, int cr, std::uint8_t* d) {
    const int c = 298 * (yy - 16) + 128;
    const int u = cb - 128, v = cr - 128;
    d[0] = clamp8((c + 541 * u) >> 8);
    d[1] = clamp8((c - 55 * u - 136 * v) >> 8);
    d[2] = clamp8((c + 459 * v) >> 8);
    d[3] = 0xFF;
}

template <typename GetChroma>
void fromYuv420(const std::uint8_t* Y, std::uint32_t ys, std::uint32_t w, std::uint32_t y0, std::uint32_t y1,
                std::uint8_t* dst, std::uint32_t ds, GetChroma&& get) {
    for (std::uint32_t row = y0; row < y1; ++row) {
        const std::uint8_t* yl = Y + std::size_t{row} * ys;
        std::uint8_t* d = dst + std::size_t{row} * ds;
        for (std::uint32_t x = 0; x < w; x += 2) {
            int cb, cr;
            get(row / 2, x / 2, cb, cr);
            yuvToBgrx(yl[x], cb, cr, d + x * 4);
            yuvToBgrx(yl[x + 1], cb, cr, d + x * 4 + 4);
        }
    }
}

}  // namespace

void bgrxToNv12(const std::uint8_t* src, std::uint32_t ss, std::uint32_t w, std::uint32_t h, std::uint8_t* y,
                std::uint32_t ys, std::uint8_t* uv, std::uint32_t uvs, ParallelFor* pool) {
    bands(h, pool, [&](std::uint32_t a, std::uint32_t b) {
        toYuv420(src, ss, w, a, b, y, ys, [&](std::uint32_t cy, std::uint32_t cx, std::uint8_t cb, std::uint8_t cr) {
            std::uint8_t* p = uv + std::size_t{cy} * uvs + cx * 2;
            p[0] = cb;
            p[1] = cr;
        });
    });
}

void bgrxToI420(const std::uint8_t* src, std::uint32_t ss, std::uint32_t w, std::uint32_t h, std::uint8_t* y,
                std::uint32_t ys, std::uint8_t* u, std::uint32_t us, std::uint8_t* v, std::uint32_t vs,
                ParallelFor* pool) {
    bands(h, pool, [&](std::uint32_t a, std::uint32_t b) {
        toYuv420(src, ss, w, a, b, y, ys, [&](std::uint32_t cy, std::uint32_t cx, std::uint8_t cb, std::uint8_t cr) {
            u[std::size_t{cy} * us + cx] = cb;
            v[std::size_t{cy} * vs + cx] = cr;
        });
    });
}

void nv12ToBgrx(const std::uint8_t* y, std::uint32_t ys, const std::uint8_t* uv, std::uint32_t uvs, std::uint32_t w,
                std::uint32_t h, std::uint8_t* dst, std::uint32_t ds, ParallelFor* pool) {
    bands(h, pool, [&](std::uint32_t a, std::uint32_t b) {
        fromYuv420(y, ys, w, a, b, dst, ds, [&](std::uint32_t cy, std::uint32_t cx, int& cb, int& cr) {
            const std::uint8_t* p = uv + std::size_t{cy} * uvs + cx * 2;
            cb = p[0];
            cr = p[1];
        });
    });
}

void i420ToBgrx(const std::uint8_t* y, std::uint32_t ys, const std::uint8_t* u, std::uint32_t us, const std::uint8_t* v,
                std::uint32_t vs, std::uint32_t w, std::uint32_t h, std::uint8_t* dst, std::uint32_t ds,
                ParallelFor* pool) {
    bands(h, pool, [&](std::uint32_t a, std::uint32_t b) {
        fromYuv420(y, ys, w, a, b, dst, ds, [&](std::uint32_t cy, std::uint32_t cx, int& cb, int& cr) {
            cb = u[std::size_t{cy} * us + cx];
            cr = v[std::size_t{cy} * vs + cx];
        });
    });
}

}  // namespace remotewm::stream
