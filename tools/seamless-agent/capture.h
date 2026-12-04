// Per-window pixel capture for rws-seamless-agent (ADR 0009, PerWindowCapture tier).
//
// Each streamed window is redirected off-screen with XComposite (automatic redirection, so the desktop keeps
// being drawn normally), its backing pixmap is named, XDamage tells us what changed and the changed rects are
// read back with MIT-SHM (XGetImage as fallback). Because the pixels come from the window's own storage they
// do not depend on stacking, and a window that hangs off the screen edge is still complete.
#pragma once
#include <xcb/damage.h>

#include <map>
#include <string>
#include <vector>

#include "rws/seamless/frame_codec.h"
#include "rws/seamless/protocol.h"
#include "x11.h"

namespace rws::agent {

class Capture {
public:
    explicit Capture(X& x);
    ~Capture();

    bool available() const noexcept { return available_; }
    const std::string& unavailableReason() const noexcept { return reason_; }
    bool cursorAvailable() const noexcept { return available_; }
    bool usesShm() const noexcept { return shm_; }
    bool active() const noexcept { return active_; }

    void start(seamless::PixelEncoding encoding);  // a controller negotiated the frame channel
    void stop();                                   // controller gone: undo every redirect, free everything
    // Reconciles the captured set with the window model (called after every model refresh).
    void sync(const std::map<seamless::RemoteWindowId, seamless::RemoteWindow>& known);
    // True when the event belonged to capture (damage / cursor) and must not dirty the window model.
    bool handleEvent(const xcb_generic_event_t* ev);
    bool setTier(seamless::RemoteWindowId id, seamless::StreamTier tier);
    bool refresh(seamless::RemoteWindowId id);
    // Milliseconds until some window is due for an update; -1 when nothing is pending.
    int timeoutMs(std::uint64_t now) const;
    // Captures the windows that are due and appends complete binary messages to `out`. Stops once `budget`
    // bytes were produced; the rest waits (their damage keeps accumulating in the X server: latest wins).
    void pump(std::uint64_t now, std::string& out, std::size_t budget);
    // Set when capture noticed that its view of a window is stale (e.g. pixmap gone): refresh the model.
    bool takeResyncRequest() noexcept { const bool r = resync_; resync_ = false; return r; }

private:
    struct Win {
        xcb_window_t id = 0;
        xcb_damage_damage_t damage = 0;
        xcb_pixmap_t pixmap = 0;
        bool redirected = false;
        bool unsupported = false;     // depth we cannot stream
        std::int32_t modelW = -1, modelH = -1;
        std::uint32_t width = 0, height = 0, border = 0;  // stream size / offset inside the pixmap
        std::uint8_t depth = 0;
        std::uint32_t generation = 0;
        bool full = false;            // next update is a keyframe
        bool dirty = false;           // damage pending
        bool focusedOrPopup = false;
        seamless::StreamTier tier = seamless::StreamTier::Auto;
        std::uint64_t lastSent = 0;
    };
    void release(Win& w, bool windowGone);
    void nameWindow(Win& w, const seamless::RemoteWindow& model);
    bool captureWindow(Win& w, std::string& out);
    const std::uint8_t* readBand(const Win& w, std::uint32_t x, std::uint32_t y, std::uint32_t bw, std::uint32_t bh);
    bool due(const Win& w, std::uint64_t now, std::uint64_t* at) const;
    void sendCursor(std::string& out);
    bool ensureShm();

    X& x_;
    bool available_ = false, active_ = false, shm_ = false, resync_ = false;
    std::string reason_;
    std::uint8_t damageEvent_ = 0, xfixesEvent_ = 0;
    std::map<xcb_window_t, Win> wins_;
    seamless::FrameEncoder encoder_;
    seamless::FrameLimits limits_;
    bool cursorDirty_ = false;
    // MIT-SHM segment shared with the X server (one, reused for every band).
    std::uint32_t shmSeg_ = 0;
    std::uint8_t* shmAddr_ = nullptr;
    std::size_t shmSize_ = 0;
    Reply<xcb_get_image_reply_t> image_{nullptr, &std::free};
    std::vector<std::uint8_t> scratch_;
};

}  // namespace rws::agent
