#include "remotewm/host/image.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace remotewm::host {

namespace {

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v >> 24));
    out.push_back(static_cast<std::uint8_t>(v >> 16));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v));
}

void chunk(std::vector<std::uint8_t>& out, const char type[4], const std::vector<std::uint8_t>& data) {
    put32(out, static_cast<std::uint32_t>(data.size()));
    const std::size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    const uLong crc = crc32(0L, out.data() + start, static_cast<uInt>(out.size() - start));
    put32(out, static_cast<std::uint32_t>(crc));
}

}  // namespace

std::vector<std::uint8_t> encodePng(const Image& img, bool alpha) {
    if (img.empty() || img.width > 16384 || img.height > 16384 ||
        img.bgra.size() != static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height) * 4)
        return {};
    const std::size_t channels = alpha ? 4 : 3;
    const std::size_t rowBytes = static_cast<std::size_t>(img.width) * channels + 1;
    std::vector<std::uint8_t> raw(rowBytes * static_cast<std::size_t>(img.height));
    for (std::int32_t y = 0; y < img.height; ++y) {
        std::uint8_t* dst = raw.data() + static_cast<std::size_t>(y) * rowBytes;
        *dst++ = 0;  // filter: none
        const std::uint8_t* src = img.bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(img.width) * 4;
        for (std::int32_t x = 0; x < img.width; ++x, src += 4) {
            *dst++ = src[2];
            *dst++ = src[1];
            *dst++ = src[0];
            if (alpha) *dst++ = src[3];
        }
    }
    uLongf zlen = compressBound(static_cast<uLong>(raw.size()));
    std::vector<std::uint8_t> z(zlen);
    if (compress2(z.data(), &zlen, raw.data(), static_cast<uLong>(raw.size()), 9) != Z_OK) return {};
    z.resize(zlen);
    std::vector<std::uint8_t> out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    std::vector<std::uint8_t> ihdr;
    put32(ihdr, static_cast<std::uint32_t>(img.width));
    put32(ihdr, static_cast<std::uint32_t>(img.height));
    ihdr.push_back(8);                    // bit depth
    ihdr.push_back(alpha ? 6 : 2);        // RGBA / RGB
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    return out;
}

Image fitWithin(const Image& src, std::int32_t maxExtent) {
    if (src.empty() || maxExtent <= 0 || (src.width <= maxExtent && src.height <= maxExtent)) return src;
    Image dst;
    if (src.width >= src.height) {
        dst.width = maxExtent;
        dst.height = std::max<std::int32_t>(1, static_cast<std::int32_t>(static_cast<std::int64_t>(src.height) * maxExtent / src.width));
    } else {
        dst.height = maxExtent;
        dst.width = std::max<std::int32_t>(1, static_cast<std::int32_t>(static_cast<std::int64_t>(src.width) * maxExtent / src.height));
    }
    dst.bgra.assign(static_cast<std::size_t>(dst.width) * static_cast<std::size_t>(dst.height) * 4, 0);
    for (std::int32_t dy = 0; dy < dst.height; ++dy) {
        const std::int32_t y0 = static_cast<std::int32_t>(static_cast<std::int64_t>(dy) * src.height / dst.height);
        const std::int32_t y1 = std::max(y0 + 1, static_cast<std::int32_t>(static_cast<std::int64_t>(dy + 1) * src.height / dst.height));
        for (std::int32_t dx = 0; dx < dst.width; ++dx) {
            const std::int32_t x0 = static_cast<std::int32_t>(static_cast<std::int64_t>(dx) * src.width / dst.width);
            const std::int32_t x1 = std::max(x0 + 1, static_cast<std::int32_t>(static_cast<std::int64_t>(dx + 1) * src.width / dst.width));
            std::uint64_t b = 0, g = 0, r = 0, a = 0, n = 0;
            for (std::int32_t y = y0; y < y1; ++y)
                for (std::int32_t x = x0; x < x1; ++x) {
                    const std::uint8_t* p = src.bgra.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(src.width) + static_cast<std::size_t>(x)) * 4;
                    b += static_cast<std::uint64_t>(p[0]) * p[3];
                    g += static_cast<std::uint64_t>(p[1]) * p[3];
                    r += static_cast<std::uint64_t>(p[2]) * p[3];
                    a += p[3];
                    ++n;
                }
            std::uint8_t* q = dst.bgra.data() + (static_cast<std::size_t>(dy) * static_cast<std::size_t>(dst.width) + static_cast<std::size_t>(dx)) * 4;
            if (a > 0) {
                q[0] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255, b / a));
                q[1] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255, g / a));
                q[2] = static_cast<std::uint8_t>(std::min<std::uint64_t>(255, r / a));
            }
            q[3] = static_cast<std::uint8_t>(n ? a / n : 0);
        }
    }
    return dst;
}

bool allTransparent(const Image& img) {
    for (std::size_t i = 3; i < img.bgra.size(); i += 4)
        if (img.bgra[i] != 0) return false;
    return true;
}

}  // namespace remotewm::host
