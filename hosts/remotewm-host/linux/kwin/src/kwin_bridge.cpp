#include "remotewm/kwin/kwin_bridge.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <nlohmann/json.hpp>
#include <vector>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include <systemd/sd-bus.h>
#pragma GCC diagnostic pop

#include "remotewm/base/log.h"

namespace remotewm::kwin {

namespace {
constexpr const char* kLog = "kwin.bridge";
constexpr const char* kPath = "/org/remotewm/KWinBridge";
constexpr const char* kIface = "org.remotewm.KWinBridge";
constexpr const char* kPlugin = "remotewm-agent";
constexpr std::uint64_t kLockRecheckMs = 5000;

std::uint64_t nowMs() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000 + static_cast<std::uint64_t>(ts.tv_nsec) / 1000000;
}

// The script. @SERVICE@ = the bridge's unique bus name. Everything it sends is metadata KWin already exposes to every
// script; it never reads window contents.
constexpr const char* kScriptTemplate =
    R"JS(// RemoteWM agent bridge (generated; ADR 0015). Reports windows to the RemoteWM agent and runs its window commands.
(function () {
const SVC = "@SERVICE@", PATH = "/org/remotewm/KWinBridge", IFACE = "org.remotewm.KWinBridge";
let serial = 0, dead = false;
function rect(g) { return [g.x, g.y, g.width, g.height]; }
function kind(w) {
    if (w.popupWindow) {
        if (w.tooltip) return "tooltip";
        if (w.comboBox) return "combo";
        if (w.dropdownMenu) return "dropdown";
        if (w.popupMenu) return "popup_menu";
        return "popup";
    }
    if (w.desktopWindow) return "desktop";
    if (w.dock) return "dock";
    if (w.notification || w.criticalNotification || w.onScreenDisplay || w.appletPopup) return "notification";
    if (w.splash) return "splash";
    if (w.toolbar) return "toolbar";
    if (w.utility) return "utility";
    if (w.menu) return "menu";
    if (w.dialog) return "dialog";
    if (w.normalWindow) return "normal";
    return "other";
}
function info(w) {
    const tf = w.transientFor;
    return {
        id: String(w.internalId), title: String(w.caption || ""), cls: String(w.resourceClass || ""),
        inst: String(w.resourceName || ""), pid: w.pid, desktop: String(w.desktopFileName || ""),
        role: String(w.windowRole || ""), kind: kind(w), frame: rect(w.frameGeometry), client: rect(w.clientGeometry),
        min: [w.minSize.width, w.minSize.height], max: [w.maxSize.width, w.maxSize.height], modal: !!w.modal,
        minimized: !!w.minimized, maximize: w.maximizeMode || 0, fullscreen: !!w.fullScreen,
        attention: !!w.demandsAttention, transientFor: tf ? String(tf.internalId) : "",
        special: !!w.specialWindow && !w.popupWindow, skipTaskbar: !!w.skipTaskbar, hidden: !!w.hidden
    };
}
function screens() {
    const out = [];
    for (const s of workspace.screens) {
        let area = s.geometry;
        try { area = workspace.clientArea(KWin.PlacementArea, s, workspace.currentDesktop); } catch (e) {}
        out.push({ name: String(s.name), geometry: rect(s.geometry), area: rect(area), scale: s.devicePixelRatio || 1 });
    }
    return out;
}
function push() {
    if (dead) return;
    const list = [];
    for (const w of workspace.stackingOrder) {
        try { if (!w.deleted) list.push(info(w)); } catch (e) {}
    }
    const a = workspace.activeWindow;
    callDBus(SVC, PATH, IFACE, "Update", JSON.stringify({
        serial: ++serial, active: a ? String(a.internalId) : "", screens: screens(), windows: list }));
}
const signals = ["captionChanged", "frameGeometryChanged", "minimizedChanged", "maximizedChanged", "fullScreenChanged",
                 "stackingOrderChanged", "demandsAttentionChanged", "desktopFileNameChanged", "modalChanged",
                 "hiddenChanged", "outputChanged", "desktopsChanged", "transientChanged", "iconChanged"];
function hook(w) {
    for (const s of signals) {
        try { if (w[s] && w[s].connect) w[s].connect(push); } catch (e) {}
    }
}
for (const w of workspace.stackingOrder) hook(w);
workspace.windowAdded.connect(function (w) { hook(w); push(); });
workspace.windowRemoved.connect(push);
workspace.windowActivated.connect(push);
for (const s of ["screensChanged", "virtualScreenGeometryChanged", "currentDesktopChanged"]) {
    try { if (workspace[s]) workspace[s].connect(push); } catch (e) {}
}
function find(id) {
    for (const w of workspace.stackingOrder) if (String(w.internalId) === id) return w;
    return null;
}
function run(c) {
    const w = find(c.id);
    if (!w) return;
    switch (c.op) {
    case "activate": if (w.minimized) w.minimized = false; workspace.activeWindow = w; workspace.raiseWindow(w); break;
    case "raise": workspace.raiseWindow(w); break;
    case "close": w.closeWindow(); break;
    case "minimize": w.minimized = true; break;
    case "maximize": if (w.minimized) w.minimized = false; w.setMaximize(!!c.on, !!c.on); break;
    case "fullscreen": w.fullScreen = !!c.on; break;
    case "frame":
        if (w.maximizeMode) w.setMaximize(false, false);
        if (w.fullScreen) w.fullScreen = false;
        w.frameGeometry = { x: c.x, y: c.y, width: c.w, height: c.h };
        break;
    }
}
function poll() {
    if (dead) return;
    callDBus(SVC, PATH, IFACE, "Next", function (text) {
        if (text === "quit") { dead = true; return; }
        try { for (const c of JSON.parse(text)) { try { run(c); } catch (e) {} } } catch (e) {}
        push();
        poll();
    });
}
push();
poll();
})();
)JS";

std::string runtimeDir() {
    const char* rt = std::getenv("XDG_RUNTIME_DIR");
    std::string dir = rt && *rt ? std::string(rt) : "/tmp";
    dir += "/remotewm";
    ::mkdir(dir.c_str(), 0700);
    return dir;
}
}  // namespace

std::string kwinScriptSource(const std::string& busName) {
    std::string s = kScriptTemplate;
    const std::string marker = "@SERVICE@";
    s.replace(s.find(marker), marker.size(), busName);
    return s;
}

struct KWinBridge::Impl {
    KWinBridge* self = nullptr;
    sd_bus* bus = nullptr;
    sd_bus_slot* objectSlot = nullptr;
    sd_bus_slot* lockSlot = nullptr;
    sd_bus_slot* ownerSlot = nullptr;
    sd_bus_message* pendingNext = nullptr;
    std::uint64_t pendingSince = 0, lastPoll = 0, lastLockCheck = 0, loadedAt = 0;
    std::string kwinOwner, uniqueName, scriptPath;
    std::vector<KWinCommand> queue;
    bool scriptLoaded = false;
    std::uint32_t notificationId = 0;

    ~Impl() {
        if (pendingNext) {
            sd_bus_reply_method_return(pendingNext, "s", "quit");
            sd_bus_message_unref(pendingNext);
        }
        if (bus) {
            unloadScript();
            sd_bus_flush(bus);
        }
        sd_bus_slot_unref(objectSlot);
        sd_bus_slot_unref(lockSlot);
        sd_bus_slot_unref(ownerSlot);
        if (bus)
            sd_bus_flush_close_unref(bus);
        if (!scriptPath.empty())
            ::unlink(scriptPath.c_str());
    }

    void refreshKWinOwner() {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message* reply = nullptr;
        kwinOwner.clear();
        if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                               "GetNameOwner", &err, &reply, "s", "org.kde.KWin") >= 0) {
            const char* owner = nullptr;
            if (sd_bus_message_read(reply, "s", &owner) >= 0 && owner)
                kwinOwner = owner;
        }
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }

    bool fromKWin(sd_bus_message* m) {
        const char* sender = sd_bus_message_get_sender(m);
        if (!sender)
            return false;
        if (sender == kwinOwner)
            return true;
        refreshKWinOwner();  // KWin may have restarted
        return sender == kwinOwner;
    }

    void unloadScript() {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_call_method(bus, "org.kde.KWin", "/Scripting", "org.kde.kwin.Scripting", "unloadScript", &err, nullptr,
                           "s", kPlugin);
        sd_bus_error_free(&err);
        scriptLoaded = false;
    }

    bool loadScript(std::string& error) {
        if (pendingNext) {  // a previous script instance is waiting: tell it to stop
            sd_bus_reply_method_return(pendingNext, "s", "quit");
            pendingNext = sd_bus_message_unref(pendingNext);
        }
        unloadScript();
        scriptPath = runtimeDir() + "/kwin-agent-" + std::to_string(::getpid()) + ".js";
        const std::string src = kwinScriptSource(uniqueName);
        const int fd = ::open(scriptPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0 || ::write(fd, src.data(), src.size()) != static_cast<ssize_t>(src.size())) {
            if (fd >= 0)
                ::close(fd);
            error = "cannot write the KWin script to " + scriptPath;
            return false;
        }
        ::close(fd);
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message* reply = nullptr;
        int id = -1;
        if (sd_bus_call_method(bus, "org.kde.KWin", "/Scripting", "org.kde.kwin.Scripting", "loadScript", &err, &reply,
                               "ss", scriptPath.c_str(), kPlugin) < 0) {
            error = std::string("KWin scripting unavailable: ") + (err.message ? err.message : "no reply");
            sd_bus_error_free(&err);
            return false;
        }
        sd_bus_message_read(reply, "i", &id);
        sd_bus_message_unref(reply);
        if (id < 0) {
            error = "KWin refused to load the agent script";
            return false;
        }
        const std::string path = "/Scripting/Script" + std::to_string(id);
        if (sd_bus_call_method(bus, "org.kde.KWin", path.c_str(), "org.kde.kwin.Script", "run", &err, nullptr, "") <
            0) {
            error = std::string("cannot run the KWin script: ") + (err.message ? err.message : "no reply");
            sd_bus_error_free(&err);
            return false;
        }
        sd_bus_error_free(&err);
        scriptLoaded = true;
        loadedAt = lastPoll = nowMs();
        refreshKWinOwner();
        log::info(kLog, "script.loaded", {{"id", std::to_string(id)}});
        return true;
    }

    void flushCommands() {
        if (!pendingNext || queue.empty())
            return;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& c : queue)
            arr.push_back({{"op", c.op}, {"id", c.id}, {"on", c.on}, {"x", c.x}, {"y", c.y}, {"w", c.w}, {"h", c.h}});
        queue.clear();
        const std::string text = arr.dump();
        sd_bus_reply_method_return(pendingNext, "s", text.c_str());
        pendingNext = sd_bus_message_unref(pendingNext);
    }

    void refreshLock() {
        lastLockCheck = nowMs();
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message* reply = nullptr;
        if (sd_bus_call_method(bus, "org.freedesktop.ScreenSaver", "/ScreenSaver", "org.freedesktop.ScreenSaver",
                               "GetActive", &err, &reply, "") >= 0) {
            int active = 0;
            if (sd_bus_message_read(reply, "b", &active) >= 0)
                setLocked(active != 0);
        }
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }
    void setLocked(bool on) {
        if (self->locked_ != on) {
            self->locked_ = on;
            self->changed_ = true;
            log::info(kLog, on ? "screen.locked" : "screen.unlocked", {});
        }
    }

    static int onUpdate(sd_bus_message* m, void* data, sd_bus_error*) {
        auto* impl = static_cast<Impl*>(data);
        if (!impl->fromKWin(m))
            return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_ACCESS_DENIED, "not KWin");
        const char* text = nullptr;
        if (sd_bus_message_read(m, "s", &text) < 0 || !text)
            return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_INVALID_ARGS, "string expected");
        auto parsed = parseKWinState(text);
        if (parsed) {
            impl->self->state_ = std::move(*parsed);
            impl->self->haveState_ = true;
            impl->self->changed_ = true;
            ++impl->self->updates_;
        } else {
            log::warn(kLog, "update.malformed", {{"error", parsed.error().message.substr(0, 120)}});
        }
        return sd_bus_reply_method_return(m, "");
    }
    static int onNext(sd_bus_message* m, void* data, sd_bus_error*) {
        auto* impl = static_cast<Impl*>(data);
        if (!impl->fromKWin(m))
            return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_ACCESS_DENIED, "not KWin");
        if (impl->pendingNext) {
            sd_bus_reply_method_return(impl->pendingNext, "s", "[]");
            sd_bus_message_unref(impl->pendingNext);
        }
        impl->pendingNext = sd_bus_message_ref(m);
        impl->pendingSince = impl->lastPoll = nowMs();
        impl->flushCommands();
        return 1;  // answered later (long poll)
    }
    static int onActiveChanged(sd_bus_message* m, void* data, sd_bus_error*) {
        int active = 0;
        if (sd_bus_message_read(m, "b", &active) >= 0)
            static_cast<Impl*>(data)->setLocked(active != 0);
        return 0;
    }
    static int onOwnerChanged(sd_bus_message* m, void* data, sd_bus_error*) {
        const char *name = nullptr, *oldOwner = nullptr, *newOwner = nullptr;
        if (sd_bus_message_read(m, "sss", &name, &oldOwner, &newOwner) >= 0 && name &&
            std::strcmp(name, "org.kde.KWin") == 0 && newOwner && *newOwner) {
            auto* impl = static_cast<Impl*>(data);
            impl->kwinOwner = newOwner;
            impl->lastPoll = 0;  // KWin (re)started: load the script again at the next process()
        }
        return 0;
    }
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
static const sd_bus_vtable kVtable[] = {
    SD_BUS_VTABLE_START(0), SD_BUS_METHOD("Update", "s", "", KWinBridge::Impl::onUpdate, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Next", "", "s", KWinBridge::Impl::onNext, SD_BUS_VTABLE_UNPRIVILEGED), SD_BUS_VTABLE_END};
#pragma GCC diagnostic pop

std::unique_ptr<KWinBridge> KWinBridge::start(std::string& error) {
    std::unique_ptr<KWinBridge> b(new KWinBridge());
    b->impl_ = std::make_unique<Impl>();
    Impl& i = *b->impl_;
    i.self = b.get();
    if (sd_bus_open_user(&i.bus) < 0) {
        error = "cannot connect to the session bus";
        return nullptr;
    }
    sd_bus_set_method_call_timeout(i.bus, 3'000'000);
    const char* unique = nullptr;
    if (sd_bus_get_unique_name(i.bus, &unique) < 0 || !unique) {
        error = "no unique bus name";
        return nullptr;
    }
    i.uniqueName = unique;
    if (sd_bus_add_object_vtable(i.bus, &i.objectSlot, kPath, kIface, kVtable, &i) < 0) {
        error = "cannot export the bridge object";
        return nullptr;
    }
    sd_bus_match_signal(i.bus, &i.lockSlot, nullptr, "/ScreenSaver", "org.freedesktop.ScreenSaver", "ActiveChanged",
                        Impl::onActiveChanged, &i);
    sd_bus_add_match(i.bus, &i.ownerSlot,
                     "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
                     "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.kde.KWin'",
                     Impl::onOwnerChanged, &i);
    i.refreshKWinOwner();
    if (i.kwinOwner.empty()) {
        error = "KWin (org.kde.KWin) is not on the session bus";
        return nullptr;
    }
    if (!i.loadScript(error))
        return nullptr;
    i.refreshLock();
    return b;
}

KWinBridge::~KWinBridge() = default;

int KWinBridge::fd() const {
    return impl_->bus ? sd_bus_get_fd(impl_->bus) : -1;
}
short KWinBridge::pollEvents() const {
    const int e = impl_->bus ? sd_bus_get_events(impl_->bus) : 0;
    return static_cast<short>(e > 0 ? e : POLLIN);
}
int KWinBridge::timeoutMs() const {
    std::uint64_t usec = 0;
    if (!impl_->bus || sd_bus_get_timeout(impl_->bus, &usec) < 0 || usec == UINT64_MAX)
        return 1000;  // our own timers (long-poll answer, lock re-check) need a tick anyway
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    const std::uint64_t now =
        static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000 + static_cast<std::uint64_t>(ts.tv_nsec) / 1000;
    if (usec <= now)
        return 0;
    return static_cast<int>(std::min<std::uint64_t>((usec - now) / 1000 + 1, 1000));
}

bool KWinBridge::process() {
    Impl& i = *impl_;
    if (!i.bus)
        return false;
    for (int n = 0; n < 256; ++n) {
        const int r = sd_bus_process(i.bus, nullptr);
        if (r < 0) {
            log::warn(kLog, "bus.lost", {});
            return false;
        }
        if (r == 0)
            break;
    }
    const std::uint64_t now = nowMs();
    if (i.pendingNext && now - i.pendingSince >= kLongPollMs) {
        sd_bus_reply_method_return(i.pendingNext, "s", "[]");
        i.pendingNext = sd_bus_message_unref(i.pendingNext);
    }
    if (!i.pendingNext && now - i.lastPoll >= kScriptSilenceMs && now - i.loadedAt >= 5000) {
        std::string error;
        if (!i.loadScript(error))
            log::warn(kLog, "script.reload_failed", {{"error", error.substr(0, 160)}});
        i.loadedAt = now;
    }
    if (now - i.lastLockCheck >= kLockRecheckMs)
        i.refreshLock();
    sd_bus_flush(i.bus);
    return true;
}

bool KWinBridge::takeChanged() {
    const bool c = changed_;
    changed_ = false;
    return c;
}

void KWinBridge::command(const KWinCommand& c) {
    impl_->queue.push_back(c);
    impl_->flushCommands();
    sd_bus_flush(impl_->bus);
}

bool KWinBridge::waitFor(const std::function<bool()>& pred, int timeoutMs) {
    const std::uint64_t until = nowMs() + static_cast<std::uint64_t>(std::max(0, timeoutMs));
    for (;;) {
        if (!process())
            return false;
        if (pred())
            return true;
        const std::uint64_t now = nowMs();
        if (now >= until)
            return false;
        pollfd p{fd(), pollEvents(), 0};
        ::poll(&p, 1, static_cast<int>(std::min<std::uint64_t>(until - now, 20)));
    }
}

void KWinBridge::notify(const std::string& summary, const std::string& body) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    if (summary.empty()) {
        if (impl_->notificationId != 0)
            sd_bus_call_method(impl_->bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                               "org.freedesktop.Notifications", "CloseNotification", &err, nullptr, "u",
                               impl_->notificationId);
        impl_->notificationId = 0;
        sd_bus_error_free(&err);
        return;
    }
    sd_bus_message* reply = nullptr;
    // Notify(app_name, replaces_id, app_icon, summary, body, actions, hints, expire_timeout); resident, no timeout.
    if (sd_bus_call_method(impl_->bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                           "org.freedesktop.Notifications", "Notify", &err, &reply, "susssasa{sv}i", "RemoteWM",
                           impl_->notificationId, "preferences-desktop-remote-desktop", summary.c_str(), body.c_str(),
                           0, 2, "resident", "b", 1, "urgency", "y", static_cast<std::uint8_t>(1), 0) >= 0) {
        std::uint32_t id = 0;
        if (sd_bus_message_read(reply, "u", &id) >= 0)
            impl_->notificationId = id;
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
}

bool KWinBridge::lockScreen() {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    const int r = sd_bus_call_method(impl_->bus, "org.freedesktop.ScreenSaver", "/ScreenSaver",
                                     "org.freedesktop.ScreenSaver", "Lock", &err, nullptr, "");
    sd_bus_error_free(&err);
    return r >= 0;
}

}  // namespace remotewm::kwin
