// What the physical console of a Linux endpoint shows, for the stream's console flags (ADR 0014).
//
// Facts come from systemd-logind (sd-login for the seat and its sessions, sd-bus for a session's LockedHint) and, for
// in-session lockers that do not set LockedHint, from org.freedesktop.ScreenSaver.GetActive on the user's session bus.
// decideConsole() turns them into the stream flags and a "view" (is the captured display what is on screen?); it is
// pure and unit-tested (tools/stream-host/tests).
#pragma once
#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace remotewm::streamhost {

struct SessionFacts {
    std::string id, cls, type, display, state;  // class: user | greeter | lock-screen | ...; type: x11 | wayland | tty
    uid_t uid = 0;
    bool lockedHint = false;
};

struct SeatFacts {
    bool known = false;                  // logind answered for seat0
    std::string activeId;                // the session seat0 shows ("" = none, e.g. a VT switch in progress)
    std::vector<SessionFacts> sessions;  // every session on seat0
    bool screenSaverActive = false;      // org.freedesktop.ScreenSaver on our session bus (user mode only)
};

enum class ConsoleView {
    Unknown,  // no logind / not on seat0: behave as before ADR 0014 (flags 0)
    Ours,     // the captured display is what seat0 shows
    Greeter,  // seat0 shows a display manager greeter (sign-in, or the lock screen of LightDM's dm-tool lock)
    Other,    // seat0 shows something else (another user's session, a text console)
};

struct ConsoleDecision {
    ConsoleView view = ConsoleView::Unknown;
    std::uint8_t flags = 0;  // remotewm::stream kStatus* console bits (Withheld is added by the caller's policy)
    bool locked = false;     // our own session is locked (in-session locker, or a lock greeter in front of it)
};

// `display`: the X display we capture (":0"); `uid`: whose session we serve (greeter mode: ignored).
// greeterMode: the sender was started on the greeter's display by remotewm-greeter-helper.
ConsoleDecision decideConsole(const SeatFacts& seat, uid_t uid, const std::string& display, bool greeterMode);

// Reads the facts (cheap: sd-login reads /run/systemd, one D-Bus property per session). Thread: the caller's.
class ConsoleProbe {
public:
    ConsoleProbe();
    ~ConsoleProbe();
    SeatFacts read(bool wantScreenSaver);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace remotewm::streamhost
