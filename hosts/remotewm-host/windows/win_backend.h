// Win32 backend of remotewm-host (ADR 0011 tier 1), see remotewm/host/backend.h for the contract.
//
//   windows   EnumWindows (z-order) + SetWinEventHook (create/destroy/show/hide/reorder/name/location/
//             foreground/minimise/cloak) out of context on the engine thread. Managed windows = visible,
//             uncloaked, captioned or WS_EX_APPWINDOW, not shell UI; popups (menus, tooltips, combo lists, other
//             caption-less WS_POPUP windows of a process that has a managed window) are reported as
//             overrideRedirect. Ids are HWND values; coordinates are physical pixels relative to the virtual
//             screen's top-left corner (the process is per-monitor DPI aware v2).
//   metadata  title (InternalGetWindowText: never blocks on a hung window), process image -> app identity
//             (wmClass = executable name, wmInstance = window class), owner -> transientFor / dialog, modal (owner
//             disabled), WS_EX_TOOLWINDOW -> utility, min/max size from WM_GETMINMAXINFO (fixed for windows without
//             a sizing border), icon serial from the window's icon handle, desktopFile from the catalogue.
//   capture   PrintWindow(PW_RENDERFULLCONTENT) of the whole window into a DIB section, cropped to the client
//             area. No damage events exist: the engine compares tiles of consecutive captures.
//   input     SendInput after bringing the target to the foreground (empty-input trick, AttachThreadInput, then
//             a synthetic Alt tap as a last resort). Keysyms map to virtual keys (VkKeyScanEx in the target's
//             keyboard layout, Shift / AltGr synthesised around the key) or KEYEVENTF_UNICODE. Windows of a
//             process at a higher integrity level (elevated) are refused with "elevated_window" (UIPI would drop
//             the input silently).
//   actions   ShowWindowAsync / SetWindowPos(SWP_ASYNCWINDOWPOS) / WM_SYSCOMMAND SC_CLOSE (polite close only).
//   apps      Start menu .lnk catalogue (apps.h), launch by id via ShellExecuteExW on the shortcut.
//   stats     GetSystemTimes / GlobalMemoryStatusEx / GetTickCount64 / GetActiveProcessorCount; `load` is the
//             synthetic load average of remotewm/host/load.h (Windows has no run-queue load average).
//   awareness tray icon (tray.h) with a notification whenever a controller connects.
#pragma once
#include "win_util.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "apps.h"
#include "key_plan.h"
#include "remotewm/host/backend.h"
#include "remotewm/host/load.h"

namespace remotewm::host::win {

class Tray;
class PlaybackCapture;
class WindowCapture;

class WinBackend : public HostBackend {
public:
    WinBackend();
    ~WinBackend() override;
    // Installs the hooks and the tray icon. Must run on the engine thread (COM initialised STA there).
    bool init(std::string& error);
    // Invoked from the tray menu ("Show enrolment code"): returns the text to show.
    void setDiscoveryPort(std::uint16_t port);
    void setEnrolHandler(std::function<std::string()> handler) { enrolHandler_ = std::move(handler); }

    std::string agentName() const override;
    BackendCapabilities capabilities() const override;
    void wait(std::span<const WaitSocket> sockets, int timeoutMs) override;
    void wake() override;
    bool takeWindowsChanged() override;
    bool quitRequested() override { return quit_.load(); }
    void requestQuit() { quit_ = true; wake(); }

    seamless::DesktopSnapshot snapshot() override;
    seamless::Rect workArea() override;

    std::string focus(const seamless::RemoteWindow& w) override;
    std::string raise(const seamless::RemoteWindow& w) override;
    std::uint8_t sharingPermissions() const override;
    std::uint32_t clipboardSequence() const override;
    std::uint8_t clipboardFormat() const override;
    std::string readClipboard(std::uint32_t sequence, std::uint8_t format) override;
    bool writeClipboard(std::uint8_t format, const std::string& data) override;
    bool openWebLink(std::string_view url) override;
    void receiveMicrophone(std::string_view samples) override;
    std::string pollPlayback(bool enabled) override;
    std::string pollProcessPlayback(const seamless::RemoteWindow& w, bool& failed) override;
    std::string fileDropDirectory() const override;
    std::string dropFiles(const seamless::RemoteWindow& w, seamless::Point point,
                          const std::vector<std::string>& paths) override;
    std::vector<std::string> catchFileDrag(const seamless::RemoteWindow& w) override;
    std::string setAppVolume(const seamless::RemoteWindow& w, int percent) override;
    std::string muteApp(const seamless::RemoteWindow& w, bool mute) override;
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

    void stopWindowCapture() override;
    std::optional<CapturedWindow> captureWindow(const seamless::RemoteWindow& w) override;
    std::optional<seamless::CursorImage> cursorImage(std::uint32_t knownSerial) override;

    std::string pointer(const seamless::RemoteWindow& w, const seamless::PointerInput& in) override;
    std::string key(const seamless::RemoteWindow& w, const seamless::KeyInput& in) override;
    void releaseKeys() override;
    void releaseButtons() override;

    void controllersChanged(const std::vector<std::string>& names) override;

    // WinEvent hook entry (static trampoline target).
    void onWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild);

private:
    struct ProcInfo {
        std::wstring exePath;
        std::wstring appUserModelId;
        std::string exeName;   // "notepad"
        DWORD integrity = 0;   // SECURITY_MANDATORY_*_RID; 0xFFFFFFFF = unknown (assume higher)
        std::uint64_t seenAt = 0;
    };
    struct WinCache {
        bool hintsKnown = false;
        seamless::SizeHints hints;
        HICON icon = nullptr;
        std::uint32_t iconSerial = 0;
        std::uint64_t iconAt = 0;
        seamless::Rect lastRect;     // last non-minimised client rect (desktop coordinates)
        seamless::FrameExtents lastFrame;
        std::uint64_t seenAt = 0;
    };
    struct Held {
        std::uint32_t code = 0, keysym = 0;
        WORD vk = 0;
        bool extended = false;
    };

    HWND hwndOf(const seamless::RemoteWindow& w) const { return reinterpret_cast<HWND>(static_cast<std::uintptr_t>(w.id)); }
    bool liveTopLevel(HWND h) const;
    ProcInfo& procInfo(DWORD pid);
    bool higherIntegrity(HWND h);
    bool foreground(HWND h);
    void pumpBriefly(int ms);
    POINT toScreen(seamless::Point p) const { return POINT{p.x + origin_.x, p.y + origin_.y}; }
    void sendKey(WORD vk, bool down, bool extended);
    void sendMouse(DWORD flags, LONG x, LONG y, DWORD data);
    void moveTo(POINT screen);
    HKL targetLayout() const;
    std::string keyDown(HWND target, const seamless::KeyInput& in);
    // Spreads out bursts of injected keys before each one goes in (key_plan.h InputPacer).
    void pace(bool modifier, bool down);

    std::atomic<bool> changed_{true}, quit_{false};
    HANDLE wakeEvent_ = nullptr, netEvent_ = nullptr;
    std::vector<HWINEVENTHOOK> hooks_;
    std::shared_ptr<PlaybackCapture> playbackCapture_;
    std::unique_ptr<Tray> tray_;
    std::function<std::string()> enrolHandler_;
    POINT origin_{0, 0};  // virtual screen top-left in screen coordinates
    struct Playback { int level = 0; bool muted = true; };
    std::map<DWORD, Playback> playback_;
    std::uint64_t nextPlaybackPoll_ = 0;
    std::string controlPlayback(const seamless::RemoteWindow& w, int level, bool mute);
    std::map<DWORD, ProcInfo> procs_;
    std::map<HWND, WinCache> cache_;
    DWORD selfIntegrity_ = 0;
    DWORD selfPid_ = 0;
    AppCatalogue catalogue_;
    SyntheticLoad load_;
    std::unique_ptr<WindowCapture> accelerated_;
    // capture scratch
    HDC memDc_ = nullptr;
    HBITMAP dib_ = nullptr;
    void* dibBits_ = nullptr;
    int dibW_ = 0, dibH_ = 0;
    // input state
    std::vector<Held> held_;
    std::uint32_t buttons_ = 0;  // protocol button bits held
    InputPacer pacer_;
    HCURSOR lastCursor_ = nullptr;
};

}  // namespace remotewm::host::win
