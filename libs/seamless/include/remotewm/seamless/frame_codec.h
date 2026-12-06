// Binary frame channel of the seamless agent protocol v2 (ADR 0009, PerWindowCapture tier).
//
// After the controller's `hello` request has been acknowledged with "frames":true (see protocol.h) the
// agent -> controller byte stream is a mix of JSON lines (unchanged) and binary messages. A binary message
// can only start where a JSON line could start and begins with a byte that is never valid UTF-8:
//
//   header (8 bytes)   0xF5 'W' type:u8 0x00 payloadLength:u32le
//
//   type 1  WindowFrame payload
//     window:u64le generation:u32le width:u16le height:u16le flags:u16le rectCount:u16le        (20 bytes)
//     rectCount x { x:u16le y:u16le w:u16le h:u16le encoding:u8 0 0 0 dataLength:u32le data }   (16 + data)
//       encoding 0 = raw, 1 = zlib (one independent zlib stream per rect).
//       Pixels are B,G,R,A bytes, rows top-down, tightly packed (w*4 per row), h rows.
//     flags: kFramePremultipliedAlpha  A is meaningful and colours are premultiplied (ARGB visual);
//                                      when clear A is 0xFF everywhere.
//            kFrameKeyframe            the rects of this frame cover the whole window (required on the
//                                      first frame of every generation).
//            kFrameEnd                 last message of the frame: present it. A frame may be split over
//                                      several messages so no single message exceeds the size cap.
//     `generation` starts at 1 and increases whenever the window gets new backing storage (resize, re-map);
//     width/height are constant within a generation.
//
//   type 2  Cursor payload
//     serial:u32le width:u16le height:u16le hotX:u16le hotY:u16le encoding:u8 0 0 0 dataLength:u32le data
//       data = width*height premultiplied B,G,R,A pixels (raw or zlib).
//
// Everything here is REMOTE INPUT to the controller: every size is capped (FrameLimits), arithmetic is
// done in 64 bits, inflation is bounded by the exact expected output size.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/seamless/types.h"

namespace remotewm::seamless {

inline constexpr std::uint8_t kBinaryMagic0 = 0xF5;
inline constexpr std::uint8_t kBinaryMagic1 = 0x57;  // 'W'
inline constexpr std::size_t kBinaryHeaderBytes = 8;
inline constexpr std::size_t kWindowFrameHeaderBytes = 20;
inline constexpr std::size_t kFrameRectHeaderBytes = 16;
inline constexpr std::size_t kCursorHeaderBytes = 20;

struct FrameLimits {
    std::uint32_t maxWindowDimension = 8192;            // width and height of a streamed window
    std::uint64_t maxWindowPixels = 8192ull * 4320ull;  // width * height
    std::size_t maxBinaryMessageBytes = 16u << 20;      // payload bytes of one binary message
    std::size_t maxRectsPerMessage = 256;
    std::uint32_t maxCursorDimension = 256;
};

enum class BinaryType : std::uint8_t { WindowFrame = 1, Cursor = 2, Transfer = 3 /* protocol v4, protocol.h */ };
enum class PixelEncoding : std::uint8_t { Raw = 0, Zlib = 1 };
const char* toString(PixelEncoding) noexcept;
std::optional<PixelEncoding> pixelEncodingFromString(std::string_view) noexcept;

enum FrameFlags : std::uint16_t {
    kFramePremultipliedAlpha = 1u << 0,
    kFrameKeyframe = 1u << 1,
    kFrameEnd = 1u << 2,
    kFrameKnownFlags = kFramePremultipliedAlpha | kFrameKeyframe | kFrameEnd,
};

// One damage rectangle inside a parsed WindowFrame. `data` points into the parsed payload.
struct FrameRectView {
    Rect rect;  // window-local pixels, fully inside the frame's width x height
    PixelEncoding encoding = PixelEncoding::Raw;
    std::span<const std::byte> data;
};

struct WindowFrameView {
    RemoteWindowId window = 0;
    std::uint32_t generation = 0;
    std::uint32_t width = 0, height = 0;
    std::uint16_t flags = 0;
    std::vector<FrameRectView> rects;
    bool premultipliedAlpha() const noexcept { return (flags & kFramePremultipliedAlpha) != 0; }
    bool keyframe() const noexcept { return (flags & kFrameKeyframe) != 0; }
    bool end() const noexcept { return (flags & kFrameEnd) != 0; }
};

// Validates the structure of a WindowFrame payload (not the pixel data itself; see decodeRect).
// ProtocolError for malformed input, ResourceExhausted for a violated cap.
Result<WindowFrameView> parseWindowFrame(std::span<const std::byte> payload, const FrameLimits& limits = {});

// Writes the rect's pixels to `dst` (the destination of the rect's top-left pixel): rect.h rows of
// rect.w*4 bytes, `dstStride` bytes apart. The data must decode to exactly rect.w*rect.h*4 bytes.
Status decodeRect(const FrameRectView& rect, std::byte* dst, std::size_t dstStride);

struct CursorImage {
    std::uint32_t serial = 0;
    std::uint32_t width = 0, height = 0;
    std::uint32_t hotX = 0, hotY = 0;
    std::vector<std::byte> bgra;  // width*height*4, premultiplied alpha
};
Result<CursorImage> parseCursor(std::span<const std::byte> payload, const FrameLimits& limits = {});
// Complete binary message (header + payload). Empty string when the image violates the limits.
std::string encodeCursor(const CursorImage& cursor, PixelEncoding encoding, const FrameLimits& limits = {});

// Agent side: builds WindowFrame messages.
class FrameEncoder {
public:
    explicit FrameEncoder(PixelEncoding encoding = PixelEncoding::Zlib, FrameLimits limits = {});
    ~FrameEncoder();
    FrameEncoder(const FrameEncoder&) = delete;
    FrameEncoder& operator=(const FrameEncoder&) = delete;

    void setEncoding(PixelEncoding e) noexcept { encoding_ = e; }
    PixelEncoding encoding() const noexcept { return encoding_; }

    // Starts a message. `flags` without kFrameEnd (pass that to finish()).
    void begin(RemoteWindowId window, std::uint32_t generation, std::uint32_t width, std::uint32_t height,
               std::uint16_t flags);
    // Appends one rect. `pixels` = rect.h rows of rect.w*4 bytes, `stride` bytes apart. A rect that does not
    // compress is stored raw. InvalidArgument when the rect is outside the frame or a cap would be exceeded.
    Status addRect(const Rect& rect, const std::byte* pixels, std::size_t stride);
    std::size_t rectCount() const noexcept { return rects_; }
    std::size_t payloadBytes() const noexcept {
        return buf_.size() >= kBinaryHeaderBytes ? buf_.size() - kBinaryHeaderBytes : 0;
    }
    // Completes the message and returns header + payload. begin() must be called again afterwards.
    std::string finish(bool endOfFrame);

private:
    struct Deflater;
    PixelEncoding encoding_;
    FrameLimits limits_;
    std::string buf_;
    std::size_t rects_ = 0;
    std::uint32_t width_ = 0, height_ = 0;
    std::uint16_t flags_ = 0;
    std::unique_ptr<Deflater> deflater_;
    std::string scratch_;
};

struct BinaryMessage {
    std::uint8_t type = 0;  // BinaryType; unknown values are delivered so the caller can skip them
    std::string payload;
};

// Splits the agent byte stream into JSON lines and (once enabled) binary messages, with hard caps.
// Drain next() after every feed(); after an error the framer stays failed.
class StreamFramer {
public:
    using Item = std::variant<std::string, BinaryMessage>;
    explicit StreamFramer(std::size_t maxLineBytes = 1u << 20,
                          std::size_t maxBinaryBytes = FrameLimits{}.maxBinaryMessageBytes)
        : maxLine_(maxLineBytes), maxBinary_(maxBinaryBytes) {}

    void enableBinary() noexcept { binary_ = true; }
    bool binaryEnabled() const noexcept { return binary_; }
    Status feed(std::string_view bytes);
    std::optional<Item> next();  // lines come without '\n' / '\r\n'; empty lines are skipped
    bool failed() const noexcept { return failed_; }
    const Error& error() const noexcept { return error_; }

private:
    void setFailed(ErrorCode code, const char* message);
    std::size_t maxLine_, maxBinary_;
    std::string buf_;
    std::size_t pos_ = 0, scanned_ = 0;
    bool binary_ = false, failed_ = false;
    Error error_{};
};

}  // namespace remotewm::seamless
