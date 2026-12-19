// HostBackend for KDE Plasma 6 on Wayland (ADR 0015): the remotewm-host engine (protocol v1-v3) on KWin.
//
//   window model + actions   KWin script over the session bus (remotewm/kwin/kwin_bridge.h)
//   per-window capture       zkde_screencast stream_window(uuid) -> PipeWire (memfd), cropped from the frame to the
//                            client area; popups through stream_region of their rectangle
//   input                    org_kde_kwin_fake_input: absolute pointer in compositor coordinates, evdev keys planned on
//                            the seat's XKB keymap (keysym fallback)
//   catalogue / stats        desktop entries and /proc as the X11 agent (tools/seamless-agent apps.cpp, stats.cpp),
//                            icons rendered by Qt from the icon theme
//   headless                 a KWin virtual output while KWin has no other output (--virtual-output)
//   lock screen              while kscreenlocker is active no window pixels are sent and input is refused ("locked")
//
// Coordinates: the protocol's "desktop pixels" are KWin's logical coordinates times the first screen's scale.
#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app_playback.h"
#include "apps.h"
#include "icons.h"
#include "remotewm/host/backend.h"
#include "remotewm/kwin/key_planner.h"
#include "remotewm/kwin/kwin_bridge.h"
#include "remotewm/kwin/pipewire_capture.h"
#include "remotewm/kwin/wayland_client.h"
#include "remotewm/kwin/window_model.h"

namespace remotewm::wayland_agent {

struct VirtualOutputPolicy {
    enum class Mode { Auto, Always, Off } mode = Mode::Auto;
    std::int32_t width = 1920, height = 1080;
};

class KWinBackend final : public host::HostBackend {
public:
    KWinBackend();
    ~KWinBackend() override;
    // Connects to KWin (Wayland + D-Bus) and loads the script. False + `error` when KWin is unreachable.
    bool init(VirtualOutputPolicy policy, std::string& error, bool shareAppAudio = false);
    std::uint8_t sharingPermissions() const override;
    std::string pollPlayback(bool) override;
    std::string pollProcessPlayback(const seamless::RemoteWindow& w, bool& failed) override;

    std::string agentName() const override;
    host::BackendCapabilities capabilities() const override;
    void wait(std::span<const host::WaitSocket> sockets, int timeoutMs) override;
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
    std::string setClientRect(const seamless::RemoteWindow& w, seamless::Size size,
                              std::optional<seamless::Point> position) override;

    std::optional<seamless::WindowIcon> windowIcon(const seamless::RemoteWindow& w) override;
    std::vector<seamless::AppEntry> appCatalogue() override;
    std::string launch(std::string_view appId) override;
    seamless::HostStats hostStats() override;
    host::CpuTimes cpuTimes() override;

    std::optional<host::CapturedWindow> captureWindow(const seamless::RemoteWindow& w) override;
    std::optional<seamless::CursorImage> cursorImage(std::uint32_t knownSerial) override;

    std::string pointer(const seamless::RemoteWindow& w, const seamless::PointerInput& in) override;
    std::string key(const seamless::RemoteWindow& w, const seamless::KeyInput& in) override;
    void releaseKeys() override;
    void releaseButtons() override;

    void controllersChanged(const std::vector<std::string>& names) override;

    void requestQuit() {
        quit_ = true;
        wake();
    }
    // Diagnostics for tests / logs.
    std::size_t activeCaptures() const noexcept { return captures_.size(); }

private:
    struct Capture {
        std::unique_ptr<kwin::ScreencastStream> screencast;
        std::unique_ptr<kwin::PipeWireStream> pipewire;
        bool region = false;
        kwin::RectF regionRect;  // popups: the logical rectangle the region stream covers
        std::uint64_t lastUsed = 0, createdAt = 0, lastSerial = 0;
        std::string uuid;
        bool failed = false;
    };
    const kwin::KWinWindow* kwinWindow(const seamless::RemoteWindow& w) const;
    std::string command(const seamless::RemoteWindow& w, const char* op, bool on = true);
    bool ensureActive(const kwin::KWinWindow& kw);
    bool coveredAt(const kwin::KWinWindow& kw, double lx, double ly) const;
    kwin::RectF streamOrigin(const kwin::KWinWindow& kw, std::int32_t bufW, std::int32_t bufH, double s) const;
    void pumpWayland();
    void pruneCaptures(std::uint64_t now);
    void manageVirtualOutput(std::uint64_t now);
    void refreshKeymap();
    void inject(const std::vector<kwin::KeyAction>& actions);
    std::string iconNameFor(const kwin::KWinWindow& kw);
    double scale() const;
    bool canInput(std::string& why) const;

    std::unique_ptr<kwin::WaylandClient> wl_;
    std::unique_ptr<kwin::PipeWireLoop> pw_;
    std::unique_ptr<AppPlayback> playback_;
    std::unique_ptr<kwin::KWinBridge> bridge_;
    kwin::WindowIds ids_;
    std::map<seamless::RemoteWindowId, Capture> captures_;
    std::unique_ptr<kwin::ScreencastStream> virtualOutput_;
    VirtualOutputPolicy virtualPolicy_;
    std::uint64_t otherOutputSince_ = 0, lastPrune_ = 0;
    kwin::KeyPlanner planner_;
    kwin::KeyInjector keys_{planner_};
    std::uint32_t keymapSerial_ = 0;
    std::uint32_t buttons_ = 0;  // protocol button bits held
    agent::AppCatalogue catalogue_;
    IconRenderer icons_;
    std::map<std::string, std::uint32_t> iconSerials_;
    std::vector<int> launchReports_;
    int wakeFd_ = -1;
    std::atomic<bool> changed_{true}, quit_{false};
    bool wasLocked_ = false;
};

}  // namespace remotewm::wayland_agent
