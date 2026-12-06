#include "remotewm/desktop/switcher.h"

#include <gtest/gtest.h>

#include "test_support.h"

using namespace remotewm::desktop;
using Ids = std::vector<WindowId>;

namespace {
WindowModel threeWindows() {
    WindowModel m = singleDisplayModel();
    m.add(window("a", {0, 0}, {800, 600}, "editor"), true);
    m.add(window("b", {0, 0}, {800, 600}, "term"), true);
    m.add(window("c", {0, 0}, {800, 600}, "editor"), true);  // MRU: c b a
    return m;
}
}  // namespace

TEST(Switcher, ForwardStartsAtThePreviousWindowAndCommitsOnRelease) {
    WindowModel m = threeWindows();
    Switcher s;
    ASSERT_TRUE(s.begin(m, {}));
    EXPECT_TRUE(s.active());
    EXPECT_EQ(s.candidates(), (Ids{"c", "b", "a"}));
    EXPECT_EQ(s.selected(), "b");
    EXPECT_FALSE(s.onKey(Switcher::Key::Next).has_value());
    EXPECT_EQ(s.selected(), "a");
    s.onKey(Switcher::Key::Next);  // wraps
    EXPECT_EQ(s.selected(), "c");
    s.onKey(Switcher::Key::Previous);
    EXPECT_EQ(s.selected(), "a");
    const auto chosen = s.onKey(Switcher::Key::ModifierReleased);
    ASSERT_TRUE(chosen);
    EXPECT_EQ(*chosen, "a");
    EXPECT_FALSE(s.active());
    m.activate(*chosen);
    // A quick Alt+Tab now toggles between the two most recent windows.
    ASSERT_TRUE(s.begin(m, {}));
    EXPECT_EQ(*s.commit(), "c");
}

TEST(Switcher, BackwardStartsAtTheLeastRecent) {
    WindowModel m = threeWindows();
    Switcher s;
    ASSERT_TRUE(s.begin(m, {}, true));
    EXPECT_EQ(s.selected(), "a");
    s.step(-1);
    EXPECT_EQ(s.selected(), "b");
}

TEST(Switcher, EscapeCancelsWithoutChoosing) {
    WindowModel m = threeWindows();
    Switcher s;
    s.begin(m, {});
    EXPECT_FALSE(s.onKey(Switcher::Key::Cancel).has_value());
    EXPECT_FALSE(s.active());
    EXPECT_FALSE(s.onKey(Switcher::Key::ModifierReleased).has_value());
    EXPECT_FALSE(s.commit().has_value());
    EXPECT_TRUE(s.selected().empty());
}

TEST(Switcher, CurrentDesktopOnlyOrAllDesktops) {
    WindowModel m = threeWindows();
    m.addDesktop();
    m.moveWindowToDesktop("b", 1);
    Switcher s;
    ASSERT_TRUE(s.begin(m, {Switcher::Mode::Windows, true}));
    EXPECT_EQ(s.candidates(), (Ids{"c", "a"}));
    s.cancel();
    ASSERT_TRUE(s.begin(m, {Switcher::Mode::Windows, false}));
    EXPECT_EQ(s.candidates(), (Ids{"c", "b", "a"}));
}

TEST(Switcher, SameAppAndPerAppVariants) {
    WindowModel m = threeWindows();
    Switcher s;
    ASSERT_TRUE(s.begin(m, {Switcher::Mode::SameApp, true}));
    EXPECT_EQ(s.candidates(), (Ids{"c", "a"}));  // the active window's application only
    EXPECT_EQ(s.selected(), "a");
    s.cancel();
    ASSERT_TRUE(s.begin(m, {Switcher::Mode::Apps, true}));
    EXPECT_EQ(s.candidates(), (Ids{"c", "b"}));  // one entry per application: its most recent window
    // The same app key on another endpoint is another application.
    m.add(window("d", {0, 0}, {800, 600}, "editor", "ep2"));
    s.cancel();
    ASSERT_TRUE(s.begin(m, {Switcher::Mode::Apps, true}));
    EXPECT_EQ(s.candidates(), (Ids{"c", "b", "d"}));
}

TEST(Switcher, MinimisedWindowsAreOfferedDialogsAndPopupsAreNot) {
    WindowModel m = threeWindows();
    m.setMinimised("b", true);
    Window dialog = window("dialog");
    dialog.parentId = "c";
    m.add(dialog);
    Window menu = window("menu");
    menu.parentId = "c";
    menu.popup = true;
    m.add(menu);
    Switcher s;
    ASSERT_TRUE(s.begin(m, {}));
    EXPECT_EQ(s.candidates(), (Ids{"c", "b", "a"}));
}

TEST(Switcher, SingleWindowNoWindowAndNoActiveWindow) {
    WindowModel empty = singleDisplayModel();
    Switcher s;
    EXPECT_FALSE(s.begin(empty, {}));
    EXPECT_FALSE(s.active());
    WindowModel one = singleDisplayModel();
    one.add(window("only"), true);
    ASSERT_TRUE(s.begin(one, {}));
    EXPECT_EQ(s.selected(), "only");
    s.step(1);
    EXPECT_EQ(*s.commit(), "only");
    // Nothing active (desktop shown): the most recent window is the first choice.
    WindowModel m = threeWindows();
    m.toggleShowDesktop();
    ASSERT_TRUE(s.begin(m, {}));
    EXPECT_EQ(s.selected(), "c");
    s.cancel();
    ASSERT_TRUE(s.begin(m, {}, true));
    EXPECT_EQ(s.selected(), "a");
}

TEST(Switcher, CandidateClosedWhileOpen) {
    WindowModel m = threeWindows();
    Switcher s;
    s.begin(m, {});
    s.step(1);  // "a", index 2
    s.windowRemoved("b");
    EXPECT_EQ(s.selected(), "a");
    s.windowRemoved("a");
    EXPECT_EQ(s.selected(), "c");
    s.windowRemoved("zzz");
    EXPECT_TRUE(s.active());
    s.windowRemoved("c");
    EXPECT_FALSE(s.active());
    s.begin(m, {});
    EXPECT_TRUE(s.select(2));
    EXPECT_FALSE(s.select(3));
    EXPECT_EQ(s.selected(), "a");
}
