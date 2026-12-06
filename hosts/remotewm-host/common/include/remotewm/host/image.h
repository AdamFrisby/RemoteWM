// Small portable image helpers of remotewm-host: PNG encoding (icons in the app catalogue, test evidence) and an
// area-averaging down-scaler. Pixels: 4 bytes per pixel B,G,R,A, rows top-down, tightly packed.
#pragma once
#include <cstdint>
#include <vector>

namespace remotewm::host {

struct Image {
    std::int32_t width = 0, height = 0;
    std::vector<std::uint8_t> bgra;  // width * height * 4
    bool empty() const noexcept { return width <= 0 || height <= 0; }
};

// A complete PNG file (8-bit RGBA, or RGB when `alpha` is false). Empty on invalid input.
std::vector<std::uint8_t> encodePng(const Image& img, bool alpha = true);
// Scales down (never up) keeping the aspect ratio so that neither side exceeds maxExtent. Averages in
// premultiplied space so transparent pixels do not bleed colour (input and output are NOT premultiplied).
Image fitWithin(const Image& src, std::int32_t maxExtent);
// True when every pixel's alpha is 0 (icon bitmaps without an alpha channel).
bool allTransparent(const Image& img);

}  // namespace remotewm::host
