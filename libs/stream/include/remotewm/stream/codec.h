// Encoder / decoder interfaces (ADR 0013 "Encode for delay, not bandwidth").
#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/stream/wire.h"

namespace remotewm::stream {

struct Rect {
    std::uint32_t x = 0, y = 0, w = 0, h = 0;
};

// A captured frame: BGRX, top-down.
struct RawFrame {
    const std::uint8_t* pixels = nullptr;
    std::uint32_t stride = 0, width = 0, height = 0;
    std::span<const Rect> damage;  // changed since the previous frame handed to the encoder; empty + full = all
    bool full = false;
};

struct EncodedFrame {
    std::vector<std::uint8_t> payload;  // codec bitstream (no envelope)
    bool keyframe = false;
    std::uint64_t encodeStartNs = 0, encodeDoneNs = 0;
    std::uint32_t tiles = 0;                    // tile codecs: tiles sent
    std::uint64_t convertNs = 0, uploadNs = 0;  // video codecs: CPU colour conversion, upload to the GPU surface
};

struct EncoderConfig {
    Codec codec = Codec::TilesLz4;
    std::uint32_t width = 0, height = 0;
    std::uint32_t fps = 60;
    std::uint32_t bitrateKbps = 40'000;  // video codecs: rate-control target
    std::uint32_t vbvFrames = 2;         // VBV size in frames of the target rate (1 = strict CBR-ish)
    std::string rateControl = "VBR";     // VBR | CBR | CQP
    std::uint32_t qp = 22;               // CQP
    bool hardware = true;                // VAAPI (false: OpenH264 for H.264)
    std::string device = "/dev/dri/renderD128";
    std::uint32_t threads = 4;  // colour conversion / tile compression
    std::uint32_t slices = 1;
};

class Encoder {
public:
    virtual ~Encoder() = default;
    // Encodes one frame; `forceKey` produces a frame decodable on its own (IDR / all tiles).
    virtual Result<EncodedFrame> encode(const RawFrame& f, bool forceKey) = 0;
    // Tile codecs: the receiver lost frames; resend the regions they covered with the next frame.
    virtual void resync(std::span<const std::uint32_t> lostFrameIds) { (void)lostFrameIds; }
    // Called after a frame has been assigned its wire id (tile codecs remember which tiles it carried).
    virtual void assignedFrameId(std::uint32_t id) { (void)id; }
    virtual std::string describe() const = 0;
};

// Destination for decoded pixels: a BGRX buffer of the stream's size (the frame ring slot).
struct DecodeTarget {
    std::uint8_t* pixels = nullptr;
    std::uint32_t stride = 0, width = 0, height = 0;
#ifdef _WIN32
    // The decoder owns the D3D11 surface. True means the sink can omit CPU readback.
    void* sink = nullptr;
    bool (*shareTexture)(void*, void*, std::uintptr_t) = nullptr;
#endif
};

struct DecodeResult {
    bool full = true;              // whole target rewritten (video codecs); else `damage`
    std::vector<Rect> damage;      // tile codecs
    bool produced = true;          // false: decoder consumed input but has no picture yet
    std::uint64_t convertNs = 0;   // time spent in readback + colour conversion (part of decode)
    std::uint64_t readbackNs = 0;  // of which: GPU surface -> CPU memory
};

class Decoder {
public:
    virtual ~Decoder() = default;
    // `target` holds the previous frame's pixels (tile codecs only update damaged tiles).
    virtual Result<DecodeResult> decode(std::span<const std::uint8_t> payload, bool keyframe,
                                        const DecodeTarget& target) = 0;
    virtual std::string describe() const = 0;
};

Result<std::unique_ptr<Encoder>> makeEncoder(const EncoderConfig& cfg);
Result<std::unique_ptr<Decoder>> makeDecoder(Codec codec, std::uint32_t width, std::uint32_t height, bool hardware,
                                             const std::string& device = "/dev/dri/renderD128",
                                             std::uint32_t threads = 4);

}  // namespace remotewm::stream
