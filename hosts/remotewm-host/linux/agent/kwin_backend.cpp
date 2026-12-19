#include "kwin_backend.h"

#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "remotewm/base/log.h"
#include "remotewm/seamless/desktop_channel.h"
#include "stats.h"

namespace remotewm::wayland_agent {

using seamless::RemoteWindow;

namespace {
constexpr const char* kLog = "wayland_agent";
constexpr std::uint64_t kCaptureIdleMs = 5000;  // a stream nobody read for this long is closed
constexpr std::size_t kMaxCaptures = 48;
constexpr std::uint64_t kFailedRetryMs = 3000;
constexpr int kActivateWaitMs = 400;
constexpr double kWheelStep = 15.0;               // wl_pointer axis units per wheel notch (libinput convention)
constexpr const char* kVirtualName = "RemoteWM";  // KWin names the output "Virtual-RemoteWM"

std::uint64_t nowMs() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000 + static_cast<std::uint64_t>(ts.tv_nsec) / 1000000;
}
std::uint32_t linuxButton(std::uint8_t b) {
    switch (b) {
        case 1:
            return BTN_LEFT;
        case 2:
            return BTN_MIDDLE;
        case 3:
            return BTN_RIGHT;
        case 8:
            return BTN_SIDE;
        case 9:
            return BTN_EXTRA;
        default:
            return 0;
    }
}
std::uint32_t fnv1a(const std::string& s) {
    std::uint32_t h = 2166136261u;
    for (unsigned char c : s)
        h = (h ^ c) * 16777619u;
    return h == 0 ? 1 : h;
}
bool contains(const kwin::RectF& r, double x, double y) {
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}
bool isOurVirtual(const std::string& outputName) {
    return outputName.rfind(std::string("Virtual-") + kVirtualName, 0) == 0;
}
}  // namespace

KWinBackend::KWinBackend() = default;

KWinBackend::~KWinBackend() {
    std::vector<kwin::KeyAction> out;
    keys_.releaseAll(out);
    inject(out);
    releaseButtons();
    captures_.clear();
    virtualOutput_.reset();
    if (bridge_)
        bridge_->notify("", "");
    for (int fd : launchReports_)
        ::close(fd);
    if (wakeFd_ >= 0)
        ::close(wakeFd_);
}

bool KWinBackend::init(VirtualOutputPolicy policy, std::string& error, bool shareAppAudio) {
    virtualPolicy_ = policy;
    wakeFd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    wl_ = kwin::WaylandClient::connect("", error);
    if (!wl_)
        return false;
    if (!wl_->hasScreencast() || !wl_->hasFakeInput())
        log::warn(kLog, "kwin.privileges_missing",
                  {{"screencast", wl_->hasScreencast() ? "yes" : "no"},
                   {"fake_input", wl_->hasFakeInput() ? "yes" : "no"},
                   {"hint", "install the desktop file (remotewm-wayland-agent install)"}});
    if (wl_->hasFakeInput())
        wl_->authenticate("RemoteWM", "Remote control of this desktop by enrolled RemoteWM controllers");
    std::string pwError;
    pw_ = kwin::PipeWireLoop::create(pwError);
    if (!pw_)
        log::warn(kLog, "pipewire.unavailable", {{"error", pwError}});
    else if (shareAppAudio)
        playback_ = std::make_unique<AppPlayback>(pw_->core());
    bridge_ = kwin::KWinBridge::start(error);
    if (!bridge_)
        return false;
    // The script answers with the first state right after it starts.
    bridge_->waitFor([&] { return bridge_->hasState(); }, 3000);
    refreshKeymap();
    manageVirtualOutput(nowMs());
    catalogue_.refresh();
    log::info(kLog, "started",
              {{"screencast", std::to_string(wl_->screencastVersion())},
               {"fake_input", std::to_string(wl_->fakeInputVersion())},
               {"windows", std::to_string(bridge_->state().windows.size())}});
    return true;
}

std::string KWinBackend::agentName() const {
    return "remotewm-wayland-agent/0.1 (kwin)";
}

host::BackendCapabilities KWinBackend::capabilities() const {
    host::BackendCapabilities c;
    c.focus = c.raise = c.close = c.minimise = c.moveResize = true;
    c.nativeMaximise = true;
    c.fullscreen = true;
    c.occlusion = true;
    c.capture = wl_ && wl_->hasScreencast() && pw_;
    if (!c.capture)
        c.captureUnavailable = !wl_ || !wl_->hasScreencast()
                                   ? "KWin does not grant zkde_screencast_unstable_v1 (desktop file missing)"
                                   : "PipeWire is not running";
    c.input = wl_ && wl_->hasFakeInput();
    if (!c.input)
        c.inputUnavailable = "KWin does not grant org_kde_kwin_fake_input (desktop file missing)";
    c.icons = c.apps = c.stats = true;
    c.desktopChannel = c.processPlayback = c.processPlaybackOnly = playback_ && c.input && c.capture;
    return c;
}

std::uint8_t KWinBackend::sharingPermissions() const {
    return playback_ && pw_->connected() && bridge_ && bridge_->hasState() && !bridge_->screenLocked() && !quit_
               ? seamless::DesktopPacket::sound : 0;
}

std::string KWinBackend::pollPlayback(bool) {
    // Only the selected application's playback may be shared.
    if (playback_)
        playback_->stop();
    return {};
}

std::string KWinBackend::pollProcessPlayback(const seamless::RemoteWindow& w, bool& failed) {
    const auto* current = kwinWindow(w);
    if (!sharingPermissions() || !w.pid || !current || current->pid != w.pid) {
        failed = true;
        return pollPlayback(false);
    }
    return playback_->poll(w.pid, failed);
}

double KWinBackend::scale() const {
    return bridge_ ? kwin::desktopScale(bridge_->state()) : 1.0;
}

// ---- event loop ------------------------------------------------------------------------------------------------

void KWinBackend::pumpWayland() {
    if (wl_ && !wl_->prepare()) {
        log::error(kLog, "wayland.lost", {});
        quit_ = true;
    }
}

void KWinBackend::wait(std::span<const host::WaitSocket> sockets, int timeoutMs) {
    pumpWayland();
    std::vector<pollfd> fds;
    fds.reserve(sockets.size() + 4);
    for (const auto& s : sockets)
        fds.push_back(
            {static_cast<int>(s.socket), static_cast<short>((s.read ? POLLIN : 0) | (s.write ? POLLOUT : 0)), 0});
    const std::size_t base = fds.size();
    fds.push_back({wakeFd_, POLLIN, 0});
    fds.push_back({wl_ ? wl_->fd() : -1, POLLIN, 0});
    fds.push_back({pw_ ? pw_->fd() : -1, POLLIN, 0});
    fds.push_back({bridge_ ? bridge_->fd() : -1, bridge_ ? bridge_->pollEvents() : static_cast<short>(0), 0});
    int timeout = timeoutMs;
    if (bridge_) {
        const int bt = bridge_->timeoutMs();
        if (bt >= 0 && (timeout < 0 || bt < timeout))
            timeout = bt;
    }
    ::poll(fds.data(), fds.size(), timeout);
    if (fds[base].revents & POLLIN) {
        std::uint64_t v = 0;
        (void)!::read(wakeFd_, &v, sizeof v);
    }
    if (wl_ && (fds[base + 1].revents & (POLLIN | POLLHUP | POLLERR)) && !wl_->readAndDispatch()) {
        log::error(kLog, "wayland.lost", {});
        quit_ = true;
    }
    if (pw_)
        pw_->iterate();
    if (bridge_) {
        if (!bridge_->process()) {
            log::error(kLog, "dbus.lost", {});
            quit_ = true;
        }
        if (bridge_->takeChanged())
            changed_ = true;
        if (bridge_->screenLocked() != wasLocked_) {
            wasLocked_ = bridge_->screenLocked();
            if (wasLocked_) {
                pollPlayback(false);
                std::vector<kwin::KeyAction> out;
                keys_.releaseAll(out);
                inject(out);
                releaseButtons();
            }
        }
    }
    const std::uint64_t now = nowMs();
    if (now - lastPrune_ >= 1000) {
        lastPrune_ = now;
        pruneCaptures(now);
        manageVirtualOutput(now);
        refreshKeymap();
        for (auto it = launchReports_.begin(); it != launchReports_.end();) {
            const int r = agent::AppCatalogue::launchOutcome(*it);
            if (r < 0) {
                ++it;
                continue;
            }
            if (r == 0)
                log::warn(kLog, "launch.exec_failed", {});
            ::close(*it);
            it = launchReports_.erase(it);
        }
    }
}

void KWinBackend::wake() {
    if (wakeFd_ >= 0) {
        const std::uint64_t one = 1;
        (void)!::write(wakeFd_, &one, sizeof one);
    }
}

void KWinBackend::refreshKeymap() {
    if (!wl_ || wl_->keymapSerial() == keymapSerial_)
        return;
    keymapSerial_ = wl_->keymapSerial();
    if (!planner_.setKeymap(wl_->keymap())) {
        log::warn(kLog, "keymap.unusable", {});
        planner_.setKeymapNames("us");
    }
}

void KWinBackend::manageVirtualOutput(std::uint64_t now) {
    if (!wl_ || virtualPolicy_.mode == VirtualOutputPolicy::Mode::Off || !wl_->hasScreencast())
        return;
    bool other = false;
    for (const auto& o : wl_->outputs())
        if (!isOurVirtual(o->name) && o->modeWidth > 0)
            other = true;
    if (virtualOutput_ && virtualOutput_->state() != kwin::ScreencastStream::State::Pending &&
        virtualOutput_->state() != kwin::ScreencastStream::State::Ready) {
        log::warn(kLog, "virtual_output.ended", {{"error", virtualOutput_->error()}});
        virtualOutput_.reset();
    }
    const bool want = virtualPolicy_.mode == VirtualOutputPolicy::Mode::Always || !other;
    if (want && !virtualOutput_) {
        virtualOutput_ = wl_->streamVirtualOutput(kVirtualName, "RemoteWM virtual display", virtualPolicy_.width,
                                                  virtualPolicy_.height, 1.0, kwin::PointerMode::Hidden);
        log::info(kLog, "virtual_output.created",
                  {{"size", std::to_string(virtualPolicy_.width) + "x" + std::to_string(virtualPolicy_.height)}});
        otherOutputSince_ = 0;
    } else if (!want && virtualOutput_ && virtualPolicy_.mode == VirtualOutputPolicy::Mode::Auto) {
        // A monitor appeared: give the desktop back to it after it stayed for a few seconds.
        if (otherOutputSince_ == 0)
            otherOutputSince_ = now;
        else if (now - otherOutputSince_ >= 5000) {
            log::info(kLog, "virtual_output.removed", {});
            virtualOutput_.reset();
        }
    }
}

// ---- window model ----------------------------------------------------------------------------------------------

std::string KWinBackend::iconNameFor(const kwin::KWinWindow& kw) {
    if (!kw.desktop.empty()) {
        if (const auto* app = catalogue_.find(kw.desktop + ".desktop"); app && !app->iconName.empty())
            return app->iconName;
        if (icons_.has(kw.desktop))
            return kw.desktop;
    }
    if (!kw.cls.empty()) {
        const std::string id = catalogue_.desktopFileFor(kw.cls, kw.inst);
        if (const auto* app = id.empty() ? nullptr : catalogue_.find(id); app && !app->iconName.empty())
            return app->iconName;
        std::string lower = kw.cls;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
        if (icons_.has(lower))
            return lower;
    }
    return {};
}

seamless::DesktopSnapshot KWinBackend::snapshot() {
    if (!bridge_)
        return {};
    catalogue_.refresh();
    auto snap = kwin::buildSnapshot(bridge_->state(), ids_);
    for (auto& w : snap.windows) {
        const auto* uuid = ids_.uuidOf(w.id);
        const auto* kw = uuid ? kwin::findWindow(bridge_->state(), *uuid) : nullptr;
        if (!kw)
            continue;
        if (w.state.overrideRedirect)
            continue;  // popups carry no icon / desktop entry
        if (!kw->desktop.empty() && catalogue_.find(kw->desktop + ".desktop"))
            w.desktopFile = kw->desktop + ".desktop";
        else
            w.desktopFile = catalogue_.desktopFileFor(kw->cls, kw->inst);
        const std::string icon = iconNameFor(*kw);
        w.iconSerial = icon.empty() ? 0 : fnv1a(icon);
        iconSerials_[*uuid] = w.iconSerial;
    }
    // Windows that went away lose their stream.
    for (auto it = captures_.begin(); it != captures_.end();)
        it = ids_.uuidOf(it->first) ? std::next(it) : captures_.erase(it);
    return snap;
}

seamless::Rect KWinBackend::workArea() {
    return bridge_ ? kwin::workArea(bridge_->state()) : seamless::Rect{};
}

const kwin::KWinWindow* KWinBackend::kwinWindow(const RemoteWindow& w) const {
    const auto* uuid = ids_.uuidOf(w.id);
    return uuid && bridge_ ? kwin::findWindow(bridge_->state(), *uuid) : nullptr;
}

std::string KWinBackend::command(const RemoteWindow& w, const char* op, bool on) {
    const auto* kw = kwinWindow(w);
    if (!kw)
        return "not_found";
    kwin::KWinCommand c;
    c.op = op;
    c.id = kw->id;
    c.on = on;
    bridge_->command(c);
    return {};
}

std::string KWinBackend::focus(const RemoteWindow& w) {
    return command(w, "activate");
}
std::string KWinBackend::raise(const RemoteWindow& w) {
    return command(w, "raise");
}
std::string KWinBackend::close(const RemoteWindow& w) {
    return command(w, "close");
}
std::string KWinBackend::minimise(const RemoteWindow& w) {
    return command(w, "minimize");
}
std::string KWinBackend::maximise(const RemoteWindow& w) {
    return command(w, "maximize", true);
}
std::string KWinBackend::restore(const RemoteWindow& w) {
    return command(w, "maximize", false);
}
std::string KWinBackend::setFullscreen(const RemoteWindow& w, bool on) {
    return command(w, "fullscreen", on);
}

std::string KWinBackend::setClientRect(const RemoteWindow& w, seamless::Size size,
                                       std::optional<seamless::Point> position) {
    const auto* kw = kwinWindow(w);
    if (!kw)
        return "not_found";
    if (kw->popup())
        return "unsupported";
    const double s = scale();
    // Decoration margins in logical units stay what KWin reports; the client area gets the requested size.
    const double left = kw->client.x - kw->frame.x, top = kw->client.y - kw->frame.y;
    const double extraW = kw->frame.w - kw->client.w, extraH = kw->frame.h - kw->client.h;
    kwin::KWinCommand c;
    c.op = "frame";
    c.id = kw->id;
    c.w = size.w / s + extraW;
    c.h = size.h / s + extraH;
    c.x = position ? position->x / s - left : kw->frame.x;
    c.y = position ? position->y / s - top : kw->frame.y;
    bridge_->command(c);
    return {};
}

// ---- icons, catalogue, stats ------------------------------------------------------------------------------------

std::optional<seamless::WindowIcon> KWinBackend::windowIcon(const RemoteWindow& w) {
    const auto* kw = kwinWindow(w);
    if (!kw)
        return std::nullopt;
    const std::string name = iconNameFor(*kw);
    auto img = name.empty() ? std::nullopt : icons_.render(name, 48);
    if (!img)
        return std::nullopt;
    seamless::WindowIcon icon;
    icon.serial = fnv1a(name);
    icon.width = img->width;
    icon.height = img->height;
    icon.argb = std::move(img->bgra);
    return icon;
}

std::vector<seamless::AppEntry> KWinBackend::appCatalogue() {
    catalogue_.refresh();
    std::vector<seamless::AppEntry> out;
    std::size_t iconBytes = 0;
    for (const auto& app : catalogue_.apps()) {
        seamless::AppEntry e = app.entry;
        e.icon.clear();
        e.iconFormat = seamless::IconFormat::None;
        if (!app.iconName.empty() && iconBytes < (6u << 20)) {
            if (auto img = icons_.render(app.iconName, 48)) {
                auto png = host::encodePng(*img, true);
                if (!png.empty() && png.size() <= seamless::Limits{}.maxPngIconBytes) {
                    iconBytes += png.size();
                    e.iconFormat = seamless::IconFormat::Png;
                    e.iconWidth = img->width;
                    e.iconHeight = img->height;
                    e.icon = std::move(png);
                }
            }
        }
        out.push_back(std::move(e));
    }
    return out;
}

std::string KWinBackend::launch(std::string_view appId) {
    int report = -1;
    const std::string err = catalogue_.launch(appId, &report);
    if (err.empty() && report >= 0)
        launchReports_.push_back(report);
    log::info(kLog, "launch", {{"app", std::string(appId)}, {"result", err.empty() ? "ok" : err}});
    return err;
}

seamless::HostStats KWinBackend::hostStats() {
    return agent::readHostStats();
}

host::CpuTimes KWinBackend::cpuTimes() {
    const auto s = agent::readCpuSample();
    return {s.busy, s.total, s.valid};
}

// ---- capture ---------------------------------------------------------------------------------------------------

void KWinBackend::pruneCaptures(std::uint64_t now) {
    for (auto it = captures_.begin(); it != captures_.end();) {
        if (now - it->second.lastUsed >= kCaptureIdleMs)
            it = captures_.erase(it);
        else
            ++it;
    }
}

kwin::RectF KWinBackend::streamOrigin(const kwin::KWinWindow& kw, std::int32_t bufW, std::int32_t bufH,
                                      double s) const {
    // Union of the frame and every popup whose transient chain leads to this window.
    kwin::RectF u = kw.frame;
    const auto& state = bridge_->state();
    for (const auto& p : state.windows) {
        if (!p.popup() || p.frame.w <= 0 || p.frame.h <= 0)
            continue;
        std::string parent = p.transientFor;
        for (int depth = 0; depth < 8 && !parent.empty() && parent != kw.id; ++depth) {
            const auto* pp = kwin::findWindow(state, parent);
            parent = pp ? pp->transientFor : std::string();
        }
        if (parent != kw.id)
            continue;
        const double x0 = std::min(u.x, p.frame.x), y0 = std::min(u.y, p.frame.y);
        const double x1 = std::max(u.x + u.w, p.frame.x + p.frame.w), y1 = std::max(u.y + u.h, p.frame.y + p.frame.h);
        u = {x0, y0, x1 - x0, y1 - y0};
    }
    auto near = [&](const kwin::RectF& r) {
        return std::abs(bufW - r.w * s) <= 2.0 && std::abs(bufH - r.h * s) <= 2.0;
    };
    if (!(u == kw.frame) && near(u))
        return u;
    return kw.frame;  // no popups, or KWin's buffer does not match the union: the frame's corner is the origin
}

std::optional<host::CapturedWindow> KWinBackend::captureWindow(const RemoteWindow& w) {
    if (!wl_ || !pw_ || !wl_->hasScreencast() || !bridge_)
        return std::nullopt;
    if (bridge_->screenLocked())
        return std::nullopt;  // KWin would stream window contents behind the lock screen: never send them
    const auto* kw = kwinWindow(w);
    if (!kw || kw->minimized || kw->hidden)
        return std::nullopt;
    const std::uint64_t now = nowMs();
    auto it = captures_.find(w.id);
    const bool popup = kw->popup();
    if (it != captures_.end() && popup && !(it->second.regionRect == kw->frame)) {
        captures_.erase(it);  // the popup moved or resized: a new region
        it = captures_.end();
    }
    if (it != captures_.end() && it->second.failed && now - it->second.createdAt >= kFailedRetryMs) {
        captures_.erase(it);
        it = captures_.end();
    }
    if (it == captures_.end()) {
        if (captures_.size() >= kMaxCaptures)
            return std::nullopt;
        Capture c;
        c.uuid = kw->id;
        c.region = popup;
        c.regionRect = kw->frame;
        c.createdAt = now;
        c.screencast = popup ? wl_->streamRegion(static_cast<std::int32_t>(std::floor(kw->frame.x)),
                                                 static_cast<std::int32_t>(std::floor(kw->frame.y)),
                                                 static_cast<std::int32_t>(std::ceil(kw->frame.w)),
                                                 static_cast<std::int32_t>(std::ceil(kw->frame.h)), scale(),
                                                 kwin::PointerMode::Hidden)
                             : wl_->streamWindow(kw->id, kwin::PointerMode::Hidden);
        if (!c.screencast)
            return std::nullopt;
        it = captures_.emplace(w.id, std::move(c)).first;
    }
    Capture& cap = it->second;
    cap.lastUsed = now;
    if (cap.failed)
        return std::nullopt;
    if (!cap.pipewire) {
        if (cap.screencast->state() == kwin::ScreencastStream::State::Pending)
            return std::nullopt;
        if (cap.screencast->state() != kwin::ScreencastStream::State::Ready) {
            cap.failed = true;
            log::warn(kLog, "capture.refused", {{"window", std::to_string(w.id)}, {"error", cap.screencast->error()}});
            return std::nullopt;
        }
        std::string err;
        cap.pipewire = kwin::PipeWireStream::connect(*pw_, cap.screencast->node(), "remotewm-window", err);
        if (!cap.pipewire) {
            cap.failed = true;
            log::warn(kLog, "capture.pipewire_failed", {{"error", err}});
            return std::nullopt;
        }
    }
    if (cap.pipewire->failed()) {
        cap.failed = true;
        return std::nullopt;
    }
    if (!cap.pipewire->hasFrame())
        return std::nullopt;
    const auto& pw = *cap.pipewire;
    // The window stream covers KWin's frame (decoration included) -- grown to the bounding box of the window's open
    // popups (menus) while there are any. The protocol wants the client area.
    std::int32_t cx = 0, cy = 0, cw = pw.width(), ch = pw.height();
    if (!cap.region && kw->frame.w > 0 && kw->frame.h > 0) {
        const double s = scale();
        const kwin::RectF origin = streamOrigin(*kw, pw.width(), pw.height(), s);
        cx = static_cast<std::int32_t>(std::lround((kw->client.x - origin.x) * s));
        cy = static_cast<std::int32_t>(std::lround((kw->client.y - origin.y) * s));
        cw = static_cast<std::int32_t>(std::lround(kw->client.w * s));
        ch = static_cast<std::int32_t>(std::lround(kw->client.h * s));
        cx = std::clamp(cx, 0, pw.width());
        cy = std::clamp(cy, 0, pw.height());
        cw = std::clamp(cw, 0, pw.width() - cx);
        ch = std::clamp(ch, 0, pw.height() - cy);
    }
    if (cw <= 0 || ch <= 0)
        return std::nullopt;
    host::CapturedWindow out;
    out.width = cw;
    out.height = ch;
    out.bgra.resize(static_cast<std::size_t>(cw) * ch * 4);
    const auto& px = pw.pixels();
    for (std::int32_t y = 0; y < ch; ++y)
        std::memcpy(out.bgra.data() + static_cast<std::size_t>(y) * cw * 4,
                    px.data() + (static_cast<std::size_t>(cy + y) * pw.width() + cx) * 4,
                    static_cast<std::size_t>(cw) * 4);
    out.premultipliedAlpha = false;
    if (pw.frameSerial() == cap.lastSerial)
        out.damage = std::vector<seamless::Rect>{};  // no new picture since the last read
    cap.lastSerial = pw.frameSerial();
    return out;
}

std::optional<seamless::CursorImage> KWinBackend::cursorImage(std::uint32_t) {
    return std::nullopt;  // the controller draws its own cursor over agent windows
}

// ---- input -----------------------------------------------------------------------------------------------------

bool KWinBackend::canInput(std::string& why) const {
    if (!wl_ || !wl_->hasFakeInput()) {
        why = "unsupported";
        return false;
    }
    if (bridge_ && bridge_->screenLocked()) {
        why = "locked";
        return false;
    }
    return true;
}

bool KWinBackend::coveredAt(const kwin::KWinWindow& kw, double lx, double ly) const {
    const auto& ws = bridge_->state().windows;
    auto self = std::find_if(ws.begin(), ws.end(), [&](const kwin::KWinWindow& o) { return o.id == kw.id; });
    if (self == ws.end())
        return false;
    for (auto it = std::next(self); it != ws.end(); ++it) {
        if (it->minimized || it->hidden || it->popup() || it->kind == "notification" || it->kind == "other")
            continue;  // popups of the target close on the click anyway; notifications are click-through-ish
        if (it->kind == "dock" || it->kind == "desktop")
            continue;
        if (contains(it->frame, lx, ly))
            return true;
    }
    return false;
}

bool KWinBackend::ensureActive(const kwin::KWinWindow& kw) {
    if (bridge_->state().active == kw.id)
        return true;
    const std::string id = kw.id;
    kwin::KWinCommand c;
    c.op = "activate";
    c.id = id;
    bridge_->command(c);
    return bridge_->waitFor([&] { return bridge_->state().active == id; }, kActivateWaitMs);
}

void KWinBackend::inject(const std::vector<kwin::KeyAction>& actions) {
    if (!wl_ || actions.empty())
        return;
    for (const auto& a : actions) {
        if (a.kind == kwin::KeyAction::Kind::Key)
            wl_->key(a.value, a.down);
        else
            wl_->keysym(a.value, a.down);
    }
    wl_->roundtrip();  // the events are in KWin when the result goes out
}

std::string KWinBackend::pointer(const RemoteWindow& w, const seamless::PointerInput& in) {
    std::string why;
    if (!canInput(why))
        return why;
    const auto* kw0 = kwinWindow(w);
    if (!kw0)
        return "not_found";
    const kwin::KWinWindow kw = *kw0;  // the state may be replaced while we wait below
    if (in.x < 0 || in.y < 0 || in.x >= w.rect.w || in.y >= w.rect.h)
        return "out_of_bounds";
    const double s = scale();
    const double lx = (w.rect.x + in.x + 0.5) / s, ly = (w.rect.y + in.y + 0.5) / s;
    using A = seamless::PointerInput::Action;
    if (in.action == A::ButtonDown && !kw.popup()) {
        // A click must land on the addressed window: activate it (which raises it) and wait for KWin to say so.
        if (!ensureActive(kw))
            log::debug(kLog, "pointer.activate_timeout", {{"window", std::to_string(w.id)}});
        if (const auto* now = kwin::findWindow(bridge_->state(), kw.id); now && coveredAt(*now, lx, ly)) {
            kwin::KWinCommand c;
            c.op = "raise";
            c.id = kw.id;
            bridge_->command(c);
            bridge_->waitFor(
                [&] {
                    const auto* n = kwin::findWindow(bridge_->state(), kw.id);
                    return n && !coveredAt(*n, lx, ly);
                },
                kActivateWaitMs);
        }
    }
    wl_->pointerMotionAbsolute(lx, ly);
    switch (in.action) {
        case A::Move:
            break;
        case A::ButtonDown:
        case A::ButtonUp: {
            const std::uint32_t b = linuxButton(in.button);
            if (b == 0)
                return "bad_request";
            const bool down = in.action == A::ButtonDown;
            wl_->button(b, down);
            if (down)
                buttons_ |= 1u << in.button;
            else
                buttons_ &= ~(1u << in.button);
            break;
        }
        case A::Wheel:
            if (in.wheelY != 0)
                wl_->axis(0, kWheelStep * in.wheelY);
            if (in.wheelX != 0)
                wl_->axis(1, kWheelStep * in.wheelX);
            break;
    }
    wl_->roundtrip();
    return {};
}

std::string KWinBackend::key(const RemoteWindow& w, const seamless::KeyInput& in) {
    std::string why;
    if (!canInput(why))
        return why;
    const auto* kw = kwinWindow(w);
    if (!kw)
        return "not_found";
    if (in.down && !kw->popup() && !ensureActive(*kw))
        return "focus_failed";
    refreshKeymap();
    std::vector<kwin::KeyAction> actions;
    const std::string err = keys_.key(in, wl_->canKeysym(), actions);
    inject(actions);
    return err;
}

void KWinBackend::releaseKeys() {
    std::vector<kwin::KeyAction> out;
    keys_.releaseAll(out);
    inject(out);
}

void KWinBackend::releaseButtons() {
    if (!wl_ || buttons_ == 0)
        return;
    for (std::uint8_t b = 1; b < 10; ++b)
        if (buttons_ & (1u << b))
            if (const auto code = linuxButton(b))
                wl_->button(code, false);
    buttons_ = 0;
    wl_->roundtrip();
}

void KWinBackend::controllersChanged(const std::vector<std::string>& names) {
    pollPlayback(false);
    if (!bridge_)
        return;
    if (names.empty()) {
        bridge_->notify("", "");
        return;
    }
    std::string list;
    for (const auto& n : names)
        list += (list.empty() ? "" : ", ") + n.substr(0, 64);
    bridge_->notify("RemoteWM: remote control active",
                    list + (names.size() == 1 ? " is" : " are") + " connected and can see and control this desktop" +
                        (playback_ ? ". Application audio sharing enabled." : ""));
}

}  // namespace remotewm::wayland_agent
