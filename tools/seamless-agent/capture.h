// Per-window pixel capture for remotewm-seamless-agent (ADR 0009, PerWindowCapture tier).
//
// Each streamed window is redirected off-screen with XComposite (automatic redirection, so the desktop keeps
// being drawn normally), its backing pixmap is named, XDamage tells us what changed and the changed rects are
// read back with MIT-SHM (XGetImage as fallback). Because the pixels come from the window's own storage they
// do not depend on stacking, and a window that hangs off the screen edge is still complete.
//
// Several controllers ("consumers") can stream at once. The X resources of a window (redirection, pixmap,
// generation) are shared; everything about delivery is per consumer: its own Damage object per window (so
// each consumer accumulates its own changed region at its own pace), tier, keyframe flag, rate clock, pixel
// encoding and cursor state. A consumer always starts with a keyframe of every window.
#pragma once
#include <xcb/damage.h>

#include <map>
#include <string>
#include <vector>

#include "remotewm/seamless/frame_codec.h"
#include "remotewm/seamless/protocol.h"
#include "x11.h"

namespace remotewm::agent {

class Capture {
public:
    explicit Capture(X& x);
    ~Capture();

    bool available() const noexcept { return available_; }
    const std::string& unavailableReason() const noexcept { return reason_; }
    bool cursorAvailable() const noexcept { return available_; }
    bool usesShm() const noexcept { return shm_; }
    bool active() const noexcept { return !consumers_.empty(); }

    using ConsumerId = int;
    // A controller negotiated the frame channel. Call sync() afterwards.
    void addConsumer(ConsumerId id, seamless::PixelEncoding encoding);
    // Controller gone. When the last one leaves every redirect is undone and everything is freed.
    void removeConsumer(ConsumerId id);
    void stop();  // removes every consumer
    // Reconciles the captured set with the window model (called after every model refresh).
    void sync(const std::map<seamless::RemoteWindowId, seamless::RemoteWindow>& known);
    // True when the event belonged to capture (damage / cursor) and must not dirty the window model.
    bool handleEvent(const xcb_generic_event_t* ev);
    // Remembered per consumer even while the window has no stream (unmapped / minimised). Raising a window
    // from a tier without updates (Paused) to a streaming tier schedules a keyframe: a window that produces
    // no damage must not stay blank.
    bool setTier(ConsumerId id, seamless::RemoteWindowId window, seamless::StreamTier tier);
    // Next update of this window for this consumer is a keyframe. False when the window has no stream.
    bool refresh(ConsumerId id, seamless::RemoteWindowId window);
    // Milliseconds until some window is due for this consumer; -1 when nothing is pending.
    int timeoutMs(ConsumerId id, std::uint64_t now) const;
    // Captures the windows that are due for this consumer and appends complete binary messages to `out`.
    // Stops once `budget` bytes were produced; the rest waits (damage keeps accumulating: latest wins).
    void pump(ConsumerId id, std::uint64_t now, std::string& out, std::size_t budget);
    // Set when capture noticed that its view of a window is stale (e.g. pixmap gone): refresh the model.
    bool takeResyncRequest() noexcept { const bool r = resync_; resync_ = false; return r; }

private:
    struct View {                     // one consumer's delivery state of one window
        xcb_damage_damage_t damage = 0;
        bool full = true;             // next update is a keyframe
        bool dirty = false;           // damage pending
        seamless::StreamTier tier = seamless::StreamTier::Auto;
        std::uint64_t lastSent = 0;
    };
    struct Win {
        xcb_window_t id = 0;
        xcb_pixmap_t pixmap = 0;
        bool redirected = false;
        bool unsupported = false;     // depth we cannot stream
        std::int32_t modelW = -1, modelH = -1;
        std::uint32_t width = 0, height = 0, border = 0;  // stream size / offset inside the pixmap
        std::uint8_t depth = 0;
        std::uint32_t generation = 0;
        bool focusedOrPopup = false;
        std::map<ConsumerId, View> views;
    };
    struct Consumer {
        seamless::FrameEncoder encoder;
        bool cursorDirty = true;
        std::map<xcb_window_t, seamless::StreamTier> tiers;  // requested tiers, also for windows without a stream
    };
    void release(Win& w, bool windowGone);
    void dropView(Win& w, ConsumerId id, bool windowGone);
    void nameWindow(Win& w, const seamless::RemoteWindow& model);
    bool captureWindow(Win& w, View& v, Consumer& c, std::string& out);
    const std::uint8_t* readBand(const Win& w, std::uint32_t x, std::uint32_t y, std::uint32_t bw, std::uint32_t bh);
    bool due(const Win& w, const View& v, std::uint64_t now, std::uint64_t* at) const;
    void sendCursor(Consumer& c, std::string& out);
    bool ensureShm();

    X& x_;
    bool available_ = false, shm_ = false, resync_ = false;
    std::string reason_;
    std::uint8_t damageEvent_ = 0, xfixesEvent_ = 0;
    std::map<xcb_window_t, Win> wins_;
    std::map<ConsumerId, Consumer> consumers_;
    std::map<xcb_damage_damage_t, std::pair<xcb_window_t, ConsumerId>> damageIndex_;
    seamless::FrameLimits limits_;
    // MIT-SHM segment shared with the X server (one, reused for every band).
    std::uint32_t shmSeg_ = 0;
    std::uint8_t* shmAddr_ = nullptr;
    std::size_t shmSize_ = 0;
    Reply<xcb_get_image_reply_t> image_{nullptr, &std::free};
    std::vector<std::uint8_t> scratch_;
};

}  // namespace remotewm::agent
