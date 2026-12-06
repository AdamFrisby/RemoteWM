#include "remotewm/rfb/pixel.h"

#include <bit>
#include <cstring>

namespace remotewm::rfb {

static_assert(std::endian::native == std::endian::little, "remotewm_rfb assumes a little-endian host");

PixelFormat PixelFormat::rgb565(bool be) {
    PixelFormat p;
    p.bitsPerPixel = 16;
    p.depth = 16;
    p.bigEndian = be;
    p.redMax = 31;
    p.greenMax = 63;
    p.blueMax = 31;
    p.redShift = 11;
    p.greenShift = 5;
    p.blueShift = 0;
    return p;
}

PixelFormat PixelFormat::bgr233() {
    PixelFormat p;
    p.bitsPerPixel = 8;
    p.depth = 8;
    p.redMax = 7;
    p.greenMax = 7;
    p.blueMax = 3;
    p.redShift = 0;
    p.greenShift = 3;
    p.blueShift = 6;
    return p;
}

bool PixelFormat::valid() const noexcept {
    if (bitsPerPixel != 8 && bitsPerPixel != 16 && bitsPerPixel != 32)
        return false;
    if (depth == 0 || depth > bitsPerPixel)
        return false;
    if (!trueColour)
        return bitsPerPixel == 8;
    if (redMax == 0 || greenMax == 0 || blueMax == 0)
        return false;
    if (redShift >= bitsPerPixel || greenShift >= bitsPerPixel || blueShift >= bitsPerPixel)
        return false;
    auto fits = [this](std::uint16_t max, std::uint8_t shift) {
        return (static_cast<std::uint64_t>(max) << shift) <= ((1ull << bitsPerPixel) - 1);
    };
    return fits(redMax, redShift) && fits(greenMax, greenShift) && fits(blueMax, blueShift);
}

bool PixelFormat::isCanonical() const noexcept {
    return bitsPerPixel == 32 && !bigEndian && trueColour && redMax == 255 && greenMax == 255 && blueMax == 255 &&
           redShift == 16 && greenShift == 8 && blueShift == 0;
}

std::size_t PixelFormat::cpixelBytes() const noexcept {
    if (bitsPerPixel == 32 && trueColour && depth <= 24) {
        const std::uint64_t mask = (static_cast<std::uint64_t>(redMax) << redShift) |
                                   (static_cast<std::uint64_t>(greenMax) << greenShift) |
                                   (static_cast<std::uint64_t>(blueMax) << blueShift);
        if ((mask & 0xFF000000ull) == 0 || (mask & 0x000000FFull) == 0)
            return 3;
    }
    return bytesPerPixel();
}

bool PixelFormat::cpixelUsesHighBytes() const noexcept {
    if (cpixelBytes() != 3 || bitsPerPixel != 32)
        return false;
    const std::uint64_t mask = (static_cast<std::uint64_t>(redMax) << redShift) |
                               (static_cast<std::uint64_t>(greenMax) << greenShift) |
                               (static_cast<std::uint64_t>(blueMax) << blueShift);
    return (mask & 0xFF000000ull) != 0;
}

std::size_t PixelFormat::tpixelBytes() const noexcept {
    if (bitsPerPixel == 32 && trueColour && depth == 24 && redMax == 255 && greenMax == 255 && blueMax == 255)
        return 3;
    return bytesPerPixel();
}

void PixelFormat::serialize(std::uint8_t out[16]) const noexcept {
    out[0] = bitsPerPixel;
    out[1] = depth;
    out[2] = bigEndian ? 1 : 0;
    out[3] = trueColour ? 1 : 0;
    out[4] = static_cast<std::uint8_t>(redMax >> 8);
    out[5] = static_cast<std::uint8_t>(redMax);
    out[6] = static_cast<std::uint8_t>(greenMax >> 8);
    out[7] = static_cast<std::uint8_t>(greenMax);
    out[8] = static_cast<std::uint8_t>(blueMax >> 8);
    out[9] = static_cast<std::uint8_t>(blueMax);
    out[10] = redShift;
    out[11] = greenShift;
    out[12] = blueShift;
    out[13] = out[14] = out[15] = 0;
}

PixelFormat PixelFormat::parse(const std::uint8_t in[16]) noexcept {
    PixelFormat p;
    p.bitsPerPixel = in[0];
    p.depth = in[1];
    p.bigEndian = in[2] != 0;
    p.trueColour = in[3] != 0;
    p.redMax = static_cast<std::uint16_t>((in[4] << 8) | in[5]);
    p.greenMax = static_cast<std::uint16_t>((in[6] << 8) | in[7]);
    p.blueMax = static_cast<std::uint16_t>((in[8] << 8) | in[9]);
    p.redShift = in[10];
    p.greenShift = in[11];
    p.blueShift = in[12];
    return p;
}

PixelCodec::PixelCodec(const PixelFormat& pf) : pf_(pf) {
    bytes_ = pf.bytesPerPixel();
    cbytes_ = pf.cpixelBytes();
    tbytes_ = pf.tpixelBytes();
    cHigh_ = pf.cpixelUsesHighBytes();
    canonical_ = pf.isCanonical();
    if (pf.trueColour && pf.valid()) {
        auto build = [](std::vector<std::uint8_t>& lut, std::uint16_t max) {
            lut.resize(static_cast<std::size_t>(max) + 1);
            for (std::uint32_t i = 0; i <= max; ++i)
                lut[i] = static_cast<std::uint8_t>((i * 255u + max / 2u) / max);
        };
        build(rLut_, pf.redMax);
        build(gLut_, pf.greenMax);
        build(bLut_, pf.blueMax);
    } else {
        palette_.assign(256, 0xFF000000u);
    }
}

void PixelCodec::setPaletteEntry(std::size_t index, Bgra colour) noexcept {
    if (index < palette_.size())
        palette_[index] = colour | 0xFF000000u;
}

Bgra PixelCodec::decodeRaw(std::uint32_t raw) const noexcept {
    if (canonical_)
        return raw | 0xFF000000u;
    if (!palette_.empty())
        return palette_[raw & 0xFF];
    if (rLut_.empty())
        return 0xFF000000u;
    const std::uint32_t r = rLut_[(raw >> pf_.redShift) & pf_.redMax];
    const std::uint32_t g = gLut_[(raw >> pf_.greenShift) & pf_.greenMax];
    const std::uint32_t b = bLut_[(raw >> pf_.blueShift) & pf_.blueMax];
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

namespace {
inline std::uint32_t loadN(const std::uint8_t* p, std::size_t n, bool be) noexcept {
    std::uint32_t v = 0;
    if (be) {
        for (std::size_t i = 0; i < n; ++i)
            v = (v << 8) | p[i];
    } else {
        for (std::size_t i = 0; i < n; ++i)
            v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
    }
    return v;
}
inline void storeN(std::uint8_t* p, std::uint32_t v, std::size_t n, bool be) noexcept {
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t shift = be ? 8 * (n - 1 - i) : 8 * i;
        p[i] = static_cast<std::uint8_t>(v >> shift);
    }
}
}  // namespace

Bgra PixelCodec::readPixel(const std::uint8_t* p) const noexcept {
    return decodeRaw(loadN(p, bytes_, pf_.bigEndian));
}

Bgra PixelCodec::readCPixel(const std::uint8_t* p) const noexcept {
    if (cbytes_ != 3 || bytes_ != 4)
        return readPixel(p);
    std::uint32_t v = loadN(p, 3, pf_.bigEndian);
    if (cHigh_)
        v <<= 8;
    return decodeRaw(v);
}

Bgra PixelCodec::readTPixel(const std::uint8_t* p) const noexcept {
    if (tbytes_ != 3 || bytes_ != 4)
        return readPixel(p);
    return 0xFF000000u | (static_cast<std::uint32_t>(p[0]) << 16) | (static_cast<std::uint32_t>(p[1]) << 8) | p[2];
}

void PixelCodec::readRow(const std::uint8_t* src, Bgra* dst, std::size_t count) const noexcept {
    if (canonical_) {
        std::memcpy(dst, src, count * 4);
        for (std::size_t i = 0; i < count; ++i)
            dst[i] |= 0xFF000000u;
        return;
    }
    for (std::size_t i = 0; i < count; ++i)
        dst[i] = readPixel(src + i * bytes_);
}

std::uint32_t PixelCodec::encodeRaw(Bgra c) const noexcept {
    if (canonical_)
        return c & 0x00FFFFFFu;
    if (!pf_.trueColour || rLut_.empty())
        return 0;
    const std::uint32_t r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    const std::uint32_t rq = (r * pf_.redMax + 127u) / 255u;
    const std::uint32_t gq = (g * pf_.greenMax + 127u) / 255u;
    const std::uint32_t bq = (b * pf_.blueMax + 127u) / 255u;
    return (rq << pf_.redShift) | (gq << pf_.greenShift) | (bq << pf_.blueShift);
}

void PixelCodec::writePixel(std::uint8_t* p, Bgra c) const noexcept {
    storeN(p, encodeRaw(c), bytes_, pf_.bigEndian);
}

void PixelCodec::writeCPixel(std::uint8_t* p, Bgra c) const noexcept {
    if (cbytes_ != 3 || bytes_ != 4)
        return writePixel(p, c);
    std::uint32_t v = encodeRaw(c);
    if (cHigh_)
        v >>= 8;
    storeN(p, v, 3, pf_.bigEndian);
}

void PixelCodec::writeTPixel(std::uint8_t* p, Bgra c) const noexcept {
    if (tbytes_ != 3 || bytes_ != 4)
        return writePixel(p, c);
    p[0] = static_cast<std::uint8_t>(c >> 16);
    p[1] = static_cast<std::uint8_t>(c >> 8);
    p[2] = static_cast<std::uint8_t>(c);
}

}  // namespace remotewm::rfb
