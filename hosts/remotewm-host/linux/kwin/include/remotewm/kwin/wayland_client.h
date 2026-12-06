// Wayland client for KWin's privileged globals (ADR 0015): zkde_screencast_unstable_v1 (PipeWire streams of a window,
// an output or a virtual output) and org_kde_kwin_fake_input (pointer / keyboard injection), plus the outputs and the
// seat's keymap.
//
// KWin hands these two globals only to a client whose executable is named in an installed desktop file with
// `X-KDE-Wayland-Interfaces=` (KWin: wayland_server.cpp, KWinDisplay::allowInterface); without it they are simply
// absent from the registry and hasScreencast() / hasFakeInput() say so. No consent dialog is involved.
//
// THREADING: one WaylandClient per thread. The owner integrates fd() into its poll loop:
//     client.prepare();                 // dispatch what is queued, flush requests
//     poll(... client.fd() POLLIN ...);
//     if (readable) client.readAndDispatch();
// A second thread (e.g. the stream sender's input thread) opens its own connection.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct wl_display;
struct wl_registry;
struct wl_output;
struct wl_seat;
struct wl_keyboard;
struct org_kde_kwin_fake_input;
struct zkde_screencast_unstable_v1;
struct zkde_screencast_stream_unstable_v1;

namespace remotewm::kwin {

// zkde_screencast_unstable_v1.pointer
enum class PointerMode : std::uint32_t { Hidden = 1, Embedded = 2, Metadata = 4 };

struct Output {
    std::uint32_t globalName = 0;
    wl_output* output = nullptr;
    std::string name;                            // connector name ("Virtual-1", "HDMI-A-1"), wl_output v4
    std::int32_t x = 0, y = 0;                   // position in the compositor space (wl_output.geometry)
    std::int32_t modeWidth = 0, modeHeight = 0;  // current mode, pixels
    std::int32_t scale = 1;                      // integer buffer scale (fractional scales round up)
    bool done = false;
};

// One zkde_screencast stream: KWin answers `created(node)` with the PipeWire node to connect to, or `failed`.
class ScreencastStream {
public:
    enum class State { Pending, Ready, Failed, Closed };
    ~ScreencastStream();
    ScreencastStream(const ScreencastStream&) = delete;
    ScreencastStream& operator=(const ScreencastStream&) = delete;
    State state() const noexcept { return state_; }
    std::uint32_t node() const noexcept { return node_; }
    const std::string& error() const noexcept { return error_; }  // KWin's (translated) reason for Failed

    // zkde_screencast_stream_unstable_v1 listener trampolines (internal).
    static void onClosed(void*, zkde_screencast_stream_unstable_v1*);
    static void onCreated(void*, zkde_screencast_stream_unstable_v1*, std::uint32_t node);
    static void onFailed(void*, zkde_screencast_stream_unstable_v1*, const char* error);

private:
    friend class WaylandClient;
    ScreencastStream() = default;
    zkde_screencast_stream_unstable_v1* stream_ = nullptr;
    wl_display* display_ = nullptr;
    State state_ = State::Pending;
    std::uint32_t node_ = 0;
    std::string error_;
};

class WaylandClient {
public:
    // `display`: a socket name ("wayland-0"), an absolute socket path, or "" / "wayland" = $WAYLAND_DISPLAY, else the
    // first wayland-N socket in $XDG_RUNTIME_DIR. Returns nullptr with `error` set when no compositor answers.
    static std::unique_ptr<WaylandClient> connect(const std::string& display, std::string& error);
    ~WaylandClient();
    WaylandClient(const WaylandClient&) = delete;
    WaylandClient& operator=(const WaylandClient&) = delete;

    int fd() const;
    // Dispatches queued events and flushes requests; false once the connection is gone.
    bool prepare();
    // Reads and dispatches events (call when fd() is readable); false once the connection is gone.
    bool readAndDispatch();
    bool roundtrip();
    bool connected() const noexcept { return !dead_; }

    // ---- globals --------------------------------------------------------------------------------------------
    bool hasScreencast() const noexcept { return screencast_ != nullptr; }
    bool hasFakeInput() const noexcept { return fakeInput_ != nullptr; }
    std::uint32_t screencastVersion() const noexcept { return screencastVersion_; }
    std::uint32_t fakeInputVersion() const noexcept { return fakeInputVersion_; }
    const std::vector<std::unique_ptr<Output>>& outputs() const noexcept { return outputs_; }
    const Output* outputByName(const std::string& name) const;
    // True once after the set of outputs or one of them changed.
    bool takeOutputsChanged();
    // The seat keyboard's XKB keymap (text v1 format) and a serial that changes with it ("" until known).
    const std::string& keymap() const noexcept { return keymap_; }
    std::uint32_t keymapSerial() const noexcept { return keymapSerial_; }

    // ---- screencast -----------------------------------------------------------------------------------------
    // nullptr when the global is missing (or the version is too old for virtual outputs: v2).
    std::unique_ptr<ScreencastStream> streamWindow(const std::string& uuid, PointerMode mode);
    std::unique_ptr<ScreencastStream> streamOutput(const Output& output, PointerMode mode);
    // A rectangle of the compositor space in LOGICAL coordinates (v3), rendered at `scale`.
    std::unique_ptr<ScreencastStream> streamRegion(std::int32_t x, std::int32_t y, std::int32_t width,
                                                   std::int32_t height, double scale, PointerMode mode);
    // A virtual output of `width` x `height` LOGICAL pixels that exists while the stream does (headless machines).
    std::unique_ptr<ScreencastStream> streamVirtualOutput(const std::string& name, const std::string& description,
                                                          std::int32_t width, std::int32_t height, double scale,
                                                          PointerMode mode);

    // ---- fake input (all no-ops without the global) ---------------------------------------------------------
    void authenticate(const std::string& application, const std::string& reason);
    // Compositor (logical) coordinates.
    void pointerMotionAbsolute(double x, double y);
    void button(std::uint32_t linuxButton, bool pressed);  // BTN_LEFT ...
    void axis(std::uint32_t axis, double value);           // 0 vertical, 1 horizontal; value in wl_pointer units
    void key(std::uint32_t evdevCode, bool pressed);       // v4+
    bool canKeysym() const noexcept { return fakeInputVersion_ >= 6; }
    void keysym(std::uint32_t keysym, bool pressed);  // v6+: KWin finds the key in its own keymap
    bool flush();

private:
    WaylandClient() = default;
    static void onGlobal(void*, wl_registry*, std::uint32_t name, const char* interface, std::uint32_t version);
    static void onGlobalRemove(void*, wl_registry*, std::uint32_t name);
    void markDead();

    wl_display* display_ = nullptr;
    wl_registry* registry_ = nullptr;
    wl_seat* seat_ = nullptr;
    wl_keyboard* keyboard_ = nullptr;
    org_kde_kwin_fake_input* fakeInput_ = nullptr;
    zkde_screencast_unstable_v1* screencast_ = nullptr;
    std::uint32_t screencastVersion_ = 0, fakeInputVersion_ = 0;
    std::vector<std::unique_ptr<Output>> outputs_;
    bool outputsChanged_ = true;
    std::string keymap_;
    std::uint32_t keymapSerial_ = 0;
    bool dead_ = false;

    friend struct WaylandListeners;
};

}  // namespace remotewm::kwin
