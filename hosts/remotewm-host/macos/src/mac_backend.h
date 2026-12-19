// macOS backend of remotewm-host (ADR 0011 tier 1), see remotewm/host/backend.h for the contract and ../README.md for the
// API map. Public APIs only (design §31.5).
//
//   windows   CGWindowListCopyWindowInfo (ids = CGWindowID, true front-to-back order, bounds, layer, owner pid)
//             joined with Accessibility (AXUIElement: title, minimised, subrole, focused, settable size) by frame
//             and title (portable/window_model.h; there is no public AXUIElement -> CGWindowID API). Change
//             notification: AXObserver per application (window created / moved / resized / minimised / focus /
//             title / destroyed), NSWorkspace app launch / quit / activate / hide / Space changes, display
//             reconfiguration, plus a 500 ms CGWindowList signature poll as a safety net.
//   geometry  desktop pixels = global points x one scale (portable DesktopMapper; the largest backing scale).
//             The whole window is the "client area" (macOS apps draw their own title bar); frame extents are 0.
//   actions   AX: kAXRaiseAction, kAXFrontmostAttribute + kAXMainAttribute (focus), kAXMinimizedAttribute,
//             kAXPositionAttribute / kAXSizeAttribute, the close button's kAXPressAction (polite close only),
//             "AXFullScreen" (fullscreen). Maximise is emulated by the engine (setClientRect to the work area):
//             the zoom button's behaviour is app-defined ("fit content"), so nativeMaximise is false; restore()
//             presses the zoom button only for a window the user zoomed to fill the screen.
//   capture   ScreenCaptureKit (sck_capture.h) with SCK dirty rects as damage.
//   cursor    +[NSCursor currentSystemCursor] rendered at the desktop scale, serial = hash of the pixels.
//   input     CGEventPost(kCGHIDEventTap) from a private CGEventSource with local-event suppression off. Keys via
//             portable/keymap.h (TIS / UCKeyTranslate reverse map, dead keys, Unicode strings for the rest);
//             pointer events with *Dragged types while buttons are held and kCGMouseEventClickState click counts.
//             Clicks into another process's window at that point are refused ("occluded").
//   apps      app_catalogue.h (NSWorkspace / bundles), launch by catalogue id only.
//   stats     host_statistics64 / host_statistics / sysctl (hw.memsize, vm.swapusage, kern.boottime) and the real
//             getloadavg() load average.
//   loop      wait(): sockets in a kqueue wrapped in a CFFileDescriptor on the main run loop; NSApp events are
//             pumped (status item menu, windows, AX observer callbacks, NSWorkspace notifications), wake() signals
//             a CFRunLoopSource that posts an application-defined NSEvent to end the wait.
//   TCC       Screen Recording (CGPreflightScreenCaptureAccess) gates capture and window titles; Accessibility
//             (AXIsProcessTrusted) gates actions and input. Missing permissions are reported to controllers in
//             hello_ack "reason" / error "accessibility_required", and shown locally (status_ui.h). The engine reads
//             capabilities once. Newly granted access takes effect after a user-requested restart.
#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "app_catalogue.h"
#include "host_model.h"
#include "input_model.h"
#include "keyboard_layout.h"
#include "keymap.h"
#include "remotewm/host/backend.h"
#include "sck_capture.h"
#include "window_model.h"

namespace remotewm::host::mac {

class StatusUi;

class MacBackend : public HostBackend {
public:
    MacBackend();
    ~MacBackend() override;
    // Main thread, after NSApplication is set up.
    bool init(std::string& error);
    void setEnrolHandler(std::function<std::string()> h) { enrolHandler_ = std::move(h); }
    void requestQuit();
    void requestRestart();
    void showPermissionsWindow();
    bool restartRequested() const noexcept { return restart_.load(); }
    const Permissions& permissionsAtStart() const noexcept { return permAtStart_; }

    std::string agentName() const override;
    BackendCapabilities capabilities() const override;
    void wait(std::span<const WaitSocket> sockets, int timeoutMs) override;
    void wake() override;
    bool takeWindowsChanged() override { return changed_.exchange(false); }
    bool quitRequested() override { return quit_.load(); }

    seamless::DesktopSnapshot snapshot() override;
    seamless::Rect workArea() override;

    std::string focus(const seamless::RemoteWindow& w) override;
    std::string raise(const seamless::RemoteWindow& w) override;
    std::string close(const seamless::RemoteWindow& w) override;
    std::string minimise(const seamless::RemoteWindow& w) override;
    std::string maximise(const seamless::RemoteWindow& w) override;
    std::string restore(const seamless::RemoteWindow& w) override;
    std::string setFullscreen(const seamless::RemoteWindow& w, bool on) override;
    std::string setClientRect(const seamless::RemoteWindow& w, seamless::Size size, std::optional<seamless::Point> position) override;

    std::optional<seamless::WindowIcon> windowIcon(const seamless::RemoteWindow& w) override;
    std::vector<seamless::AppEntry> appCatalogue() override;
    std::string launch(std::string_view appId) override;
    seamless::HostStats hostStats() override;
    CpuTimes cpuTimes() override;

    std::optional<CapturedWindow> captureWindow(const seamless::RemoteWindow& w) override;
    std::optional<seamless::CursorImage> cursorImage(std::uint32_t knownSerial) override;

    std::string pointer(const seamless::RemoteWindow& w, const seamless::PointerInput& in) override;
    std::string key(const seamless::RemoteWindow& w, const seamless::KeyInput& in) override;
    void releaseKeys() override;
    void releaseButtons() override;

    void controllersChanged(const std::vector<std::string>& names) override;

    std::uint8_t sharingPermissions() const override;
    std::string pollPlayback(bool enabled) override;
    std::string pollProcessPlayback(const seamless::RemoteWindow& w, bool& failed) override;

    // Run-loop callbacks (static trampolines).
    void onPlatformEvent();
    void onWakeSource();
    void onDisplaysChanged();

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
    std::atomic<bool> changed_{true}, quit_{false}, restart_{false};
    Permissions permAtStart_;
    std::function<std::string()> enrolHandler_;
};

}  // namespace remotewm::host::mac
