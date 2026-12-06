// X11 capture for the stream prototype: XDamage-driven, XShm readback of the damaged rectangles only, XFixes cursor.
// PipeWire / xdg-desktop-portal ScreenCast is the Wayland backend (later; see libs/stream/README.md).
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "rws/base/result.h"
#include "rws/stream/codec.h"

namespace rws::streamhost {

struct CursorImage {
    std::uint16_t width = 0, height = 0, hotX = 0, hotY = 0;
    std::vector<std::uint8_t> bgra;  // premultiplied
    std::uint32_t serial = 0;
};

class X11Capture {
public:
    static Result<std::unique_ptr<X11Capture>> open(const std::string& display);
    ~X11Capture();

    std::uint32_t width() const noexcept { return w_; }
    std::uint32_t height() const noexcept { return h_; }
    int fd() const noexcept;
    // Reads pending X events. Returns true if damage is pending; `firstDamageNs` = when it was first seen.
    bool pump();
    bool damagePending() const noexcept { return damaged_; }
    std::uint64_t firstDamageNs() const noexcept { return firstDamageNs_; }
    void markAllDamaged();
    // Subtracts the pending damage, reads back those pixels into frame() and returns the rectangles.
    std::vector<stream::Rect> capture(bool& full);
    const std::uint8_t* frame() const noexcept { return frame_.data(); }
    std::uint32_t stride() const noexcept { return w_ * 4; }
    std::optional<CursorImage> takeCursorShape();
    bool pointer(std::int32_t& x, std::int32_t& y);
    std::string describe() const;

private:
    X11Capture() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::uint32_t w_ = 0, h_ = 0;
    std::vector<std::uint8_t> frame_;
    bool damaged_ = false, allDamaged_ = true, cursorChanged_ = true;
    std::uint64_t firstDamageNs_ = 0;
};

// XTest injection (a separate X connection, used from the network thread).
class X11Injector {
public:
    static Result<std::unique_ptr<X11Injector>> open(const std::string& display);
    ~X11Injector();
    void key(std::uint32_t keysym, std::uint32_t keycode, bool pressed);
    void pointer(std::int32_t x, std::int32_t y, std::uint32_t buttons);
    void wheel(std::int32_t dx, std::int32_t dy);
    void releaseAll();
    void flush();

private:
    X11Injector() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rws::streamhost
