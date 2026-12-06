#include "remotewm/kwin/wayland_client.h"

#include <dirent.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "fake-input-client-protocol.h"
#include "zkde-screencast-unstable-v1-client-protocol.h"

namespace remotewm::kwin {

namespace {
constexpr std::size_t kMaxKeymapBytes = 1u << 20;

std::string firstWaylandSocket() {
    const char* rt = std::getenv("XDG_RUNTIME_DIR");
    if (!rt || !*rt)
        return {};
    std::string best;
    if (DIR* d = ::opendir(rt)) {
        while (const dirent* e = ::readdir(d)) {
            const std::string n = e->d_name;
            if (n.rfind("wayland-", 0) == 0 && n.find('.') == std::string::npos && (best.empty() || n < best))
                best = n;
        }
        ::closedir(d);
    }
    return best;
}
}  // namespace

// Listener tables live in a struct the class befriends so the callbacks can touch its members.
struct WaylandListeners {
    static void outputGeometry(void* data, wl_output*, std::int32_t x, std::int32_t y, std::int32_t, std::int32_t,
                               std::int32_t, const char*, const char*, std::int32_t) {
        auto* o = static_cast<Output*>(data);
        o->x = x;
        o->y = y;
    }
    static void outputMode(void* data, wl_output*, std::uint32_t flags, std::int32_t w, std::int32_t h, std::int32_t) {
        auto* o = static_cast<Output*>(data);
        if (flags & WL_OUTPUT_MODE_CURRENT) {
            o->modeWidth = w;
            o->modeHeight = h;
        }
    }
    static void outputDone(void* data, wl_output*) { static_cast<Output*>(data)->done = true; }
    static void outputScale(void* data, wl_output*, std::int32_t factor) {
        static_cast<Output*>(data)->scale = factor > 0 ? factor : 1;
    }
    static void outputName(void* data, wl_output*, const char* name) {
        static_cast<Output*>(data)->name = name ? name : "";
    }
    static void outputDescription(void*, wl_output*, const char*) {}

    static void keymap(void* data, wl_keyboard*, std::uint32_t format, std::int32_t fd, std::uint32_t size) {
        auto* c = static_cast<WaylandClient*>(data);
        if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0 && size <= kMaxKeymapBytes) {
            void* p = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (p != MAP_FAILED) {
                const char* s = static_cast<const char*>(p);
                c->keymap_.assign(s, ::strnlen(s, size));
                ++c->keymapSerial_;
                ::munmap(p, size);
            }
        }
        ::close(fd);
    }
    static void enter(void*, wl_keyboard*, std::uint32_t, wl_surface*, wl_array*) {}
    static void leave(void*, wl_keyboard*, std::uint32_t, wl_surface*) {}
    static void key(void*, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {}
    static void modifiers(void*, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                          std::uint32_t) {}
    static void repeat(void*, wl_keyboard*, std::int32_t, std::int32_t) {}

    static void seatCapabilities(void* data, wl_seat* seat, std::uint32_t caps) {
        auto* c = static_cast<WaylandClient*>(data);
        if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !c->keyboard_) {
            c->keyboard_ = wl_seat_get_keyboard(seat);
            static const wl_keyboard_listener kl = {keymap, enter, leave, key, modifiers, repeat};
            wl_keyboard_add_listener(c->keyboard_, &kl, c);
        }
    }
    static void seatName(void*, wl_seat*, const char*) {}
};

namespace {
const wl_output_listener kOutputListener = {
    WaylandListeners::outputGeometry, WaylandListeners::outputMode, WaylandListeners::outputDone,
    WaylandListeners::outputScale,    WaylandListeners::outputName, WaylandListeners::outputDescription,
};
const wl_seat_listener kSeatListener = {WaylandListeners::seatCapabilities, WaylandListeners::seatName};
const zkde_screencast_stream_unstable_v1_listener kStreamListener = {
    ScreencastStream::onClosed, ScreencastStream::onCreated, ScreencastStream::onFailed};
}  // namespace

// ---- ScreencastStream -------------------------------------------------------------------------------------------

ScreencastStream::~ScreencastStream() {
    if (stream_) {
        if (state_ == State::Closed)
            zkde_screencast_stream_unstable_v1_destroy(stream_);  // the compositor already ended it
        else
            zkde_screencast_stream_unstable_v1_close(stream_);
        if (display_)
            wl_display_flush(display_);
    }
}
void ScreencastStream::onClosed(void* data, zkde_screencast_stream_unstable_v1*) {
    static_cast<ScreencastStream*>(data)->state_ = State::Closed;
}
void ScreencastStream::onCreated(void* data, zkde_screencast_stream_unstable_v1*, std::uint32_t node) {
    auto* s = static_cast<ScreencastStream*>(data);
    s->node_ = node;
    s->state_ = State::Ready;
}
void ScreencastStream::onFailed(void* data, zkde_screencast_stream_unstable_v1*, const char* error) {
    auto* s = static_cast<ScreencastStream*>(data);
    s->error_ = error ? std::string(error).substr(0, 200) : std::string("failed");
    s->state_ = State::Failed;
}

// ---- WaylandClient ----------------------------------------------------------------------------------------------

std::unique_ptr<WaylandClient> WaylandClient::connect(const std::string& display, std::string& error) {
    std::string name = display;
    if (name.empty() || name == "wayland") {
        const char* env = std::getenv("WAYLAND_DISPLAY");
        name = env && *env ? env : firstWaylandSocket();
    }
    if (name.empty()) {
        error = "no Wayland display (WAYLAND_DISPLAY unset and no wayland-N socket in XDG_RUNTIME_DIR)";
        return nullptr;
    }
    std::unique_ptr<WaylandClient> c(new WaylandClient());
    c->display_ = wl_display_connect(name.c_str());
    if (!c->display_) {
        error = "cannot connect to Wayland display " + name + ": " + std::strerror(errno);
        return nullptr;
    }
    c->registry_ = wl_display_get_registry(c->display_);
    static const wl_registry_listener rl = {onGlobal, onGlobalRemove};
    wl_registry_add_listener(c->registry_, &rl, c.get());
    // Globals, then the outputs' / seat's first events, then the keymap.
    for (int i = 0; i < 3; ++i)
        if (wl_display_roundtrip(c->display_) < 0) {
            error = "Wayland roundtrip failed";
            return nullptr;
        }
    return c;
}

WaylandClient::~WaylandClient() {
    if (!display_)
        return;
    for (auto& o : outputs_)
        if (o->output)
            wl_output_destroy(o->output);
    if (keyboard_)
        wl_keyboard_destroy(keyboard_);
    if (seat_)
        wl_seat_destroy(seat_);
    if (fakeInput_) {
        if (fakeInputVersion_ >= 5)
            org_kde_kwin_fake_input_destroy(fakeInput_);
        else
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(fakeInput_));
    }
    if (screencast_) {
        zkde_screencast_unstable_v1_destroy(screencast_);
    }
    if (registry_)
        wl_registry_destroy(registry_);
    wl_display_flush(display_);
    wl_display_disconnect(display_);
}

void WaylandClient::onGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* interface,
                             std::uint32_t version) {
    auto* c = static_cast<WaylandClient*>(data);
    const std::string_view iface = interface;
    if (iface == wl_output_interface.name) {
        auto o = std::make_unique<Output>();
        o->globalName = name;
        o->output = static_cast<wl_output*>(wl_registry_bind(reg, name, &wl_output_interface, std::min(version, 4u)));
        wl_output_add_listener(o->output, &kOutputListener, o.get());
        c->outputs_.push_back(std::move(o));
        c->outputsChanged_ = true;
    } else if (iface == wl_seat_interface.name && !c->seat_) {
        c->seat_ = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 5u)));
        wl_seat_add_listener(c->seat_, &kSeatListener, c);
    } else if (iface == org_kde_kwin_fake_input_interface.name && !c->fakeInput_) {
        c->fakeInputVersion_ = std::min(version, 6u);
        c->fakeInput_ = static_cast<org_kde_kwin_fake_input*>(
            wl_registry_bind(reg, name, &org_kde_kwin_fake_input_interface, c->fakeInputVersion_));
    } else if (iface == zkde_screencast_unstable_v1_interface.name && !c->screencast_) {
        c->screencastVersion_ = std::min(version, 5u);
        c->screencast_ = static_cast<zkde_screencast_unstable_v1*>(
            wl_registry_bind(reg, name, &zkde_screencast_unstable_v1_interface, c->screencastVersion_));
    }
}

void WaylandClient::onGlobalRemove(void* data, wl_registry*, std::uint32_t name) {
    auto* c = static_cast<WaylandClient*>(data);
    auto it = std::find_if(c->outputs_.begin(), c->outputs_.end(), [&](auto& o) { return o->globalName == name; });
    if (it != c->outputs_.end()) {
        if ((*it)->output)
            wl_output_destroy((*it)->output);
        c->outputs_.erase(it);
        c->outputsChanged_ = true;
    }
}

const Output* WaylandClient::outputByName(const std::string& name) const {
    for (const auto& o : outputs_)
        if (o->name == name)
            return o.get();
    return nullptr;
}

bool WaylandClient::takeOutputsChanged() {
    const bool c = outputsChanged_;
    outputsChanged_ = false;
    return c;
}

int WaylandClient::fd() const {
    return display_ ? wl_display_get_fd(display_) : -1;
}

void WaylandClient::markDead() {
    dead_ = true;
}

bool WaylandClient::prepare() {
    if (dead_)
        return false;
    if (wl_display_dispatch_pending(display_) < 0 || (wl_display_flush(display_) < 0 && errno != EAGAIN)) {
        markDead();
        return false;
    }
    return true;
}

bool WaylandClient::readAndDispatch() {
    if (dead_)
        return false;
    if (wl_display_dispatch(display_) < 0) {
        markDead();
        return false;
    }
    return true;
}

bool WaylandClient::roundtrip() {
    if (dead_ || wl_display_roundtrip(display_) < 0) {
        markDead();
        return false;
    }
    return true;
}

bool WaylandClient::flush() {
    if (dead_)
        return false;
    if (wl_display_flush(display_) < 0 && errno != EAGAIN) {
        markDead();
        return false;
    }
    return true;
}

std::unique_ptr<ScreencastStream> WaylandClient::streamWindow(const std::string& uuid, PointerMode mode) {
    if (!screencast_)
        return nullptr;
    std::unique_ptr<ScreencastStream> s(new ScreencastStream());
    s->display_ = display_;
    s->stream_ = zkde_screencast_unstable_v1_stream_window(screencast_, uuid.c_str(), static_cast<std::uint32_t>(mode));
    zkde_screencast_stream_unstable_v1_add_listener(s->stream_, &kStreamListener, s.get());
    flush();
    return s;
}

std::unique_ptr<ScreencastStream> WaylandClient::streamOutput(const Output& output, PointerMode mode) {
    if (!screencast_ || !output.output)
        return nullptr;
    std::unique_ptr<ScreencastStream> s(new ScreencastStream());
    s->display_ = display_;
    s->stream_ =
        zkde_screencast_unstable_v1_stream_output(screencast_, output.output, static_cast<std::uint32_t>(mode));
    zkde_screencast_stream_unstable_v1_add_listener(s->stream_, &kStreamListener, s.get());
    flush();
    return s;
}

std::unique_ptr<ScreencastStream> WaylandClient::streamRegion(std::int32_t x, std::int32_t y, std::int32_t width,
                                                              std::int32_t height, double scale, PointerMode mode) {
    if (!screencast_ || screencastVersion_ < 3 || width <= 0 || height <= 0)
        return nullptr;
    std::unique_ptr<ScreencastStream> s(new ScreencastStream());
    s->display_ = display_;
    s->stream_ = zkde_screencast_unstable_v1_stream_region(
        screencast_, x, y, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
        wl_fixed_from_double(scale > 0 ? scale : 1.0), static_cast<std::uint32_t>(mode));
    zkde_screencast_stream_unstable_v1_add_listener(s->stream_, &kStreamListener, s.get());
    flush();
    return s;
}

std::unique_ptr<ScreencastStream> WaylandClient::streamVirtualOutput(const std::string& name,
                                                                     const std::string& description, std::int32_t width,
                                                                     std::int32_t height, double scale,
                                                                     PointerMode mode) {
    if (!screencast_ || screencastVersion_ < 2)
        return nullptr;
    std::unique_ptr<ScreencastStream> s(new ScreencastStream());
    s->display_ = display_;
    const wl_fixed_t fixedScale = wl_fixed_from_double(scale > 0 ? scale : 1.0);
    if (screencastVersion_ >= 4)
        s->stream_ = zkde_screencast_unstable_v1_stream_virtual_output_with_description(
            screencast_, name.c_str(), description.c_str(), width, height, fixedScale,
            static_cast<std::uint32_t>(mode));
    else
        s->stream_ = zkde_screencast_unstable_v1_stream_virtual_output(screencast_, name.c_str(), width, height,
                                                                       fixedScale, static_cast<std::uint32_t>(mode));
    zkde_screencast_stream_unstable_v1_add_listener(s->stream_, &kStreamListener, s.get());
    flush();
    return s;
}

void WaylandClient::authenticate(const std::string& application, const std::string& reason) {
    if (fakeInput_)
        org_kde_kwin_fake_input_authenticate(fakeInput_, application.c_str(), reason.c_str());
}
void WaylandClient::pointerMotionAbsolute(double x, double y) {
    if (fakeInput_ && fakeInputVersion_ >= 3)
        org_kde_kwin_fake_input_pointer_motion_absolute(fakeInput_, wl_fixed_from_double(x), wl_fixed_from_double(y));
}
void WaylandClient::button(std::uint32_t linuxButton, bool pressed) {
    if (fakeInput_)
        org_kde_kwin_fake_input_button(fakeInput_, linuxButton,
                                       pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
}
void WaylandClient::axis(std::uint32_t axis, double value) {
    if (fakeInput_)
        org_kde_kwin_fake_input_axis(fakeInput_, axis, wl_fixed_from_double(value));
}
void WaylandClient::key(std::uint32_t evdevCode, bool pressed) {
    if (fakeInput_ && fakeInputVersion_ >= 4)
        org_kde_kwin_fake_input_keyboard_key(fakeInput_, evdevCode,
                                             pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
}
void WaylandClient::keysym(std::uint32_t sym, bool pressed) {
    if (fakeInput_ && fakeInputVersion_ >= 6)
        org_kde_kwin_fake_input_keyboard_keysym(
            fakeInput_, sym, pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
}

}  // namespace remotewm::kwin
