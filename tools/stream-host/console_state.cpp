#include "console_state.h"

#include <systemd/sd-bus.h>
#include <systemd/sd-login.h>

#include <cstdlib>

#include "remotewm/stream/wire.h"

namespace remotewm::streamhost {

namespace {
using stream::kStatusLocked;
using stream::kStatusNoUser;
using stream::kStatusSecureDesktop;

bool isGreeterClass(const std::string& c) {
    return c == "greeter" || c == "lock-screen";
}
// A graphical session of a person on this seat (not closing): if one exists, a greeter in front is a lock screen.
bool isUserDesktop(const SessionFacts& s) {
    return s.cls == "user" && (s.type == "x11" || s.type == "wayland" || s.type == "mir") && s.state != "closing";
}
std::string take(char* p) {
    std::string out = p ? p : "";
    std::free(p);
    return out;
}
}  // namespace

ConsoleDecision decideConsole(const SeatFacts& seat, uid_t uid, const std::string& display, bool greeterMode) {
    ConsoleDecision d;
    if (!seat.known)
        return d;
    const SessionFacts* active = nullptr;
    bool anyUserDesktop = false;
    for (const auto& s : seat.sessions) {
        if (s.id == seat.activeId)
            active = &s;
        anyUserDesktop = anyUserDesktop || isUserDesktop(s);
    }
    if (!active) {  // between sessions (VT switch) or nothing graphical: treat as "not ours", not as unlocked
        d.view = ConsoleView::Other;
        d.flags = kStatusSecureDesktop;
        return d;
    }
    if (isGreeterClass(active->cls)) {
        d.view = ConsoleView::Greeter;
        d.flags = kStatusSecureDesktop | (anyUserDesktop ? kStatusLocked : kStatusNoUser);
        d.locked = anyUserDesktop;
        return d;
    }
    // ADR 0015: a Wayland sender ("wayland", "wayland-N", a socket path) serves the user's Wayland session, which
    // logind lists without an X display.
    const bool waylandSender =
        display == "wayland" || display.rfind("wayland-", 0) == 0 || (!display.empty() && display.front() == '/');
    const bool ourDisplay = waylandSender ? active->type == "wayland" : active->display == display;
    if (!greeterMode && active->uid == uid && ourDisplay) {
        d.view = ConsoleView::Ours;
        d.locked = active->lockedHint || seat.screenSaverActive;
        d.flags = d.locked ? (kStatusSecureDesktop | kStatusLocked) : 0;
        return d;
    }
    d.view = ConsoleView::Other;
    d.flags = kStatusSecureDesktop;
    return d;
}

struct ConsoleProbe::Impl {
    sd_bus* system = nullptr;
    sd_bus* user = nullptr;
    bool triedUser = false;
    ~Impl() {
        sd_bus_flush_close_unref(system);
        sd_bus_flush_close_unref(user);
    }
    bool lockedHint(const std::string& id) {
        if (!system && sd_bus_open_system(&system) < 0)
            return false;
        sd_bus_set_method_call_timeout(system, 200'000);
        char* path = nullptr;
        if (sd_bus_path_encode("/org/freedesktop/login1/session", id.c_str(), &path) < 0)
            return false;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        int v = 0;
        const int r = sd_bus_get_property_trivial(system, "org.freedesktop.login1", path,
                                                  "org.freedesktop.login1.Session", "LockedHint", &err, 'b', &v);
        sd_bus_error_free(&err);
        std::free(path);
        return r >= 0 && v != 0;
    }
    // In-session lockers that do not set LockedHint (xfce4-screensaver, xscreensaver-compatible daemons, KDE on X11).
    bool screenSaver() {
        if (!user && !triedUser) {
            triedUser = true;
            if (sd_bus_open_user(&user) < 0)
                user = nullptr;
            else
                sd_bus_set_method_call_timeout(user, 200'000);
        }
        if (!user)
            return false;
        static const char* const kTargets[][2] = {{"org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver"},
                                                  {"org.freedesktop.ScreenSaver", "/ScreenSaver"},
                                                  {"org.xfce.ScreenSaver", "/org/xfce/ScreenSaver"}};
        static const char* const kIfaces[] = {"org.freedesktop.ScreenSaver", "org.freedesktop.ScreenSaver",
                                              "org.xfce.ScreenSaver"};
        for (std::size_t i = 0; i < 3; ++i) {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message* reply = nullptr;
            const int r =
                sd_bus_call_method(user, kTargets[i][0], kTargets[i][1], kIfaces[i], "GetActive", &err, &reply, "");
            sd_bus_error_free(&err);
            int v = 0;
            const bool ok = r >= 0 && sd_bus_message_read(reply, "b", &v) >= 0;
            sd_bus_message_unref(reply);
            if (ok)
                return v != 0;
        }
        return false;
    }
};

ConsoleProbe::ConsoleProbe() : impl_(std::make_unique<Impl>()) {}
ConsoleProbe::~ConsoleProbe() = default;

SeatFacts ConsoleProbe::read(bool wantScreenSaver) {
    SeatFacts f;
    char* active = nullptr;
    if (sd_seat_get_active("seat0", &active, nullptr) >= 0)
        f.activeId = take(active);
    char** ids = nullptr;
    const int n = sd_seat_get_sessions("seat0", &ids, nullptr, nullptr);
    if (n < 0)
        return f;
    f.known = true;
    for (int i = 0; i < n; ++i) {
        SessionFacts s;
        s.id = ids[i];
        char* v = nullptr;
        if (sd_session_get_class(ids[i], &v) >= 0)
            s.cls = take(v);
        if (sd_session_get_type(ids[i], &v) >= 0)
            s.type = take(v);
        if (sd_session_get_display(ids[i], &v) >= 0)
            s.display = take(v);
        if (sd_session_get_state(ids[i], &v) >= 0)
            s.state = take(v);
        sd_session_get_uid(ids[i], &s.uid);
        if (s.id == f.activeId && s.cls == "user")
            s.lockedHint = impl_->lockedHint(s.id);
        f.sessions.push_back(std::move(s));
        std::free(ids[i]);
    }
    std::free(ids);
    if (wantScreenSaver)
        f.screenSaverActive = impl_->screenSaver();
    return f;
}

}  // namespace remotewm::streamhost
