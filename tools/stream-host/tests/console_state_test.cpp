// ADR 0014: what the Linux sender reports for the console (decideConsole is pure; the logind probe is not tested here).
#include "console_state.h"

#include <gtest/gtest.h>

#include "remotewm/stream/wire.h"

using namespace remotewm::streamhost;
using namespace remotewm::stream;

namespace {
SessionFacts session(std::string id, std::string cls, std::string type, std::string display, uid_t uid) {
    SessionFacts s;
    s.id = std::move(id);
    s.cls = std::move(cls);
    s.type = std::move(type);
    s.display = std::move(display);
    s.state = "active";
    s.uid = uid;
    return s;
}
}  // namespace

TEST(ConsoleState, UnknownWithoutLogind) {
    const auto d = decideConsole(SeatFacts{}, 1000, ":0", false);
    EXPECT_EQ(d.view, ConsoleView::Unknown);
    EXPECT_EQ(d.flags, 0);
}

TEST(ConsoleState, OurUnlockedSession) {
    SeatFacts f;
    f.known = true;
    f.activeId = "1";
    f.sessions = {session("1", "user", "x11", ":0", 1000)};
    const auto d = decideConsole(f, 1000, ":0", false);
    EXPECT_EQ(d.view, ConsoleView::Ours);
    EXPECT_EQ(d.flags, 0);
    EXPECT_STREQ(consoleStateName(d.flags), "user");
}

TEST(ConsoleState, InSessionLockerByHintOrScreenSaver) {
    SeatFacts f;
    f.known = true;
    f.activeId = "1";
    f.sessions = {session("1", "user", "x11", ":0", 1000)};
    f.sessions[0].lockedHint = true;
    auto d = decideConsole(f, 1000, ":0", false);
    EXPECT_EQ(d.view, ConsoleView::Ours) << "the locker is a window on our own display";
    EXPECT_TRUE(d.locked);
    EXPECT_STREQ(consoleStateName(d.flags), "locked");
    f.sessions[0].lockedHint = false;
    f.screenSaverActive = true;
    d = decideConsole(f, 1000, ":0", false);
    EXPECT_STREQ(consoleStateName(d.flags), "locked");
}

TEST(ConsoleState, LockGreeterInFrontOfOurSession) {
    // LightDM `dm-tool lock` / xflock4 without a locker: a greeter on a new display, our session stays behind it.
    SeatFacts f;
    f.known = true;
    f.activeId = "c2";
    f.sessions = {session("1", "user", "x11", ":0", 1000), session("c2", "greeter", "x11", ":1", 120)};
    auto d = decideConsole(f, 1000, ":0", false);
    EXPECT_EQ(d.view, ConsoleView::Greeter);
    EXPECT_STREQ(consoleStateName(d.flags), "locked");
    d = decideConsole(f, 0, ":1", true);
    EXPECT_EQ(d.view, ConsoleView::Greeter);
    EXPECT_STREQ(consoleStateName(d.flags), "locked");
}

TEST(ConsoleState, LogonGreeterAfterBoot) {
    SeatFacts f;
    f.known = true;
    f.activeId = "c1";
    f.sessions = {session("c1", "greeter", "x11", ":0", 120)};
    const auto d = decideConsole(f, 0, ":0", true);
    EXPECT_EQ(d.view, ConsoleView::Greeter);
    EXPECT_STREQ(consoleStateName(d.flags), "logon");
    // A closing session (just logged out) is not somebody to unlock.
    f.sessions.push_back(session("3", "user", "x11", ":0", 1000));
    f.sessions.back().state = "closing";
    EXPECT_STREQ(consoleStateName(decideConsole(f, 0, ":0", true).flags), "logon");
}

TEST(ConsoleState, GreeterSenderAfterSignIn) {
    SeatFacts f;
    f.known = true;
    f.activeId = "4";
    f.sessions = {session("4", "user", "x11", ":0", 1000)};
    const auto d = decideConsole(f, 0, ":0", true);
    EXPECT_EQ(d.view, ConsoleView::Other) << "the greeter's sender must end so the controller re-arms";
}

TEST(ConsoleState, AnotherUsersSessionIsNotOurs) {
    SeatFacts f;
    f.known = true;
    f.activeId = "7";
    f.sessions = {session("1", "user", "x11", ":0", 1000), session("7", "user", "x11", ":1", 1001)};
    const auto d = decideConsole(f, 1000, ":0", false);
    EXPECT_EQ(d.view, ConsoleView::Other);
    EXPECT_STREQ(consoleStateName(d.flags), "secure_desktop");
    f.activeId.clear();  // VT switch in progress
    EXPECT_EQ(decideConsole(f, 1000, ":0", false).view, ConsoleView::Other);
}

// ADR 0015: a KWin sender (--display wayland) serves the user's Wayland session (logind: no X display, type wayland);
// kscreenlocker sets LockedHint.
TEST(ConsoleState, WaylandSenderServesTheUsersWaylandSession) {
    SeatFacts f;
    f.known = true;
    f.activeId = "1";
    f.sessions = {session("1", "user", "wayland", "", 1000)};
    auto d = decideConsole(f, 1000, "wayland", false);
    EXPECT_EQ(d.view, ConsoleView::Ours);
    EXPECT_EQ(d.flags, 0);
    f.sessions[0].lockedHint = true;
    d = decideConsole(f, 1000, "wayland-0", false);
    EXPECT_EQ(d.view, ConsoleView::Ours);
    EXPECT_TRUE(d.locked);
    EXPECT_EQ(d.flags, kStatusSecureDesktop | kStatusLocked);
    // An X display never matches a Wayland session, and a Wayland sender never matches an X11 session.
    EXPECT_EQ(decideConsole(f, 1000, ":0", false).view, ConsoleView::Other);
    f.sessions[0].type = "x11";
    EXPECT_EQ(decideConsole(f, 1000, "wayland", false).view, ConsoleView::Other);
}
