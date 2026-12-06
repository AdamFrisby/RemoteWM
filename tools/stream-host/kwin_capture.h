// KDE Plasma (KWin) Wayland capture and input for the native stream (ADR 0015 decision 5; ADR 0013 sender loop).
//
//   capture  zkde_screencast_unstable_v1.stream_output of the output at the origin (cursor as PipeWire metadata, so
//            the controller draws it locally), or a virtual output of its own when KWin has none (headless)
//   input    org_kde_kwin_fake_input on a second Wayland connection (the sender's network thread): absolute pointer
//            in compositor coordinates, keys as the controller's physical keys (set-1 scancode -> evdev) so the
//            endpoint's layout makes the characters, else by keysym through the seat's XKB keymap
// Both need the desktop file that grants the two KWin globals to remotewm-stream-host (remotewm-wayland-agent install).
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/stream/sender.h"
#include "remotewm/stream/wire.h"

namespace remotewm::streamhost {

// Linux evdev key code for a PC/AT set-1 scancode (bits 0-7 make code, bit 8 E0 prefix); 0 = unknown.
std::uint32_t evdevFromSet1(std::uint32_t scancode) noexcept;

class KWinCapture final : public stream::CaptureSource {
public:
    // `display`: "wayland", "wayland-0" or a socket path (see kwin::WaylandClient::connect). `ended` is set when
    // KWin ends the screencast (the output went away, e.g. a monitor unplugged): the sender then stops and the
    // controller re-arms a session on whatever output exists now.
    static Result<std::unique_ptr<KWinCapture>> open(const std::string& display, std::atomic<bool>* ended = nullptr);
    ~KWinCapture() override;

    std::uint32_t width() const override;
    std::uint32_t height() const override;
    bool pump() override;
    bool damagePending() const override { return damaged_; }
    std::uint64_t firstDamageNs() const override { return firstDamageNs_; }
    void markAllDamaged() override;
    std::vector<stream::Rect> capture(bool& full) override;
    const std::uint8_t* frame() const override { return frame_.data(); }
    std::uint32_t stride() const override { return width() * 4; }
    std::optional<stream::CursorImage> takeCursorShape() override;
    bool pointer(std::int32_t& x, std::int32_t& y) override;
    bool cursorVisible() const override;
    void wait(std::uint64_t timeoutNs, const stream::Waker& waker) override;
    std::string describe() const override;
    bool geometryChanged() override;
    // The captured output in compositor (logical) coordinates, for the injector.
    struct Geometry {
        std::int32_t x = 0, y = 0;
        double scale = 1;
    };
    Geometry geometry() const;

private:
    KWinCapture();
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::vector<std::uint8_t> frame_;
    bool damaged_ = false, allDamaged_ = true;
    std::uint64_t firstDamageNs_ = 0, seenSerial_ = 0;
    std::uint32_t cursorShapeSent_ = 0;
};

class KWinInjector {
public:
    static Result<std::unique_ptr<KWinInjector>> open(const std::string& display, KWinCapture::Geometry geometry);
    ~KWinInjector();
    void handle(const stream::InputEvent& e);
    void releaseAll();

private:
    KWinInjector();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace remotewm::streamhost
