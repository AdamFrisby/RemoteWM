// Destination of decoded pixels (design §25.3). The worker implements this on top of the
// shared-memory frame ring; tests use MemoryFrameSink.
#pragma once
#include <cstdint>
#include <mutex>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/rdp/types.h"

namespace remotewm::rdp {

enum class PixelFormat { Bgrx32 };  // byte order B,G,R,X; X is undefined (treat as opaque)

struct FrameBuffer {
    std::uint8_t* data = nullptr;
    std::uint32_t width = 0, height = 0, stride = 0;  // stride in bytes, >= width*4
};

struct FrameInfo {
    std::uint64_t sequence = 0;
    std::uint32_t width = 0, height = 0;
    std::uint32_t rectCount = 0;
};

// All methods are called on the engine thread, never concurrently.
class IFrameSink {
public:
    virtual ~IFrameSink() = default;
    // (Re)allocate the destination. The returned buffer must stay valid until the next
    // resize() or until the engine is stopped. Failure aborts the connection.
    virtual Result<FrameBuffer> resize(std::uint32_t width, std::uint32_t height, PixelFormat) = 0;
    // Optional per-frame destination (e.g. a shared-memory ring slot that already contains the
    // previous frame). Called once before the first copy of a frame; return {} (default) to keep
    // using the buffer from resize(). Must have the size given to the last resize().
    virtual FrameBuffer beginFrame() { return {}; }
    // Pixels inside `rect` (already clamped to the buffer) have been written.
    virtual void damage(const Rect& rect) = 0;
    // One EndPaint finished; all damage() calls since the previous frameComplete belong to it.
    virtual void frameComplete(const FrameInfo& info) = 0;
    // The remote desktop size changed (after resize() succeeded). Not called for the initial size.
    virtual void desktopResized(std::uint32_t width, std::uint32_t height) = 0;
};

// Simple heap-backed sink; snapshot() is thread-safe.
class MemoryFrameSink : public IFrameSink {
public:
    Result<FrameBuffer> resize(std::uint32_t w, std::uint32_t h, PixelFormat) override {
        std::lock_guard lk(m_);
        w_ = w;
        h_ = h;
        px_.assign(static_cast<std::size_t>(w) * h * 4, 0);
        return FrameBuffer{px_.data(), w, h, w * 4};
    }
    void damage(const Rect& r) override {
        std::lock_guard lk(m_);
        ++rects_;
        last_ = r;
    }
    void frameComplete(const FrameInfo&) override {
        std::lock_guard lk(m_);
        ++frames_;
    }
    void desktopResized(std::uint32_t, std::uint32_t) override {
        std::lock_guard lk(m_);
        ++resizes_;
    }

    struct Snapshot {
        std::uint32_t width = 0, height = 0;
        std::vector<std::uint8_t> bgrx;
        std::uint64_t frames = 0, rects = 0, resizes = 0;
        Rect lastRect;
    };
    // Note: pixel bytes are copied without synchronising with an in-flight paint (tearing possible).
    Snapshot snapshot() const {
        std::lock_guard lk(m_);
        return Snapshot{w_, h_, px_, frames_, rects_, resizes_, last_};
    }

private:
    mutable std::mutex m_;
    std::uint32_t w_ = 0, h_ = 0;
    std::vector<std::uint8_t> px_;
    std::uint64_t frames_ = 0, rects_ = 0, resizes_ = 0;
    Rect last_;
};

}  // namespace remotewm::rdp
