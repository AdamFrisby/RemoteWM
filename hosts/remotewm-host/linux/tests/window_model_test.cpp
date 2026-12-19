// KWin script state -> seamless window model (ADR 0015 decision 2).
#include "remotewm/kwin/window_model.h"

#include <gtest/gtest.h>

#include "remotewm/kwin/kwin_bridge.h"

using namespace remotewm;
using namespace remotewm::kwin;

namespace {
// Recorded from the KDE VM (Plasma 6.6.7): desktop, Kate, Kate's open File menu, the panel, a notification.
constexpr const char* kState =
    R"({"serial":7,"active":"{bcb2}","screens":[{"name":"Virtual-1","geometry":[0,0,1920,1080],
 "area":[0,0,1920,1026],"scale":1}],"windows":[
 {"id":"{desk}","title":"","cls":"plasmashell","inst":"plasmashell","pid":1732,"desktop":"","kind":"desktop",
  "frame":[0,0,1920,1080],"client":[0,0,1920,1080],"min":[0,0],"max":[2147483647,2147483647],"special":true},
 {"id":"{kons}","title":"~ : bash — Konsole","cls":"org.kde.konsole","inst":"konsole","pid":7543,"desktop":"org.kde.konsole",
  "kind":"normal","frame":[925,470.375,800,468],"client":[925,498.375,800,440],"min":[150,150],"max":[2147483647,2147483647],
  "maximize":0},
 {"id":"{bcb2}","title":"Welcome — Kate","cls":"org.kde.kate","inst":"kate","pid":7547,"desktop":"org.kde.kate","kind":"normal",
  "frame":[640,259,640,508],"client":[640,287,640,480],"min":[100,80],"max":[2147483647,2147483647],"maximize":3},
 {"id":"{pan}","title":"","cls":"plasmashell","kind":"dock","frame":[0,1026,1920,54],"client":[0,1026,1920,54],"special":true},
 {"id":"{menu}","title":"","cls":"kate","inst":"kate","pid":7547,"kind":"popup_menu","frame":[640,317,239,473],
  "client":[640,317,239,473],"transientFor":"{bcb2}"},
 {"id":"{lock}","title":"kwin_wayland","cls":"kwin_wayland","inst":"kwin_wayland","kind":"normal","frame":[0,0,1920,1080],
  "client":[0,0,1920,1080]},
 {"id":"{note}","title":"plasmashell","cls":"org.kde.plasmashell","kind":"notification","frame":[1552,861,332,129],
  "client":[1552,861,332,129],"special":true}]})";
}  // namespace

TEST(KWinWindowModel, PublishesAppWindowsAndPopupsWithClientRectFrameAndState) {
    auto s = parseKWinState(kState);
    ASSERT_TRUE(s) << s.error().message;
    EXPECT_EQ(s->serial, 7u);
    ASSERT_EQ(s->windows.size(), 7u);
    WindowIds ids;
    const auto snap = buildSnapshot(*s, ids);
    EXPECT_EQ(snap.desktopWidth, 1920);
    EXPECT_EQ(snap.desktopHeight, 1080);
    ASSERT_EQ(snap.windows.size(), 3u);  // Konsole, Kate, the menu; not desktop / panel / lock screen / notification
    const auto& konsole = snap.windows[0];
    EXPECT_EQ(konsole.appId, "org.kde.konsole");
    EXPECT_EQ(konsole.rect, (seamless::Rect{925, 498, 800, 440}));
    EXPECT_EQ(konsole.frame.top, 28);
    EXPECT_EQ(konsole.hints.min, (seamless::Size{150, 150}));
    EXPECT_EQ(konsole.hints.max, (seamless::Size{0, 0}));  // INT_MAX = unlimited
    const auto& kate = snap.windows[1];
    EXPECT_TRUE(kate.state.focused);
    EXPECT_TRUE(kate.state.maximised);
    EXPECT_EQ(kate.frame, (seamless::FrameExtents{0, 0, 28, 0}));
    const auto& menu = snap.windows[2];
    EXPECT_TRUE(menu.state.overrideRedirect);
    EXPECT_EQ(menu.type, seamless::WindowType::PopupMenu);
    EXPECT_EQ(menu.transientFor, kate.id);
    EXPECT_EQ(menu.parent, kate.id);
    EXPECT_EQ(menu.frame, (seamless::FrameExtents{}));
    EXPECT_EQ(workArea(*s), (seamless::Rect{0, 0, 1920, 1026}));
}

TEST(KWinWindowModel, IdsFollowTheUuidAcrossAgentRestarts) {
    WindowIds a, b;
    EXPECT_EQ(a.idFor("{bcb2a7e7-769b-4372-b9e1-aba0230c32d5}"), b.idFor("{bcb2a7e7-769b-4372-b9e1-aba0230c32d5}"));
    EXPECT_NE(a.idFor("{x}"), a.idFor("{y}"));
    EXPECT_LE(a.idFor("{x}"), 0x7fffffffu);
}

TEST(KWinWindowModel, IdsAreStableAndForgottenWhenTheWindowGoes) {
    auto s = parseKWinState(kState);
    ASSERT_TRUE(s);
    WindowIds ids;
    const auto first = buildSnapshot(*s, ids);
    const auto again = buildSnapshot(*s, ids);
    EXPECT_EQ(first.windows[1].id, again.windows[1].id);
    s->windows.erase(s->windows.begin() + 2);  // Kate closed (its menu too, in reality)
    s->windows.pop_back();
    s->windows.pop_back();
    buildSnapshot(*s, ids);
    EXPECT_FALSE(ids.find("{bcb2}"));
    EXPECT_TRUE(ids.find("{kons}"));
    KWinWindow again2;
    again2.id = "{bcb2}";
    again2.kind = "normal";
    again2.client = {0, 0, 10, 10};
    s->windows.push_back(again2);
    const auto snap = buildSnapshot(*s, ids);
    EXPECT_NE(snap.windows.back().id, first.windows[1].id);  // ids are never reused
}

TEST(KWinWindowModel, ScaledScreensReportDesktopPixels) {
    auto s = parseKWinState(R"({"screens":[{"name":"eDP-1","geometry":[0,0,1280,800],"area":[0,0,1280,760],"scale":2}],
      "windows":[{"id":"{a}","kind":"normal","frame":[100.5,50,400,328],"client":[100.5,78,400,300]}]})");
    ASSERT_TRUE(s);
    WindowIds ids;
    const auto snap = buildSnapshot(*s, ids);
    EXPECT_EQ(snap.desktopWidth, 2560);
    ASSERT_EQ(snap.windows.size(), 1u);
    EXPECT_EQ(snap.windows[0].rect, (seamless::Rect{201, 156, 800, 600}));
    EXPECT_EQ(workArea(*s), (seamless::Rect{0, 0, 2560, 1520}));
}

TEST(KWinWindowModel, HostileInputIsBoundedOrRefused) {
    EXPECT_FALSE(parseKWinState("not json"));
    EXPECT_FALSE(parseKWinState("[1,2]"));
    auto s = parseKWinState(R"({"windows":[{"id":"{x}","kind":"normal","client":[1e300,-1e300,"a",null],"pid":-5,
      "title":7,"min":[1e9,-3]},{"kind":"normal"}]})");
    ASSERT_TRUE(s);
    ASSERT_EQ(s->windows.size(), 1u);  // the one without an id is dropped
    EXPECT_EQ(s->windows[0].pid, 0u);
    EXPECT_EQ(s->windows[0].title, "");
    EXPECT_EQ(s->windows[0].minW, 0);
    std::string many = R"({"windows":[)";
    for (int i = 0; i < 600; ++i)
        many += std::string(i ? "," : "") + R"({"id":"{)" + std::to_string(i) + R"(}"})";
    many += "]}";
    EXPECT_FALSE(parseKWinState(many));
}

TEST(KWinWindowModel, ScriptCarriesTheBridgeBusName) {
    const std::string src = kwinScriptSource(":1.234");
    EXPECT_NE(src.find("const SVC = \":1.234\""), std::string::npos);
    EXPECT_EQ(src.find("@SERVICE@"), std::string::npos);
    EXPECT_NE(src.find("workspace.stackingOrder"), std::string::npos);
}

TEST(KWinWindowModel, PreservesHighPidsAndRejectsInvalidPlaybackOwners) {
    auto s = parseKWinState(R"({"screens":[],"windows":[{"id":"a","pid":3000001},{"id":"b","pid":4194304},
                              {"id":"c","pid":-2},{"id":"d","pid":12.5}]})");
    ASSERT_TRUE(s);
    ASSERT_EQ(s->windows.size(), 4u);
    EXPECT_EQ(s->windows[0].pid, 3000001u);
    for (std::size_t i = 1; i < 4; ++i)
        EXPECT_EQ(s->windows[i].pid, 0u);
}
