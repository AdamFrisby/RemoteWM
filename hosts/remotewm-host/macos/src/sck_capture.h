// Per-window capture of the macOS remotewm-host backend: one ScreenCaptureKit SCStream per window somebody streams.
//
//   - SCContentFilter initWithDesktopIndependentWindow: (the window alone, wherever it is, even when covered),
//     SCStreamConfiguration with the window's size in desktop pixels, 32BGRA, sRGB, no cursor, queueDepth 3 and a
//     30 fps ceiling (the engine paces per tier below that), shadows ignored (macOS 14+).
//   - frames arrive on a private serial queue; only SCFrameStatusComplete frames are kept: the newest
//     CVPixelBuffer (one retained surface per stream) plus the accumulated SCStreamFrameInfoDirtyRects, which become
//     CapturedWindow::damage (the engine then skips its own tile hashing).
//   - capture() is synchronous on the engine thread: it copies the newest frame (cropped to
//     SCStreamFrameInfoContentRect). The first call for a window starts the stream and returns nullopt; the engine
//     retries at its tier rate. Streams nobody captured for 3 s are stopped.
//   - SCShareableContent (needed to turn a CGWindowID into an SCWindow) is fetched asynchronously and refreshed
//     when the window list changes. SCStreamErrorUserDeclined there or on start = Screen Recording not granted.
//   - fallback: CGWindowListCreateImage (deprecated in macOS 14, obsoleted for apps built for macOS 15+: resolved
//     at run time with dlsym, never linked) when REMOTEWM_HOST_MAC_CAPTURE=cgwindow, or for a window whose stream failed
//     three times for a reason other than permission. No damage information then (tile hashing).
#pragma once
#include <cstdint>
#include <memory>
#include <optional>

#include "remotewm/host/backend.h"

namespace remotewm::host::mac {

class SckCapture {
public:
    SckCapture();
    ~SckCapture();
    // `pixels`: the window's size in desktop pixels (the stream is configured to it).
    std::optional<CapturedWindow> capture(std::uint32_t windowId, seamless::Size pixels, std::uint64_t nowMs);
    void windowsChanged();
    void collect(std::uint64_t nowMs);
    void stopAll();
    bool permissionDenied() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace remotewm::host::mac
