// IFrameSource over a shared-memory frame ring (libs/frame, design §24.3). One instance per ring: rings are
// single-reader, so every RemoteSurfaceItem showing the surface shares this object through the registry.
// GUI-thread only. Everything read from the ring is untrusted; the reader validates geometry at open and the
// consumer re-validates each view.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "rws/render/frame_source.h"

namespace rws::render {

class ShmFrameSource final : public IFrameSource {
public:
    // Opens the ring read-only. Returns null and fills `error` when the name is invalid or the ring is malformed.
    static std::shared_ptr<ShmFrameSource> open(const std::string& shmName, std::string* error = nullptr);
    ~ShmFrameSource() override;

    std::optional<FrameView> acquireLatest() override;
    void release() override {}  // the newest frame stays pinned until a newer one is acquired
    CursorState cursor() const override { return m_cursor; }
    void setWakeCallback(std::function<void()> cb) override { m_wake = std::move(cb); }

    // FrameReady / cursor notifications from core. Also safe to call from a poll timer.
    void notifyFrameReady() {
        if (m_wake)
            m_wake();
    }
    void setCursorPosition(int x, int y, bool visible);
    void setCursorShape(std::uint32_t w, std::uint32_t h, std::int32_t hotX, std::int32_t hotY,
                        const std::string& bgra);
    void clearCursor();  // cursor embedded in the framebuffer / unknown

    const std::string& name() const { return m_name; }
    std::uint32_t width() const;
    std::uint32_t height() const;
    std::uint64_t publishedFrame() const;

private:
    struct Impl;
    ShmFrameSource();
    std::unique_ptr<Impl> m;
    std::string m_name;
    CursorState m_cursor;
    std::vector<std::uint8_t> m_cursorPixels;
    std::function<void()> m_wake;
};

}  // namespace rws::render
