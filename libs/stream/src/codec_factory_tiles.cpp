// Codec factory for builds without FFmpeg (remotewm-host for Windows): the lossless tile codecs only. Video codecs
// (H.264/HEVC/AV1) answer Unsupported. Builds with FFmpeg use the factory in ffmpeg_codec.cpp instead.
#include "remotewm/stream/codec.h"

namespace remotewm::stream {

std::unique_ptr<Encoder> makeTileEncoder(const EncoderConfig& c);
std::unique_ptr<Decoder> makeTileDecoder(Codec c, std::uint32_t w, std::uint32_t h, std::uint32_t threads);

Result<std::unique_ptr<Encoder>> makeEncoder(const EncoderConfig& cfg) {
    if (cfg.width == 0 || cfg.height == 0 || cfg.width > kMaxDimension || cfg.height > kMaxDimension)
        return fail(ErrorCode::InvalidArgument, "bad dimensions");
    if (isTileCodec(cfg.codec))
        return makeTileEncoder(cfg);
    return fail(ErrorCode::Unsupported, std::string(codecName(cfg.codec)) + " needs FFmpeg (not in this build)");
}

Result<std::unique_ptr<Decoder>> makeDecoder(Codec codec, std::uint32_t width, std::uint32_t height, bool,
                                             const std::string&, std::uint32_t threads) {
    if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension)
        return fail(ErrorCode::InvalidArgument, "bad dimensions");
    if (isTileCodec(codec))
        return makeTileDecoder(codec, width, height, threads);
    return fail(ErrorCode::Unsupported, std::string(codecName(codec)) + " needs FFmpeg (not in this build)");
}

}  // namespace remotewm::stream
