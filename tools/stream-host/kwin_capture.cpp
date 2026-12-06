#include "kwin_capture.h"

#include <linux/input-event-codes.h>
#include <poll.h>
#include <time.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>

#include "remotewm/kwin/key_planner.h"
#include "remotewm/kwin/pipewire_capture.h"
#include "remotewm/kwin/wayland_client.h"

namespace remotewm::streamhost {

namespace {
std::uint64_t monoNs() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}
bool isOurVirtual(const std::string& name) {
    return name.rfind("Virtual-RemoteWM", 0) == 0;
}
}  // namespace

std::uint32_t evdevFromSet1(std::uint32_t sc) noexcept {
    const std::uint32_t make = sc & 0xff;
    if (sc & 0x200)
        return make == 0x1d ? KEY_PAUSE : 0;  // E1 1D 45 (Pause)
    if (!(sc & 0x100))
        return make >= 1 && make <= 0x58 ? make : 0;  // KEY_ESC (1) .. KEY_F12 (88) are set-1 make codes
    switch (make) {                                   // E0-prefixed
        case 0x1c:
            return KEY_KPENTER;
        case 0x1d:
            return KEY_RIGHTCTRL;
        case 0x35:
            return KEY_KPSLASH;
        case 0x37:
            return KEY_SYSRQ;
        case 0x38:
            return KEY_RIGHTALT;
        case 0x47:
            return KEY_HOME;
        case 0x48:
            return KEY_UP;
        case 0x49:
            return KEY_PAGEUP;
        case 0x4b:
            return KEY_LEFT;
        case 0x4d:
            return KEY_RIGHT;
        case 0x4f:
            return KEY_END;
        case 0x50:
            return KEY_DOWN;
        case 0x51:
            return KEY_PAGEDOWN;
        case 0x52:
            return KEY_INSERT;
        case 0x53:
            return KEY_DELETE;
        case 0x5b:
            return KEY_LEFTMETA;
        case 0x5c:
            return KEY_RIGHTMETA;
        case 0x5d:
            return KEY_COMPOSE;
        default:
            return 0;
    }
}

// ---- capture ------------------------------------------------------------------------------------------------------

struct KWinCapture::Impl {
    std::unique_ptr<kwin::WaylandClient> wl;
    std::unique_ptr<kwin::PipeWireLoop> pw;
    std::unique_ptr<kwin::ScreencastStream> sc;
    std::unique_ptr<kwin::PipeWireStream> stream;
    std::string outputName;
    Geometry geo;
    bool virtualOutput = false;
    std::int32_t lastW = 0, lastH = 0;
    bool geometryChanged = false;
    std::atomic<bool>* ended = nullptr;
};

KWinCapture::KWinCapture() : impl_(std::make_unique<Impl>()) {}
KWinCapture::~KWinCapture() = default;

Result<std::unique_ptr<KWinCapture>> KWinCapture::open(const std::string& display, std::atomic<bool>* ended) {
    std::unique_ptr<KWinCapture> c(new KWinCapture());
    Impl& i = *c->impl_;
    i.ended = ended;
    std::string err;
    i.wl = kwin::WaylandClient::connect(display, err);
    if (!i.wl)
        return fail(ErrorCode::Unavailable, err);
    if (!i.wl->hasScreencast())
        return fail(
            ErrorCode::PermissionDenied,
            "KWin does not grant zkde_screencast_unstable_v1 to remotewm-stream-host (desktop file missing; run "
            "remotewm-wayland-agent install)");
    i.pw = kwin::PipeWireLoop::create(err);
    if (!i.pw)
        return fail(ErrorCode::Unavailable, err);
    // The output at the compositor origin (the primary one in practice); the agent's virtual output when it is the
    // only one; our own virtual output when KWin has none at all (headless, no agent).
    const kwin::Output* chosen = nullptr;
    for (const auto& o : i.wl->outputs())
        if (o->modeWidth > 0 && (!chosen || (o->x == 0 && o->y == 0 && !isOurVirtual(o->name))))
            chosen = o.get();
    if (chosen) {
        i.sc = i.wl->streamOutput(*chosen, kwin::PointerMode::Metadata);
        i.outputName = chosen->name;
        i.geo = {chosen->x, chosen->y, static_cast<double>(std::max(1, chosen->scale))};
    } else {
        i.sc = i.wl->streamVirtualOutput("RemoteWM-stream", "RemoteWM stream", 1920, 1080, 1.0,
                                         kwin::PointerMode::Metadata);
        i.outputName = "virtual";
        i.virtualOutput = true;
    }
    if (!i.sc)
        return fail(ErrorCode::Unavailable, "KWin screencast request failed");
    const std::uint64_t deadline = monoNs() + 5'000'000'000ull;
    while (i.sc->state() == kwin::ScreencastStream::State::Pending && monoNs() < deadline)
        if (!i.wl->roundtrip())
            break;
    if (i.sc->state() != kwin::ScreencastStream::State::Ready)
        return fail(ErrorCode::Unavailable, "KWin screencast failed: " + i.sc->error());
    i.stream = kwin::PipeWireStream::connect(*i.pw, i.sc->node(), "remotewm-stream-host", err);
    if (!i.stream)
        return fail(ErrorCode::Unavailable, err);
    // The sender needs the size before the first frame: wait for it.
    while (!i.stream->hasFrame() && !i.stream->failed() && monoNs() < deadline) {
        i.wl->prepare();
        pollfd p[2] = {{i.wl->fd(), POLLIN, 0}, {i.pw->fd(), POLLIN, 0}};
        ::poll(p, 2, 20);
        if (p[0].revents & POLLIN)
            i.wl->readAndDispatch();
        i.pw->iterate();
    }
    if (!i.stream->hasFrame())
        return fail(ErrorCode::Unavailable, "no frame from KWin's screencast" +
                                                (i.stream->failed() ? ": " + i.stream->error() : std::string()));
    if (i.virtualOutput) {  // the virtual output's place in the compositor space appears with its wl_output
        i.wl->roundtrip();
        for (const auto& o : i.wl->outputs())
            if (o->name.rfind("Virtual-RemoteWM-stream", 0) == 0)
                i.geo = {o->x, o->y, static_cast<double>(std::max(1, o->scale))};
    }
    i.lastW = i.stream->width();
    i.lastH = i.stream->height();
    c->frame_.assign(static_cast<std::size_t>(i.lastW) * i.lastH * 4, 0);
    c->damaged_ = true;
    c->firstDamageNs_ = monoNs();
    return c;
}

std::uint32_t KWinCapture::width() const {
    return static_cast<std::uint32_t>(impl_->lastW);
}
std::uint32_t KWinCapture::height() const {
    return static_cast<std::uint32_t>(impl_->lastH);
}
KWinCapture::Geometry KWinCapture::geometry() const {
    return impl_->geo;
}

bool KWinCapture::pump() {
    Impl& i = *impl_;
    i.wl->prepare();
    i.pw->iterate();
    const bool gone = !i.wl->connected() || i.sc->state() == kwin::ScreencastStream::State::Closed ||
                      i.sc->state() == kwin::ScreencastStream::State::Failed || i.stream->failed();
    if (gone && i.ended && !i.ended->exchange(true))
        std::fprintf(stderr, "remotewm-stream-host: KWin ended the screencast of %s\n", i.outputName.c_str());
    if (i.stream->frameSerial() != seenSerial_ && !damaged_) {
        damaged_ = true;
        firstDamageNs_ = i.stream->lastFrameNs() ? i.stream->lastFrameNs() : monoNs();
    }
    if (i.stream->width() != i.lastW || i.stream->height() != i.lastH)
        i.geometryChanged = true;
    return damaged_;
}

bool KWinCapture::geometryChanged() {
    Impl& i = *impl_;
    if (!i.geometryChanged)
        return false;
    i.geometryChanged = false;
    i.lastW = i.stream->width();
    i.lastH = i.stream->height();
    frame_.assign(static_cast<std::size_t>(i.lastW) * i.lastH * 4, 0);
    markAllDamaged();
    return true;
}

void KWinCapture::markAllDamaged() {
    allDamaged_ = true;
    if (!damaged_) {
        damaged_ = true;
        firstDamageNs_ = monoNs();
    }
}

std::vector<stream::Rect> KWinCapture::capture(bool& full) {
    Impl& i = *impl_;
    damaged_ = false;
    firstDamageNs_ = 0;
    seenSerial_ = i.stream->frameSerial();
    const auto& px = i.stream->pixels();
    if (i.stream->width() != i.lastW || i.stream->height() != i.lastH ||
        px.size() != static_cast<std::size_t>(i.lastW) * i.lastH * 4) {
        full = true;  // a resize is in flight; geometryChanged() restarts the encoder
        return {};
    }
    std::memcpy(frame_.data(), px.data(), px.size());
    auto damage = i.stream->takeDamage();
    if (allDamaged_ || !damage) {
        allDamaged_ = false;
        full = true;
        return {};
    }
    full = false;
    std::vector<stream::Rect> out;
    for (const auto& d : *damage) {
        const std::int32_t x0 = std::clamp(d.x, 0, i.lastW), y0 = std::clamp(d.y, 0, i.lastH);
        const std::int32_t x1 = std::clamp(d.x + d.w, 0, i.lastW), y1 = std::clamp(d.y + d.h, 0, i.lastH);
        if (x1 > x0 && y1 > y0)
            out.push_back({static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0),
                           static_cast<std::uint32_t>(x1 - x0), static_cast<std::uint32_t>(y1 - y0)});
    }
    if (out.empty())
        full = true;  // a new picture without usable damage
    return out;
}

std::optional<stream::CursorImage> KWinCapture::takeCursorShape() {
    const auto& c = impl_->stream->cursor();
    if (!c.present || c.shapeSerial == cursorShapeSent_ || c.width <= 0 || c.height <= 0)
        return std::nullopt;
    cursorShapeSent_ = c.shapeSerial;
    stream::CursorImage img;
    img.width = static_cast<std::uint16_t>(c.width);
    img.height = static_cast<std::uint16_t>(c.height);
    img.hotX = static_cast<std::uint16_t>(std::clamp(c.hotX, 0, c.width - 1));
    img.hotY = static_cast<std::uint16_t>(std::clamp(c.hotY, 0, c.height - 1));
    img.bgra = c.bgra;
    img.serial = c.shapeSerial;
    return img;
}

bool KWinCapture::pointer(std::int32_t& x, std::int32_t& y) {
    const auto& c = impl_->stream->cursor();
    if (!c.present || !c.visible)
        return false;
    x = c.x;
    y = c.y;
    return true;
}

bool KWinCapture::cursorVisible() const {
    const auto& c = impl_->stream->cursor();
    return !c.present || c.visible;
}

void KWinCapture::wait(std::uint64_t ns, const stream::Waker& waker) {
    Impl& i = *impl_;
    i.wl->prepare();
    pollfd p[3] = {{i.wl->fd(), POLLIN, 0}, {i.pw->fd(), POLLIN, 0}, {waker.fd(), POLLIN, 0}};
    const timespec ts{static_cast<time_t>(ns / 1'000'000'000ull), static_cast<long>(ns % 1'000'000'000ull)};
    ::ppoll(p, 3, &ts, nullptr);
    if (p[0].revents & POLLIN)
        i.wl->readAndDispatch();
    if (p[1].revents & POLLIN)
        i.pw->iterate();
}

std::string KWinCapture::describe() const {
    return "kwin-screencast " + impl_->outputName + " " + std::to_string(impl_->lastW) + "x" +
           std::to_string(impl_->lastH);
}

// ---- input --------------------------------------------------------------------------------------------------------

struct KWinInjector::Impl {
    std::unique_ptr<kwin::WaylandClient> wl;
    KWinCapture::Geometry geo;
    kwin::KeyPlanner planner;
    kwin::KeyInjector keys{planner};
    std::uint32_t keymapSerial = 0;
    std::uint32_t buttons = 0;
    std::set<std::uint32_t> heldCodes;  // evdev codes pressed by scancode
};

KWinInjector::KWinInjector() : impl_(std::make_unique<Impl>()) {}
KWinInjector::~KWinInjector() {
    releaseAll();
}

Result<std::unique_ptr<KWinInjector>> KWinInjector::open(const std::string& display, KWinCapture::Geometry geometry) {
    std::unique_ptr<KWinInjector> j(new KWinInjector());
    std::string err;
    j->impl_->wl = kwin::WaylandClient::connect(display, err);
    if (!j->impl_->wl)
        return fail(ErrorCode::Unavailable, err);
    if (!j->impl_->wl->hasFakeInput())
        return fail(ErrorCode::PermissionDenied, "KWin does not grant org_kde_kwin_fake_input to remotewm-stream-host");
    j->impl_->wl->authenticate("RemoteWM", "RemoteWM stream: remote control of this desktop");
    j->impl_->geo = geometry;
    return j;
}

void KWinInjector::handle(const stream::InputEvent& e) {
    Impl& i = *impl_;
    i.wl->prepare();  // keymap updates
    using stream::InputKind;
    switch (e.kind) {
        case InputKind::Key: {
            if (const std::uint32_t ev = evdevFromSet1(e.c)) {
                i.wl->key(ev, e.pressed);  // the endpoint's layout makes the character (RDP semantics)
                if (e.pressed)
                    i.heldCodes.insert(ev);
                else
                    i.heldCodes.erase(ev);
                break;
            }
            if (i.wl->keymapSerial() != i.keymapSerial) {
                i.keymapSerial = i.wl->keymapSerial();
                if (!i.planner.setKeymap(i.wl->keymap()))
                    i.planner.setKeymapNames("us");
            }
            std::vector<kwin::KeyAction> acts;
            i.keys.key(
                seamless::KeyInput(static_cast<std::uint32_t>(e.a), e.pressed, 0, static_cast<std::uint32_t>(e.b)),
                i.wl->canKeysym(), acts);
            for (const auto& a : acts) {
                if (a.kind == kwin::KeyAction::Kind::Key)
                    i.wl->key(a.value, a.down);
                else
                    i.wl->keysym(a.value, a.down);
            }
            break;
        }
        case InputKind::PointerAbs: {
            i.wl->pointerMotionAbsolute(i.geo.x + (e.a + 0.5) / i.geo.scale, i.geo.y + (e.b + 0.5) / i.geo.scale);
            // remotewm::v1::PointerButtonMask: 1 left, 2 right, 4 middle, 8 back, 16 forward
            static constexpr std::pair<std::uint32_t, std::uint32_t> map[] = {
                {1, BTN_LEFT}, {2, BTN_RIGHT}, {4, BTN_MIDDLE}, {8, BTN_SIDE}, {16, BTN_EXTRA}};
            for (auto [bit, btn] : map)
                if ((e.c ^ i.buttons) & bit)
                    i.wl->button(btn, (e.c & bit) != 0);
            i.buttons = e.c;
            break;
        }
        case InputKind::Wheel:
            // 120 per notch, positive dy = away from the user (scroll up); wl_pointer: positive = down / right.
            if (e.b != 0)
                i.wl->axis(0, -15.0 * e.b / 120.0);
            if (e.a != 0)
                i.wl->axis(1, 15.0 * e.a / 120.0);
            break;
        case InputKind::ReleaseAll:
            releaseAll();
            return;
    }
    i.wl->flush();
}

void KWinInjector::releaseAll() {
    Impl& i = *impl_;
    if (!i.wl)
        return;
    std::vector<kwin::KeyAction> acts;
    i.keys.releaseAll(acts);
    for (const auto& a : acts) {
        if (a.kind == kwin::KeyAction::Kind::Key)
            i.wl->key(a.value, false);
        else
            i.wl->keysym(a.value, false);
    }
    for (std::uint32_t c : i.heldCodes)
        i.wl->key(c, false);
    i.heldCodes.clear();
    static constexpr std::pair<std::uint32_t, std::uint32_t> map[] = {
        {1, BTN_LEFT}, {2, BTN_RIGHT}, {4, BTN_MIDDLE}, {8, BTN_SIDE}, {16, BTN_EXTRA}};
    for (auto [bit, btn] : map)
        if (i.buttons & bit)
            i.wl->button(btn, false);
    i.buttons = 0;
    i.wl->flush();
}

}  // namespace remotewm::streamhost
