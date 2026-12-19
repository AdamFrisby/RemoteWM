// remotewm-host platform backend interface (ADR 0011, tier 1).
//
// remotewm-host = the companion server side (enrolment, mTLS with pinned keys, scopes, tunnels) + the seamless agent
// protocol v3 engine (ADR 0009/0010, wire spec of record: remotewm/seamless/protocol.h), both portable, on top of ONE
// platform backend per OS that implements this interface:
//
//   hosts/remotewm-host/windows   Win32 (EnumWindows + WinEvent hooks, PrintWindow, SendInput, Start-menu .lnk)
//   hosts/remotewm-host/macos     ScreenCaptureKit, CGEvent, AX, NSWorkspace (implemented, unverified on a Mac)
//   hosts/remotewm-host/linux     KWin (KDE Plasma Wayland): KWin script, zkde_screencast + PipeWire, fake_input (ADR 0015)
//   hosts/remotewm-host/common/tests/fake_backend.h   in-memory backend driving the protocol end to end in tests
//
// What stays portable (and must NOT be re-implemented per OS): controllers and their limits, protocol parsing and
// encoding, presence, focus attribution (focus_owner / focus_client), input arbitration between clients
// (InputArbiter: who holds keys / buttons, pointer_busy), stream tiers, frame pacing, keyframes, generations,
// change detection by tile hashing when the OS has no damage events, frame encoding and flow control, the
// app-catalogue paging, stats subscriptions, the "agent maximised" emulation for small client work areas, and
// everything the companion does.
//
// THREADING: every method except wake() is called on ONE thread, the engine thread, which is also the thread
// that calls wait(). On Windows that thread owns the WinEvent hooks and the tray icon, so wait() pumps the
// thread's message queue. wake() may be called from any thread.
//
// ERRORS: window requests return "" for success ("request delivered"; the effect shows up in the next
// snapshot) or a protocol error token: "not_found", "unsupported", "unmanaged_window", "not_viewable",
// "focus_failed", "elevated_window" (Windows UIPI: the target runs at a higher integrity level than remotewm-host and
// cannot be driven from it), "busy", "exec_failed", "unknown_app", "no_icon". Unknown tokens reach the
// controller verbatim, so keep them short [a-z_]+.
//
// SECURITY: everything a backend receives here has been parsed and range-checked by the engine (window ids are
// ids the backend itself reported in its last snapshot, app ids are validDesktopId()). A backend never builds a
// command line, path or shell string from request data: launch() takes a catalogue id that the backend maps to
// an entry it enumerated itself. Backends never log key contents, window titles or pixels.
#pragma once
#include "remotewm/seamless/desktop_channel.h"
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/seamless/frame_codec.h"
#include "remotewm/seamless/protocol.h"
#include "remotewm/seamless/types.h"

namespace remotewm::host {

// A platform socket handle (SOCKET on Windows, a file descriptor elsewhere) as an integer.
using SocketHandle = std::intptr_t;
inline constexpr SocketHandle kInvalidSocket = -1;

// A controller connection the engine wants to hear about in wait().
struct WaitSocket {
    SocketHandle socket = kInvalidSocket;
    bool read = true;
    bool write = false;
};

// Static facts about the backend; read once when the engine starts (and for every hello).
struct BackendCapabilities {
    bool appAudio = false;
    bool desktopChannel = false;
    bool processPlayback = false;
    bool processPlaybackOnly = false;  // require an explicit window, never capture the desktop
    bool microphoneSink = false;
    bool webLinks = false;
    // Window requests that exist on this platform (the hello caps are derived from these).
    bool focus = false, raise = false, close = false, minimise = false, moveResize = false;
    bool nativeMaximise = false;  // maximise() / restore() map to the platform's own maximised state
    bool fullscreen = false;      // setFullscreen()
    bool occlusion = true;        // snapshot() is in true stacking order
    // Per-window capture; when false `captureUnavailable` says why (sent to controllers in hello_ack "reason").
    bool capture = false;
    std::string captureUnavailable;
    bool cursor = false;          // cursorImage()
    // Input injection; when false `inputUnavailable` says why.
    bool input = false;
    std::string inputUnavailable;
    bool icons = false, apps = false, stats = false;
};

// One captured window: its CLIENT AREA (what RemoteWindow::rect describes), not the decorations.
struct CapturedWindow {
    std::int32_t width = 0, height = 0;
    std::vector<std::uint8_t> bgra;      // width*height*4, rows top-down, bytes B,G,R,A
    bool premultipliedAlpha = false;     // false: the engine sends the window opaque (A forced to 0xFF)
    // Backends with real damage tracking (macOS SCK dirty rects) may report what changed since their previous
    // capture of this window; nullopt = unknown, the engine finds the changes by tile hashing.
    std::optional<std::vector<seamless::Rect>> damage;
};

// Cumulative CPU times of all CPUs, any unit (the engine only uses ratios).
struct CpuTimes {
    std::uint64_t busy = 0, total = 0;
    bool valid = false;
};

class HostBackend {
public:
    virtual ~HostBackend() = default;

    // ---- identity ------------------------------------------------------------------------------------------
    virtual std::string agentName() const = 0;  // hello "agent", e.g. "remotewm-host/0.1 (windows)"
    virtual BackendCapabilities capabilities() const = 0;

    // ---- event loop ----------------------------------------------------------------------------------------
    // Blocks until one of `sockets` is ready as asked, wake() is called, a platform event arrives (window
    // events, tray messages), or `timeoutMs` elapsed (0 = poll, never negative). Processes platform events.
    // Spurious returns are fine: the engine re-checks everything after every wait.
    virtual void wait(std::span<const WaitSocket> sockets, int timeoutMs) = 0;
    // Thread-safe: makes a concurrent or the next wait() return promptly.
    virtual void wake() = 0;
    // True once after something about the window list may have changed (created, destroyed, shown, hidden,
    // renamed, moved, restacked, focus, icon). The engine then calls snapshot() (coalesced, ~30 ms).
    virtual bool takeWindowsChanged() = 0;
    // True when the engine should stop (platform asked to quit: tray "Quit", logoff, WM_CLOSE).
    virtual bool quitRequested() { return false; }

    // ---- window model --------------------------------------------------------------------------------------
    // All top-level windows the controllers should know about, BOTTOM-TO-TOP, with:
    //   id (stable while the window lives, never 0), title, appId/wmClass/wmInstance, pid, rect (client area in
    //   desktop pixels), frame (decoration extents), state (mapped, minimised, maximised, fullscreen, focused,
    //   modal, overrideRedirect for menus/tooltips/popups, urgent), parent/transientFor, type, hints, iconSerial
    //   (0 = no icon, changes when the icon changes), desktopFile (catalogue id or "").
    // The engine fills `stacking`, `occluded` and `focusClient`. desktopWidth/Height = the desktop's size.
    virtual seamless::DesktopSnapshot snapshot() = 0;
    // The endpoint's usable area (desktop minus task bars) in desktop pixels.
    virtual seamless::Rect workArea() = 0;

    // ---- window requests (window = an entry of the last snapshot) -----------------------------------------
    virtual std::string focus(const seamless::RemoteWindow& w) = 0;     // also un-minimises
    virtual std::string raise(const seamless::RemoteWindow& w) = 0;
    virtual std::uint8_t sharingPermissions() const { return 0; }
    virtual std::uint32_t clipboardSequence() const { return 0; }
    virtual std::uint8_t clipboardFormat() const { return 0; }
    virtual std::string readClipboard(std::uint32_t, std::uint8_t) { return {}; }
    virtual bool writeClipboard(std::uint8_t, const std::string&) { return false; }
    virtual bool openWebLink(std::string_view) { return false; }
    virtual void receiveMicrophone(std::string_view) {}
    virtual std::string pollPlayback(bool) { return {}; }
    virtual std::string pollProcessPlayback(const seamless::RemoteWindow&, bool& failed) {
        failed = true;
        return {};
    }
    virtual std::string fileDropDirectory() const { return {}; }
    virtual std::string dropFiles(const seamless::RemoteWindow&, seamless::Point, const std::vector<std::string>&) {
        return "unsupported";
    }
    virtual std::vector<std::string> catchFileDrag(const seamless::RemoteWindow&) { return {}; }
    virtual std::string setAppVolume(const seamless::RemoteWindow&, int) { return "unsupported"; }
    virtual std::string muteApp(const seamless::RemoteWindow&, bool) { return "unsupported"; }
    virtual std::string close(const seamless::RemoteWindow& w) = 0;     // polite close only, never kill
    virtual std::string minimise(const seamless::RemoteWindow& w) = 0;
    virtual std::string maximise(const seamless::RemoteWindow& w) = 0;  // native maximise (nativeMaximise)
    virtual std::string restore(const seamless::RemoteWindow& w) = 0;   // native un-maximise
    virtual std::string setFullscreen(const seamless::RemoteWindow& w, bool on) = 0;
    // Sets the CLIENT AREA size (already constrained by the hints) and, when given, the client area's top-left
    // corner in desktop pixels. Leaves a natively maximised state first.
    virtual std::string setClientRect(const seamless::RemoteWindow& w, seamless::Size size,
                                      std::optional<seamless::Point> position) = 0;

    // ---- icons, catalogue, launch, statistics -------------------------------------------------------------
    // B,G,R,A non-premultiplied, at most Limits::maxIconExtent square (the engine sets req / id).
    virtual std::optional<seamless::WindowIcon> windowIcon(const seamless::RemoteWindow& w) = 0;
    // Every launchable entry. ids must satisfy seamless::validDesktopId() (end in ".desktop": the protocol's id
    // syntax, opaque to the controller); icons PNG or ARGB32 within the protocol caps. The engine pages it.
    virtual std::vector<seamless::AppEntry> appCatalogue() = 0;
    // Starts a catalogue entry by id ("unknown_app" / "exec_failed").
    virtual std::string launch(std::string_view appId) = 0;
    // Everything except cpuPercent and windows (computed by the engine from cpuTimes() and the model).
    virtual seamless::HostStats hostStats() = 0;
    virtual CpuTimes cpuTimes() = 0;

    // ---- capture --------------------------------------------------------------------------------------------
    // The window's current client-area pixels, or nullopt when they cannot be read right now (minimised,
    // being destroyed, a protected window).
    virtual void stopWindowCapture() {}
    virtual std::optional<CapturedWindow> captureWindow(const seamless::RemoteWindow& w) = 0;
    // The current pointer image when its serial differs from `knownSerial` (premultiplied B,G,R,A).
    virtual std::optional<seamless::CursorImage> cursorImage(std::uint32_t knownSerial) = 0;

    // ---- input ----------------------------------------------------------------------------------------------
    // Serialised and attributed by the engine (InputArbiter): when another client starts injecting, the engine
    // first calls releaseKeys()/releaseButtons(). Coordinates are window-local client-area pixels. A key-down
    // must not be injected unless the target is (or could be made) the foreground window ("focus_failed").
    virtual std::string pointer(const seamless::RemoteWindow& w, const seamless::PointerInput& in) = 0;
    virtual std::string key(const seamless::RemoteWindow& w, const seamless::KeyInput& in) = 0;
    virtual void releaseKeys() = 0;      // every key this backend holds down (ordinary keys first, modifiers last)
    virtual void releaseButtons() = 0;   // every pointer button this backend holds down

    // ---- awareness ------------------------------------------------------------------------------------------
    // The set of connected controllers changed (names are display names chosen by the controllers, sanitised).
    // Backends show it to the local user (tray icon / notification): input injection must never be invisible.
    virtual void controllersChanged(const std::vector<std::string>& names) { (void)names; }
};

}  // namespace remotewm::host
