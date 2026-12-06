// PipeWire consumer for KWin screencast nodes (ADR 0015).
//
// Buffers are negotiated as shared memory only (SPA_DATA_MemFd / MemPtr, formats BGRx/BGRA/RGBx/RGBA, no DRM
// modifiers): KWin then renders into memfd buffers and no GPU import is needed on our side. Damage comes from
// SPA_META_VideoDamage when KWin provides it (else the whole frame counts as changed); the cursor from
// SPA_META_Cursor when the stream was created with PointerMode::Metadata.
//
// THREADING: no pw_thread_loop. A PipeWireLoop and its streams are used by one thread at a time (they may be created on
// one thread and then handed to another): the owner polls fd() and calls iterate(); callbacks run inside iterate().
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct pw_loop;
struct pw_context;
struct pw_core;

namespace remotewm::kwin {

struct DamageRect {
    std::int32_t x = 0, y = 0, w = 0, h = 0;
};

class PipeWireLoop {
public:
    static std::unique_ptr<PipeWireLoop> create(std::string& error);
    ~PipeWireLoop();
    PipeWireLoop(const PipeWireLoop&) = delete;
    PipeWireLoop& operator=(const PipeWireLoop&) = delete;
    int fd() const;
    void iterate();  // non-blocking: runs whatever is ready
    bool connected() const noexcept { return !coreError_; }
    pw_core* core() const noexcept { return core_; }

private:
    PipeWireLoop() = default;
    pw_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    bool coreError_ = false;
    struct CoreListener;
    std::unique_ptr<CoreListener> coreListener_;
};

struct PipeWireCursor {
    bool present = false;       // the stream carries cursor metadata at all
    bool visible = false;       // the cursor is on this stream's area
    std::int32_t x = 0, y = 0;  // position in stream pixels (hotspot position)
    std::int32_t hotX = 0, hotY = 0;
    std::uint32_t shapeSerial = 0;  // changes whenever the bitmap changes
    std::int32_t width = 0, height = 0;
    std::vector<std::uint8_t> bgra;  // premultiplied B,G,R,A
};

class PipeWireStream {
public:
    static std::unique_ptr<PipeWireStream> connect(PipeWireLoop& loop, std::uint32_t node, const std::string& name,
                                                   std::string& error);
    ~PipeWireStream();
    PipeWireStream(const PipeWireStream&) = delete;
    PipeWireStream& operator=(const PipeWireStream&) = delete;

    bool failed() const noexcept { return failed_; }
    const std::string& error() const noexcept { return error_; }
    bool streaming() const noexcept { return streaming_; }

    // The latest complete frame: width*height*4 bytes B,G,R,A top-down (A forced to 0xFF for formats without alpha).
    std::int32_t width() const noexcept { return width_; }
    std::int32_t height() const noexcept { return height_; }
    const std::vector<std::uint8_t>& pixels() const noexcept { return pixels_; }
    bool hasFrame() const noexcept { return frames_ > 0; }
    bool hasAlpha() const noexcept { return alpha_; }
    std::uint64_t frameSerial() const noexcept { return frames_; }       // increments with every new picture
    std::uint64_t lastFrameNs() const noexcept { return lastFrameNs_; }  // CLOCK_MONOTONIC
    // Damage accumulated since the last call (std::nullopt = unknown / everything); clears it.
    std::optional<std::vector<DamageRect>> takeDamage();
    const PipeWireCursor& cursor() const noexcept { return cursor_; }
    std::uint64_t cursorSerial() const noexcept { return cursorSerial_; }  // position or shape changed

private:
    PipeWireStream() = default;
    struct Impl;
    friend struct Impl;
    std::unique_ptr<Impl> impl_;
    bool failed_ = false, streaming_ = false, alpha_ = false;
    std::string error_;
    std::int32_t width_ = 0, height_ = 0;
    std::vector<std::uint8_t> pixels_;
    std::uint64_t frames_ = 0, lastFrameNs_ = 0;
    bool damageAll_ = true;
    std::vector<DamageRect> damage_;
    PipeWireCursor cursor_;
    std::uint64_t cursorSerial_ = 0;
};

}  // namespace remotewm::kwin
