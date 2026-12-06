// Small image helpers of remotewm-seamless-agent (protocol v3 icons): a bounded PNG reader for icon files and a box
// filter that brings any icon down to the protocol's maximum icon size.
// Pixel format everywhere: 4 bytes per pixel B,G,R,A (little-endian 0xAARRGGBB), NOT premultiplied.
#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace remotewm::agent {

struct Image {
    std::int32_t width = 0, height = 0;
    std::vector<std::uint8_t> bgra;  // width * height * 4
};

// Decodes a non-interlaced PNG (grey / RGB / palette / alpha variants, 8 or 16 bit; palette also 1-4 bit) of at
// most maxExtent x maxExtent pixels. nullopt for anything else or anything malformed. Checksums are not verified.
std::optional<Image> decodePng(std::span<const std::uint8_t> file, std::int32_t maxExtent = 1024);

// Scales down (never up), keeping the aspect ratio, so that neither side exceeds maxExtent. Area-averaged in
// premultiplied space so transparent pixels do not bleed colour into the edges.
Image fitWithin(const Image& src, std::int32_t maxExtent);

}  // namespace remotewm::agent
