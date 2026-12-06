// RFB pixel formats and conversion to/from the shell canonical BGRA8 (design §26.3).
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace remotewm::rfb {

// Canonical in-memory pixel: 0xAARRGGBB as a little-endian uint32 == bytes B,G,R,A.
using Bgra = std::uint32_t;

struct PixelFormat {
    std::uint8_t bitsPerPixel = 32;
    std::uint8_t depth = 24;
    bool bigEndian = false;
    bool trueColour = true;
    std::uint16_t redMax = 255, greenMax = 255, blueMax = 255;
    std::uint8_t redShift = 16, greenShift = 8, blueShift = 0;

    static PixelFormat canonical() { return {}; }  // 32bpp LE BGRX
    static PixelFormat rgb565(bool bigEndian);
    static PixelFormat bgr233();

    bool valid() const noexcept;        // supported & internally consistent
    bool isCanonical() const noexcept;
    std::size_t bytesPerPixel() const noexcept { return bitsPerPixel / 8u; }
    // ZRLE CPIXEL (RFC 6143 §7.7.6): 3 bytes when 32bpp true-colour fits in 3 bytes.
    std::size_t cpixelBytes() const noexcept;
    bool cpixelUsesHighBytes() const noexcept;
    // Tight TPIXEL: 3 bytes R,G,B when 32bpp depth 24 with 8-bit channels.
    std::size_t tpixelBytes() const noexcept;

    void serialize(std::uint8_t out[16]) const noexcept;
    static PixelFormat parse(const std::uint8_t in[16]) noexcept;
    bool operator==(const PixelFormat&) const = default;
};

// Converts between wire pixels in a given format and canonical BGRA (alpha forced 0xFF).
class PixelCodec {
public:
    PixelCodec() : PixelCodec(PixelFormat::canonical()) {}
    explicit PixelCodec(const PixelFormat& pf);

    const PixelFormat& format() const noexcept { return pf_; }
    std::size_t bpp() const noexcept { return bytes_; }
    std::size_t cpixel() const noexcept { return cbytes_; }
    std::size_t tpixel() const noexcept { return tbytes_; }
    void setPaletteEntry(std::size_t index, Bgra colour) noexcept;  // colour-map formats (8bpp)

    Bgra decodeRaw(std::uint32_t raw) const noexcept;
    Bgra readPixel(const std::uint8_t* p) const noexcept;
    Bgra readCPixel(const std::uint8_t* p) const noexcept;
    Bgra readTPixel(const std::uint8_t* p) const noexcept;
    void readRow(const std::uint8_t* src, Bgra* dst, std::size_t count) const noexcept;

    // Encoding side (used by the synthetic test server).
    std::uint32_t encodeRaw(Bgra c) const noexcept;
    void writePixel(std::uint8_t* p, Bgra c) const noexcept;
    void writeCPixel(std::uint8_t* p, Bgra c) const noexcept;
    void writeTPixel(std::uint8_t* p, Bgra c) const noexcept;
    Bgra quantise(Bgra c) const noexcept { return decodeRaw(encodeRaw(c)); }

private:
    PixelFormat pf_;
    std::size_t bytes_ = 4, cbytes_ = 3, tbytes_ = 3;
    bool canonical_ = true, cHigh_ = false;
    std::vector<std::uint8_t> rLut_, gLut_, bLut_;
    std::vector<Bgra> palette_;
};

}  // namespace remotewm::rfb
