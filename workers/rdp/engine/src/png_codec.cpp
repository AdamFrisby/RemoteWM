// PNG <-> BGRA for clipboard images (design §16.5) using libpng's simplified API, which never
// longjmps and reports the dimensions before any pixel buffer is allocated. Compiled to an
// Unsupported stub when libpng is not available (REMOTEWM_RDP_HAVE_PNG undefined).
#include "remotewm/rdp/logic.h"

#ifdef REMOTEWM_RDP_HAVE_PNG
#include <png.h>

#include <cstdlib>
#include <cstring>
#endif

namespace remotewm::rdp {

#ifdef REMOTEWM_RDP_HAVE_PNG
bool pngCodecBuilt() noexcept {
    return true;
}

Result<BgraImage> pngToBgra(std::span<const std::uint8_t> png, std::uint64_t maxPixels) {
    if (png.size() < 8 || png_sig_cmp(png.data(), 0, 8) != 0)
        return fail(ErrorCode::ProtocolError, "not a PNG image");
    png_image image;
    std::memset(&image, 0, sizeof image);
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, png.data(), png.size())) {
        png_image_free(&image);
        return fail(ErrorCode::ProtocolError, "invalid PNG header");
    }
    const std::uint64_t w = image.width, h = image.height;
    if (w == 0 || h == 0 || w > 32767 || h > 32767 || w * h > maxPixels) {
        png_image_free(&image);
        return fail(ErrorCode::ResourceExhausted, "PNG image too large");
    }
    image.format = PNG_FORMAT_BGRA;
    BgraImage out;
    out.width = static_cast<std::uint32_t>(w);
    out.height = static_cast<std::uint32_t>(h);
    out.bgra.resize(static_cast<std::size_t>(w * h * 4));
    if (!png_image_finish_read(&image, nullptr, out.bgra.data(), static_cast<png_int_32>(w * 4), nullptr)) {
        png_image_free(&image);
        return fail(ErrorCode::ProtocolError, "corrupt PNG data");
    }
    png_image_free(&image);
    return out;
}

Result<std::vector<std::uint8_t>> bgraToPng(const BgraImage& in, std::size_t capBytes) {
    const std::uint64_t w = in.width, h = in.height;
    if (w == 0 || h == 0 || w > 32767 || h > 32767 || in.bgra.size() != w * h * 4)
        return fail(ErrorCode::InvalidArgument, "invalid image");
    png_image image;
    std::memset(&image, 0, sizeof image);
    image.version = PNG_IMAGE_VERSION;
    image.width = in.width;
    image.height = in.height;
    image.format = PNG_FORMAT_BGRA;
    png_alloc_size_t size = 0;
    if (!png_image_write_get_memory_size(image, size, 0, in.bgra.data(), static_cast<png_int_32>(w * 4), nullptr)) {
        png_image_free(&image);
        return fail(ErrorCode::Internal, "PNG encode failed");
    }
    if (size > capBytes) {
        png_image_free(&image);
        return fail(ErrorCode::ResourceExhausted, "image exceeds clipboard cap");
    }
    std::vector<std::uint8_t> out(size);
    if (!png_image_write_to_memory(&image, out.data(), &size, 0, in.bgra.data(), static_cast<png_int_32>(w * 4),
                                   nullptr)) {
        png_image_free(&image);
        return fail(ErrorCode::Internal, "PNG encode failed");
    }
    png_image_free(&image);
    out.resize(size);
    return out;
}
#else
bool pngCodecBuilt() noexcept {
    return false;
}
Result<BgraImage> pngToBgra(std::span<const std::uint8_t>, std::uint64_t) {
    return fail(ErrorCode::Unsupported, "PNG codec not built");
}
Result<std::vector<std::uint8_t>> bgraToPng(const BgraImage&, std::size_t) {
    return fail(ErrorCode::Unsupported, "PNG codec not built");
}
#endif

}  // namespace remotewm::rdp
