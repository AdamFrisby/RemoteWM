// Destination of per-window pixel streams (ADR 0009, PerWindowCapture tier).
//
// AgentClient decodes the agent's binary frame channel straight into buffers supplied by the sink, so core
// can back every seamless window with its own remotewm::frame ring:
//
//   resize(window, w, h, generation, format)  -> create a ring of w x h (new name per generation), call
//                                                FrameRingWriter::beginFrame(BeginMode::Discard), return it
//   beginFrame(window)                        -> FrameRingWriter::beginFrame(BeginMode::PreserveLatest)
//   damage(window, rect)                      -> collect the rect for publish()
//   frameComplete(window)                     -> FrameRingWriter::publish(collected rects)
//   windowClosed(window)                      -> drop the ring
//
// All methods are called on the AgentClient worker thread, never concurrently, and must not block for long
// (the thread also reads the agent socket). Window ids are remote ids (TrackedWindow::window.id); a stream
// only exists for windows that AgentClient::windows() currently tracks.
// Pixels are B,G,R,A bytes (remotewm::frame::PixelFormat::Bgra8888 / Bgrx8888), rows top-down.
#pragma once
#include <cstddef>
#include <cstdint>

#include "remotewm/seamless/frame_codec.h"
#include "remotewm/seamless/types.h"

namespace remotewm::seamless {

struct WindowBuffer {
    std::byte* data = nullptr;  // nullptr: pixels of this window are not wanted (the stream is skipped)
    std::size_t stride = 0;     // bytes per row, >= width*4
    std::size_t sizeBytes = 0;  // >= stride*(height-1) + width*4
};

struct WindowFrameFormat {
    // true: the window has an ARGB visual; A is meaningful and colours are premultiplied.
    // false: A is 0xFF in every pixel (opaque window).
    bool premultipliedAlpha = false;
};

class IWindowFrameSink {
public:
    virtual ~IWindowFrameSink() = default;

    // First frame of a window, or its backing storage changed (resize / re-map): `generation` is new and
    // strictly greater than the previous one for this window. The whole window is repainted before the
    // next frameComplete(). Returns the destination for that frame.
    virtual WindowBuffer resize(RemoteWindowId window, std::uint32_t width, std::uint32_t height,
                                std::uint32_t generation, const WindowFrameFormat& format) = 0;

    // Start of every later frame of the same generation. Return the buffer to paint into; it must already
    // hold the previous frame's pixels (only damaged rects are written). Returning a WindowBuffer with
    // data == nullptr (the default) keeps using the buffer returned last.
    virtual WindowBuffer beginFrame(RemoteWindowId /*window*/) { return {}; }

    // `rect` (window-local pixels, inside the window) has been written to the current buffer.
    virtual void damage(RemoteWindowId window, const Rect& rect) = 0;

    // The frame is complete and consistent: present it.
    virtual void frameComplete(RemoteWindowId window) = 0;

    // The stream ended (window closed / unmapped for good, or the agent connection was lost). The buffer
    // is no longer written. A later resize() for the same id starts a new stream.
    virtual void windowClosed(RemoteWindowId /*window*/) {}

    // Remote cursor shape changed (session-wide, not per window).
    virtual void cursorChanged(const CursorImage& /*cursor*/) {}
};

}  // namespace remotewm::seamless
