// Per-window frame streams of remotewm-host (protocol v2 frame channel, remotewm/seamless/frame_codec.h), portable.
//
// The backend only knows how to read a window's current client-area pixels (HostBackend::captureWindow). This
// class turns that into the protocol's streams for several controllers ("consumers") at once:
//   - pacing per consumer and window by stream tier (maxFramesPerSecond): a window is polled at most at its
//     tier's rate, Paused windows not at all, and a window that nobody streams is never captured;
//   - change detection: without OS damage events, each capture is compared tile by tile (64x64) with the
//     previous capture of the same window; changed tiles accumulate PER CONSUMER (a 2 fps consumer gets the
//     union of everything that changed since its last frame, from the latest pixels);
//   - generations: a new generation (and a keyframe for everybody) whenever the captured size changes or the
//     window comes back from being unstreamable (minimised / hidden);
//   - keyframes for a consumer that joins, asks for `refresh`, or raises a window from Paused;
//   - the cursor image, sent when its serial changes (checked at most every 50 ms).
// Pixels are sent opaque (A = 0xFF) unless the backend reports premultiplied alpha.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "remotewm/host/backend.h"
#include "remotewm/seamless/frame_codec.h"
#include "remotewm/seamless/protocol.h"

namespace remotewm::host {

class CaptureManager {
public:
    using ConsumerId = int;
    static constexpr std::int32_t kTile = 64;

    explicit CaptureManager(HostBackend& backend);

    bool available() const noexcept { return available_; }
    bool active() const noexcept { return !consumers_.empty(); }
    void addConsumer(ConsumerId id, seamless::PixelEncoding encoding);
    void removeConsumer(ConsumerId id);
    void stop();
    // Reconciles the streamed set with the window model (after every model refresh).
    void sync(const std::map<seamless::RemoteWindowId, seamless::RemoteWindow>& known);
    bool setTier(ConsumerId id, seamless::RemoteWindowId window, seamless::StreamTier tier);
    bool refresh(ConsumerId id, seamless::RemoteWindowId window);  // false: the window has no stream
    int timeoutMs(ConsumerId id, std::uint64_t now) const;         // -1: nothing due
    // Polls the windows that are due for this consumer and appends complete binary messages to `out`; stops
    // producing once `budget` bytes were appended (the rest waits, changes keep accumulating).
    void pump(ConsumerId id, std::uint64_t now, std::string& out, std::size_t budget);

    // Statistics for logs and tests.
    std::uint64_t captures() const noexcept { return captures_; }
    std::uint64_t framesSent() const noexcept { return framesSent_; }

private:
    struct View {
        bool full = true;                 // next frame is a keyframe
        std::vector<std::uint8_t> dirty;  // per tile: changed since this consumer's last frame
        seamless::StreamTier tier = seamless::StreamTier::Auto;
        unsigned quietPolls = 0;
        std::uint64_t lastPoll = 0;       // last time this consumer looked at the window
    };
    struct Win {
        seamless::RemoteWindow model;
        bool streamable = false;
        std::uint32_t generation = 0;
        std::int32_t width = 0, height = 0, tilesX = 0, tilesY = 0;
        bool premultiplied = false;
        std::vector<std::uint8_t> pixels;  // latest capture (empty: none yet)
        std::uint64_t capturedAt = 0;
        bool focusedOrPopup = false;
        std::map<ConsumerId, View> views;
    };
    struct Consumer {
        explicit Consumer(seamless::PixelEncoding e) : encoder(e) {}
        seamless::FrameEncoder encoder;
        std::uint32_t cursorSerial = 0;
        std::uint64_t cursorCheckedAt = 0;
        std::map<seamless::RemoteWindowId, seamless::StreamTier> tiers;  // requested, also for unstreamed windows
    };

    std::uint32_t intervalMs(const Win& w, const View& v) const;
    bool due(const Win& w, const View& v, std::uint64_t now, std::uint64_t* at) const;
    // Captures `w` unless a capture younger than `maxAgeMs` exists; marks changed tiles in every view.
    bool poll(Win& w, std::uint64_t now, std::uint64_t maxAgeMs);
    void send(Win& w, View& v, Consumer& c, std::string& out);

    HostBackend& backend_;
    bool available_ = false, cursor_ = false;
    std::map<seamless::RemoteWindowId, Win> wins_;
    std::map<ConsumerId, Consumer> consumers_;
    std::uint64_t captures_ = 0, framesSent_ = 0;
};

}  // namespace remotewm::host
