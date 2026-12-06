#include "remotewm/desktop/taskbar.h"

#include <gtest/gtest.h>

using namespace remotewm::desktop;

namespace {
TaskbarWindow win(const char* id, const char* endpoint, const char* app, const char* appId = "", bool urgent = false) {
    TaskbarWindow w;
    w.id = id;
    w.endpointId = endpoint;
    w.appKey = app;
    w.appId = appId;
    w.appName = std::string("App ") + app;
    w.urgent = urgent;
    return w;
}
std::vector<std::string> keys(const std::vector<TaskbarEntry>& entries) {
    std::vector<std::string> out;
    for (const TaskbarEntry& e : entries)
        out.push_back(e.key);
    return out;
}
using Keys = std::vector<std::string>;
}  // namespace

TEST(Taskbar, GroupsByEndpointAndApp) {
    Taskbar t;
    const auto& e = t.update({win("w1", "forge", "firefox"), win("w2", "forge", "xterm"), win("w3", "forge", "firefox"),
                              win("w4", "mac", "firefox", "", true)},
                             "w3");
    ASSERT_EQ(keys(e), (Keys{"forge|firefox", "forge|xterm", "mac|firefox"}));
    EXPECT_EQ(e[0].windowIds, (std::vector<WindowId>{"w1", "w3"}));
    EXPECT_TRUE(e[0].running);
    EXPECT_TRUE(e[0].active);
    EXPECT_FALSE(e[0].pinned);
    EXPECT_FALSE(e[0].urgent);
    EXPECT_EQ(e[0].name, "App firefox");
    EXPECT_FALSE(e[1].active);
    EXPECT_TRUE(e[2].urgent);  // the same application on another host is its own entry
}

TEST(Taskbar, PinnedAppsShowAsLaunchersAndAdoptTheirWindows) {
    Taskbar t;
    t.setPinned({{"forge", "firefox.desktop", "Firefox"}, {"forge", "org.kde.Konsole.desktop", "Konsole"}});
    EXPECT_FALSE(t.pin({"forge", "firefox.desktop", "Again"}));
    EXPECT_FALSE(t.pin({"", "x.desktop", "x"}));
    auto e = t.update({}, "");
    ASSERT_EQ(e.size(), 2u);
    EXPECT_TRUE(e[0].pinned);
    EXPECT_FALSE(e[0].running);
    EXPECT_EQ(e[0].appId, "firefox.desktop");
    EXPECT_EQ(e[0].appKey, "firefox");
    EXPECT_EQ(e[0].name, "Firefox");
    // A window joins the pinned entry by app key, or by its desktop file when the class differs.
    e = t.update({win("w1", "forge", "firefox"), win("w2", "forge", "konsole", "org.kde.Konsole.desktop"),
                  win("w3", "mac", "firefox")},
                 "w2");
    ASSERT_EQ(keys(e), (Keys{"forge|firefox", "forge|org.kde.konsole", "mac|firefox"}));
    EXPECT_TRUE(e[0].running);
    EXPECT_TRUE(e[1].running);
    EXPECT_TRUE(e[1].active);
    EXPECT_EQ(e[1].windowIds, (std::vector<WindowId>{"w2"}));
    EXPECT_FALSE(e[2].pinned);
    // Unpinning a running app keeps its entry (in place); a closed one disappears.
    EXPECT_TRUE(t.unpin("forge", "firefox.desktop"));
    EXPECT_FALSE(t.unpin("forge", "firefox.desktop"));
    e = t.update({win("w1", "forge", "firefox")}, "");
    ASSERT_EQ(keys(e), (Keys{"forge|firefox", "forge|org.kde.konsole"}));
    EXPECT_FALSE(e[0].pinned);
    EXPECT_TRUE(t.isPinned("forge", "org.kde.Konsole.desktop"));
    e = t.update({}, "");
    EXPECT_EQ(keys(e), (Keys{"forge|org.kde.konsole"}));
}

TEST(Taskbar, OrderIsStableWhileWindowsComeAndGo) {
    Taskbar t;
    t.update({win("a", "h", "one"), win("b", "h", "two"), win("c", "h", "three")}, "");
    // "one" closes and reopens: it goes to the end; the others keep their places.
    auto e = t.update({win("b", "h", "two"), win("c", "h", "three")}, "");
    EXPECT_EQ(keys(e), (Keys{"h|two", "h|three"}));
    e = t.update({win("c", "h", "three"), win("b", "h", "two"), win("a2", "h", "one")}, "");
    EXPECT_EQ(keys(e), (Keys{"h|two", "h|three", "h|one"}));
    // User reordering sticks.
    EXPECT_TRUE(t.reorder("h|one", 0));
    EXPECT_FALSE(t.reorder("h|one", 0));
    EXPECT_FALSE(t.reorder("h|one", 9));
    EXPECT_FALSE(t.reorder("nope", 1));
    e = t.update({win("b", "h", "two"), win("a2", "h", "one"), win("c", "h", "three"), win("d", "h", "four")}, "");
    EXPECT_EQ(keys(e), (Keys{"h|one", "h|two", "h|three", "h|four"}));
    // A saved order is honoured on restore.
    Taskbar restored;
    restored.setOrder(t.order());
    restored.setPinned({{"h", "three.desktop", "Three"}});
    e = restored.update({win("d", "h", "four"), win("b", "h", "two")}, "");
    EXPECT_EQ(keys(e), (Keys{"h|two", "h|three", "h|four"}));
}

TEST(Taskbar, UngroupedGivesEveryWindowAnEntry) {
    Taskbar t;
    t.setGrouped(false);
    t.setPinned({{"h", "firefox.desktop", "Firefox"}});
    const auto& e = t.update({win("w1", "h", "firefox"), win("w2", "h", "xterm"), win("w3", "h", "firefox")}, "w3");
    ASSERT_EQ(keys(e), (Keys{"h|firefox", "h|xterm", "h|firefox#w3"}));
    EXPECT_TRUE(e[0].pinned);
    EXPECT_EQ(e[0].windowIds, (std::vector<WindowId>{"w1"}));
    EXPECT_FALSE(e[0].active);
    EXPECT_TRUE(e[2].active);
    EXPECT_FALSE(e[2].pinned);
    EXPECT_EQ(e[2].appKey, "firefox");
}

TEST(Taskbar, Keys) {
    EXPECT_EQ(Taskbar::appKeyForAppId("Firefox.desktop"), "firefox");
    EXPECT_EQ(Taskbar::appKeyForAppId("org.gnome.Nautilus"), "org.gnome.nautilus");
    EXPECT_EQ(Taskbar::entryKey("ep", "app"), "ep|app");
}
