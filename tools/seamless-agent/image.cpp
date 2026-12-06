#include "image.h"

#include <zlib.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace remotewm::agent {

namespace {
std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}
int paeth(int a, int b, int c) {
    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}
}  // namespace

std::optional<Image> decodePng(std::span<const std::uint8_t> f, std::int32_t maxExtent) {
    static constexpr std::uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (f.size() < 8 + 25 || std::memcmp(f.data(), sig, 8) != 0)
        return std::nullopt;
    std::uint32_t width = 0, height = 0;
    int depth = 0, colour = -1;
    std::vector<std::uint8_t> idat, palette, trns;
    bool sawHeader = false, sawEnd = false;
    for (std::size_t off = 8; off + 12 <= f.size() && !sawEnd;) {
        const std::uint32_t len = be32(f.data() + off);
        const std::uint8_t* type = f.data() + off + 4;
        if (len > f.size() - off - 12)
            return std::nullopt;
        const std::uint8_t* data = f.data() + off + 8;
        if (!sawHeader) {
            if (std::memcmp(type, "IHDR", 4) != 0 || len != 13)
                return std::nullopt;
            width = be32(data);
            height = be32(data + 4);
            depth = data[8];
            colour = data[9];
            if (data[10] != 0 || data[11] != 0 || data[12] != 0)
                return std::nullopt;  // interlaced: not supported
            if (width == 0 || height == 0 || width > static_cast<std::uint32_t>(maxExtent) ||
                height > static_cast<std::uint32_t>(maxExtent))
                return std::nullopt;
            sawHeader = true;
        } else if (std::memcmp(type, "PLTE", 4) == 0) {
            if (len > 768 || len % 3 != 0)
                return std::nullopt;
            palette.assign(data, data + len);
        } else if (std::memcmp(type, "tRNS", 4) == 0) {
            if (len > 256)
                return std::nullopt;
            trns.assign(data, data + len);
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            if (idat.size() + len > (16u << 20))
                return std::nullopt;
            idat.insert(idat.end(), data, data + len);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            sawEnd = true;
        }
        off += 12 + static_cast<std::size_t>(len);
    }
    if (!sawHeader || idat.empty())
        return std::nullopt;
    int channels = 0;
    switch (colour) {
        case 0:
            channels = 1;
            break;
        case 2:
            channels = 3;
            break;
        case 3:
            channels = 1;
            break;
        case 4:
            channels = 2;
            break;
        case 6:
            channels = 4;
            break;
        default:
            return std::nullopt;
    }
    if (colour == 3) {
        if ((depth != 1 && depth != 2 && depth != 4 && depth != 8) || palette.empty())
            return std::nullopt;
    } else if (depth != 8 && depth != 16) {
        return std::nullopt;
    }
    const std::size_t bitsPerPixel = static_cast<std::size_t>(channels) * static_cast<std::size_t>(depth);
    const std::size_t bpp = std::max<std::size_t>(1, bitsPerPixel / 8);  // filter unit
    const std::size_t stride = (static_cast<std::size_t>(width) * bitsPerPixel + 7) / 8;
    const std::size_t rawSize = (stride + 1) * height;
    std::vector<std::uint8_t> raw(rawSize);
    uLongf got = static_cast<uLongf>(rawSize);
    if (uncompress(raw.data(), &got, idat.data(), static_cast<uLong>(idat.size())) != Z_OK || got != rawSize)
        return std::nullopt;

    Image img;
    img.width = static_cast<std::int32_t>(width);
    img.height = static_cast<std::int32_t>(height);
    img.bgra.resize(static_cast<std::size_t>(width) * height * 4);
    std::vector<std::uint8_t> prev(stride, 0), cur(stride);
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint8_t* line = raw.data() + (stride + 1) * y;
        const int filter = line[0];
        if (filter > 4)
            return std::nullopt;
        for (std::size_t i = 0; i < stride; ++i) {
            const int a = i >= bpp ? cur[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
            int v = line[1 + i];
            switch (filter) {
                case 1:
                    v += a;
                    break;
                case 2:
                    v += b;
                    break;
                case 3:
                    v += (a + b) / 2;
                    break;
                case 4:
                    v += paeth(a, b, c);
                    break;
                default:
                    break;
            }
            cur[i] = static_cast<std::uint8_t>(v);
        }
        std::uint8_t* out = img.bgra.data() + static_cast<std::size_t>(y) * width * 4;
        const std::size_t step = depth == 16 ? 2 : 1;  // 16 bit: the high byte of each sample
        for (std::uint32_t x = 0; x < width; ++x, out += 4) {
            std::uint8_t r = 0, g = 0, b = 0, a = 255;
            if (colour == 3) {
                const std::size_t bit = static_cast<std::size_t>(x) * static_cast<std::size_t>(depth);
                const unsigned idx = (cur[bit / 8] >> (8 - depth - static_cast<int>(bit % 8))) & ((1u << depth) - 1);
                if (static_cast<std::size_t>(idx) * 3 + 2 >= palette.size())
                    return std::nullopt;
                r = palette[idx * 3];
                g = palette[idx * 3 + 1];
                b = palette[idx * 3 + 2];
                if (idx < trns.size())
                    a = trns[idx];
            } else {
                const std::uint8_t* p =
                    cur.data() + static_cast<std::size_t>(x) * static_cast<std::size_t>(channels) * step;
                if (colour == 0) {
                    r = g = b = p[0];
                } else if (colour == 4) {
                    r = g = b = p[0];
                    a = p[step];
                } else {
                    r = p[0];
                    g = p[step];
                    b = p[2 * step];
                    if (colour == 6)
                        a = p[3 * step];
                }
            }
            out[0] = b;
            out[1] = g;
            out[2] = r;
            out[3] = a;
        }
        prev.swap(cur);
    }
    return img;
}

Image fitWithin(const Image& src, std::int32_t maxExtent) {
    if (src.width <= 0 || src.height <= 0 ||
        src.bgra.size() < static_cast<std::size_t>(src.width) * static_cast<std::size_t>(src.height) * 4)
        return {};
    if (src.width <= maxExtent && src.height <= maxExtent)
        return src;
    const std::int64_t big = std::max(src.width, src.height);
    Image out;
    out.width = static_cast<std::int32_t>(std::max<std::int64_t>(1, std::int64_t{src.width} * maxExtent / big));
    out.height = static_cast<std::int32_t>(std::max<std::int64_t>(1, std::int64_t{src.height} * maxExtent / big));
    out.bgra.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) * 4);
    for (std::int32_t y = 0; y < out.height; ++y) {
        const std::int32_t y0 = static_cast<std::int32_t>(std::int64_t{y} * src.height / out.height);
        const std::int32_t y1 =
            std::max(y0 + 1, static_cast<std::int32_t>(std::int64_t{y + 1} * src.height / out.height));
        for (std::int32_t x = 0; x < out.width; ++x) {
            const std::int32_t x0 = static_cast<std::int32_t>(std::int64_t{x} * src.width / out.width);
            const std::int32_t x1 =
                std::max(x0 + 1, static_cast<std::int32_t>(std::int64_t{x + 1} * src.width / out.width));
            std::uint64_t sum[4] = {0, 0, 0, 0}, n = 0;
            for (std::int32_t sy = y0; sy < y1 && sy < src.height; ++sy)
                for (std::int32_t sx = x0; sx < x1 && sx < src.width; ++sx) {
                    const std::uint8_t* p =
                        src.bgra.data() + (static_cast<std::size_t>(sy) * static_cast<std::size_t>(src.width) +
                                           static_cast<std::size_t>(sx)) *
                                              4;
                    const std::uint64_t a = p[3];
                    sum[0] += p[0] * a;
                    sum[1] += p[1] * a;
                    sum[2] += p[2] * a;
                    sum[3] += a;
                    ++n;
                }
            std::uint8_t* o =
                out.bgra.data() +
                (static_cast<std::size_t>(y) * static_cast<std::size_t>(out.width) + static_cast<std::size_t>(x)) * 4;
            if (n == 0 || sum[3] == 0) {
                o[0] = o[1] = o[2] = o[3] = 0;
                continue;
            }
            for (int c = 0; c < 3; ++c)
                o[c] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255, (sum[c] + sum[3] / 2) / sum[3]));
            o[3] = static_cast<std::uint8_t>((sum[3] + n / 2) / n);
        }
    }
    return out;
}

}  // namespace remotewm::agent
