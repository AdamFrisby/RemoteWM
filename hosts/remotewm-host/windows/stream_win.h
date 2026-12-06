// RemoteWM native stream on Windows (ADR 0013): the in-process sender behind remotewm-host's start_stream.
//   stream_capture_dxgi.cpp  DXGI Desktop Duplication of the primary output (dirty + move rects, pointer shape),
//                            GDI BitBlt + 64x64 tile compare when duplication is unavailable;
//   stream_input_win.cpp     desktop-level SendInput (absolute pointer over the captured output, buttons, wheel,
//                            keysym -> virtual key / KEYEVENTF_UNICODE), released on session end;
//   stream_service_win.cpp   companion::IStreamService: one UdpTransport + runSender thread per session, keyed with
//                            the exporter secret serveStartStream() derived (memory only, wiped).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/stream/sender.h"
#include "stream_service.h"

namespace remotewm::host::win {

// The primary output of the current input desktop (WinSta0\Default) as a CaptureSource.
struct DesktopCapture {
    std::unique_ptr<stream::CaptureSource> source;
    int originX = 0, originY = 0;  // screen position of the captured output's top-left (physical pixels)
    std::string kind;              // "dxgi-desktop-duplication" | "gdi-bitblt"
};
Result<DesktopCapture> openDesktopCapture();

struct InjectorQueue;

// Injects stream input events into the desktop, in order, on its own thread (key pacing never stalls the network
// thread). `originX/Y`: screen position of the captured output's top-left.
class DesktopInjector {
public:
    DesktopInjector(int originX, int originY);
    ~DesktopInjector();
    void inject(const stream::InputEvent& e);
    void releaseAll();
    void finish();  // applies what is queued, releases everything, stops the thread (idempotent)
    std::string stats() const;  // counts only (never key identities); read after the session ended

private:
    void apply(const stream::InputEvent& e);
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::unique_ptr<InjectorQueue> queue_;
};

std::shared_ptr<companion::IStreamService> makeWinStreamService(companion::StreamConfig cfg,
                                                                std::function<bool(const std::string& owner)> authorised);

}  // namespace remotewm::host::win
