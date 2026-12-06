#include <gtest/gtest.h>

#include "test_support.h"

using namespace remotewm::desktop;
using Ids = std::vector<WindowId>;

TEST(WindowModel, WorkAreaIsTheDisplayMinusStruts) {
    WindowModel m;
    Display d = display(0, {0, 0, 1920, 1080}, true);
    d.strutBottom = 44;
    Display side = display(1, {1920, 0, 1280, 1024});
    side.strutTop = 30;
    m.setDisplays({d, side});
    EXPECT_EQ(m.workArea(0), (Rect{0, 0, 1920, 1036}));
    EXPECT_EQ(m.workArea(1), (Rect{1920, 30, 1280, 994}));
    EXPECT_EQ(m.workArea(7), m.workArea(0));  // unknown display: the primary's
    EXPECT_EQ(m.displayAt({2000, 500}), 1);
    EXPECT_EQ(m.displayAt({-50, 5000}), 0);  // nearest
    Display silly = display(2, {0, 0, 100, 100});
    silly.strutTop = 500;
    EXPECT_EQ(silly.workArea(), silly.geometry);  // oversized struts are ignored
}

TEST(WindowModel, AddRejectsDuplicatesAndStacksOnTop) {
    WindowModel m = singleDisplayModel();
    EXPECT_TRUE(m.add(window("a")));
    EXPECT_TRUE(m.add(window("b")));
    EXPECT_FALSE(m.add(window("a")));
    EXPECT_FALSE(m.add(window("")));
    EXPECT_EQ(m.stacking(), (Ids{"a", "b"}));
    EXPECT_TRUE(m.active().empty());  // appearing does not take focus unless asked
    EXPECT_TRUE(m.add(window("c"), true));
    EXPECT_EQ(m.active(), "c");
    EXPECT_EQ(m.mru(true), (Ids{"c", "a", "b"}));
}

TEST(WindowModel, ActivateRaisesAndReordersMru) {
    WindowModel m = singleDisplayModel();
    for (const char* id : {"a", "b", "c"})
        m.add(window(id));
    EXPECT_TRUE(m.activate("a").ok);
    EXPECT_EQ(m.stacking(), (Ids{"b", "c", "a"}));
    EXPECT_TRUE(m.activate("b").ok);
    EXPECT_EQ(m.stacking(), (Ids{"c", "a", "b"}));
    EXPECT_EQ(m.mru(false), (Ids{"b", "a", "c"}));
    EXPECT_FALSE(m.activate("zzz").ok);
    EXPECT_EQ(m.active(), "b");
    EXPECT_TRUE(m.lower("b"));
    EXPECT_EQ(m.stacking(), (Ids{"b", "c", "a"}));
}

TEST(WindowModel, RemovingTheActiveWindowActivatesTheNextMostRecent) {
    WindowModel m = singleDisplayModel();
    for (const char* id : {"a", "b", "c"})
        m.add(window(id), true);
    ASSERT_EQ(m.active(), "c");
    EXPECT_TRUE(m.remove("c"));
    EXPECT_EQ(m.active(), "b");
    EXPECT_TRUE(m.remove("a"));
    EXPECT_EQ(m.active(), "b");
    EXPECT_TRUE(m.remove("b"));
    EXPECT_TRUE(m.active().empty());
    EXPECT_FALSE(m.remove("b"));
}

TEST(WindowModel, AlwaysOnTopStaysAboveNormalWindows) {
    WindowModel m = singleDisplayModel();
    for (const char* id : {"a", "b", "c"})
        m.add(window(id));
    EXPECT_TRUE(m.setAlwaysOnTop("a", true));
    EXPECT_FALSE(m.setAlwaysOnTop("a", true));
    m.activate("b");
    EXPECT_EQ(m.stacking(), (Ids{"c", "b", "a"}));
    m.setAlwaysOnTop("a", false);
    EXPECT_EQ(m.stacking(), (Ids{"a", "c", "b"}));
}

TEST(WindowModel, TransientsStayAboveAndMoveWithTheirParent) {
    WindowModel m = singleDisplayModel();
    m.add(window("main", {100, 100}));
    m.add(window("other", {300, 300}));
    Window dialog = window("dialog", {200, 200}, {300, 200});
    dialog.parentId = "main";
    m.add(dialog);
    // The dialog is directly above its parent even though "other" was stacked between them.
    EXPECT_EQ(m.stacking(), (Ids{"main", "dialog", "other"}));
    m.activate("main");
    EXPECT_EQ(m.stacking(), (Ids{"other", "main", "dialog"}));
    EXPECT_EQ(m.active(), "main");  // not modal: the parent itself takes focus
    EXPECT_TRUE(m.moveTo("main", {150, 130}));
    EXPECT_EQ(m.find("dialog")->pos, (Point{250, 230}));
    EXPECT_EQ(m.find("other")->pos, (Point{300, 300}));
    // Minimising and moving to another desktop take the transient along.
    m.addDesktop();
    EXPECT_TRUE(m.moveWindowToDesktop("main", 1));
    EXPECT_EQ(m.find("dialog")->desktop, 1);
    EXPECT_EQ(m.active(), "other");
    EXPECT_TRUE(m.setMinimised("main", true));
    EXPECT_TRUE(m.find("dialog")->minimised);
    // Activating the dialog brings its parent back too.
    const ActivateResult r = m.activate("dialog");
    EXPECT_TRUE(r.ok);
    EXPECT_TRUE(r.unminimised);
    EXPECT_EQ(r.switchedDesktop, 1);
    EXPECT_FALSE(m.find("main")->minimised);
    EXPECT_EQ(m.stacking(1), (Ids{"main", "dialog"}));
}

TEST(WindowModel, ModalTransientTakesTheActivationOfItsParent) {
    WindowModel m = singleDisplayModel();
    m.add(window("main"));
    Window dialog = window("save-as", {200, 200}, {300, 200});
    dialog.parentId = "main";
    dialog.modal = true;
    m.add(dialog);
    const ActivateResult r = m.activate("main");
    EXPECT_EQ(r.activated, "save-as");
    EXPECT_EQ(m.active(), "save-as");
    m.remove("save-as");
    EXPECT_EQ(m.activate("main").activated, "main");
}

TEST(WindowModel, PopupsArePlacedRelativeToTheirParentAndNeverActivated) {
    WindowModel m = singleDisplayModel();
    m.setFrameMetrics({30, 2});
    m.add(window("main", {100, 100}, {800, 600}));
    m.add(window("other"));
    Window menu = window("menu", {}, {180, 240});
    menu.parentId = "main";
    menu.popup = true;
    menu.popupOffset = {40, 20};
    m.add(menu);
    // Content of "main" starts at border + title below the frame origin.
    EXPECT_EQ(m.contentRect(*m.find("main")), (Rect{102, 132, 800, 600}));
    EXPECT_EQ(m.frameRect(*m.find("menu")), (Rect{142, 152, 180, 240}));
    EXPECT_FALSE(m.decorated(*m.find("menu")));
    // A submenu is relative to the popup that opened it.
    Window sub = window("submenu", {}, {100, 100});
    sub.parentId = "menu";
    sub.popup = true;
    sub.popupOffset = {180, 30};
    m.add(sub);
    EXPECT_EQ(m.frameRect(*m.find("submenu")), (Rect{322, 182, 100, 100}));
    // Popups are above everything and follow the parent.
    m.activate("other");
    EXPECT_EQ(m.stacking(), (Ids{"main", "other", "menu", "submenu"}));
    m.moveTo("main", {0, 0});
    EXPECT_EQ(m.frameRect(*m.find("menu")).topLeft(), (Point{42, 52}));
    // Activating a popup activates its owner; popups are not in the MRU list.
    EXPECT_EQ(m.activate("submenu").activated, "main");
    EXPECT_EQ(m.mru(false), (Ids{"main", "other"}));
    // Hidden with the parent.
    m.setMinimised("main", true);
    EXPECT_FALSE(m.visible(*m.find("menu")));
    EXPECT_EQ(m.stacking(0), (Ids{"other"}));
    // A popup whose owner is unknown is shown as an ordinary window.
    Window orphan = window("orphan");
    orphan.popup = true;
    m.add(orphan);
    EXPECT_FALSE(m.find("orphan")->popup);
}

TEST(WindowModel, PopupOfAScaledMaximisedParentScalesWithIt) {
    WindowModel m = singleDisplayModel();  // work area 1920x1040
    m.setFrameMetrics({30, 2});
    Window big = window("big", {0, 0}, {3840, 2020});
    big.shared.maximised = true;
    m.add(big);
    Window menu = window("menu", {}, {200, 400});
    menu.parentId = "big";
    menu.popup = true;
    menu.popupOffset = {1000, 100};
    m.add(menu);
    const Presentation p = m.presentation(*m.find("big"));
    EXPECT_DOUBLE_EQ(p.scale, 0.5);
    EXPECT_EQ(m.frameRect(*m.find("menu")), (Rect{p.dest.x + 500, p.dest.y + 50, 100, 200}));
}

TEST(WindowModel, HostileParentChainsDoNotLoop) {
    WindowModel m = singleDisplayModel();
    Window a = window("a");
    a.parentId = "b";
    Window b = window("b");
    b.parentId = "a";
    m.add(a);
    m.add(b);  // would close a cycle: becomes top level
    EXPECT_TRUE(m.find("b")->parentId.empty());
    Window self = window("self");
    self.parentId = "self";
    m.add(self);
    EXPECT_TRUE(m.find("self")->parentId.empty());
    EXPECT_EQ(m.stacking().size(), 3u);
    EXPECT_TRUE(m.activate("a").ok);
    EXPECT_TRUE(m.moveTo("b", {5, 5}));
    EXPECT_TRUE(m.setMinimised("b", true));
}

TEST(WindowModel, MinimiseIsLocalAndHandsFocusOn) {
    WindowModel m = singleDisplayModel();
    for (const char* id : {"a", "b", "c"})
        m.add(window(id), true);
    EXPECT_TRUE(m.setMinimised("c", true));
    EXPECT_EQ(m.active(), "b");
    EXPECT_EQ(m.stacking(0), (Ids{"a", "b"}));
    EXPECT_EQ(m.mru(true), (Ids{"c", "b", "a"}));  // still switchable
    EXPECT_FALSE(m.setMinimised("c", true));
    const ActivateResult r = m.activate("c");
    EXPECT_TRUE(r.unminimised);
    EXPECT_FALSE(m.find("c")->minimised);
    EXPECT_EQ(m.active(), "c");
}

TEST(WindowModel, ShowDesktopTogglesAndIsForgottenOnActivation) {
    WindowModel m = singleDisplayModel();
    for (const char* id : {"a", "b", "c"})
        m.add(window(id), true);
    m.setMinimised("a", true);
    EXPECT_TRUE(m.toggleShowDesktop());
    EXPECT_TRUE(m.showingDesktop());
    EXPECT_TRUE(m.stacking(0).empty());
    EXPECT_TRUE(m.active().empty());
    EXPECT_FALSE(m.toggleShowDesktop());
    EXPECT_EQ(m.stacking(0), (Ids{"b", "c"}));  // "a" was minimised before and stays so
    EXPECT_EQ(m.active(), "c");
    // Activating a window while the desktop is shown ends the mode without restoring the others.
    m.toggleShowDesktop();
    m.activate("b");
    EXPECT_FALSE(m.showingDesktop());
    EXPECT_EQ(m.stacking(0), (Ids{"b"}));
    WindowModel empty = singleDisplayModel();
    EXPECT_FALSE(empty.toggleShowDesktop());
    EXPECT_FALSE(empty.showingDesktop());
}

TEST(WindowModel, VirtualDesktopsAddRemoveRenameReorder) {
    WindowModel m = singleDisplayModel();
    EXPECT_EQ(m.desktops().size(), 1u);
    EXPECT_FALSE(m.removeDesktop(0));  // the last one stays
    EXPECT_EQ(m.addDesktop(), 1);
    EXPECT_EQ(m.addDesktop("Mail"), 2);
    EXPECT_EQ(m.desktops()[1].name, "Desktop 2");
    EXPECT_TRUE(m.renameDesktop(1, "Code"));
    EXPECT_FALSE(m.renameDesktop(1, ""));
    EXPECT_FALSE(m.renameDesktop(9, "x"));
    m.add(window("a"), true);
    m.add(window("b"), true);
    m.add(window("c"), true);
    EXPECT_TRUE(m.moveWindowToDesktop("b", 1));
    EXPECT_TRUE(m.moveWindowToDesktop("c", 2));
    EXPECT_FALSE(m.moveWindowToDesktop("c", 2));
    EXPECT_FALSE(m.moveWindowToDesktop("c", 5));
    EXPECT_EQ(m.active(), "a");  // focus stays on the desktop being looked at
    EXPECT_EQ(m.windowCount(0), 1);
    EXPECT_EQ(m.windowCount(2), 1);
    EXPECT_TRUE(m.setCurrentDesktop(2));
    EXPECT_FALSE(m.setCurrentDesktop(2));
    EXPECT_FALSE(m.setCurrentDesktop(3));
    EXPECT_EQ(m.active(), "c");
    EXPECT_EQ(m.stacking(2), (Ids{"c"}));
    EXPECT_EQ(m.mru(true), (Ids{"c"}));
    // Reorder: "Mail" (2) to the front; windows and the current desktop follow their desktop.
    EXPECT_TRUE(m.moveDesktop(2, 0));
    EXPECT_EQ(m.desktops()[0].name, "Mail");
    EXPECT_EQ(m.currentDesktop(), 0);
    EXPECT_EQ(m.find("c")->desktop, 0);
    EXPECT_EQ(m.find("a")->desktop, 1);
    EXPECT_EQ(m.find("b")->desktop, 2);
    // Removing a desktop moves its windows to the neighbour before it.
    EXPECT_TRUE(m.removeDesktop(2));
    EXPECT_EQ(m.find("b")->desktop, 1);
    EXPECT_TRUE(m.removeDesktop(0));  // the current one: its window lands on the new desktop 0
    EXPECT_EQ(m.currentDesktop(), 0);
    EXPECT_EQ(m.find("c")->desktop, 0);
    EXPECT_EQ(m.find("a")->desktop, 0);
    EXPECT_EQ(m.desktops().size(), 1u);
    for (int i = 0; i < 40; ++i)
        m.addDesktop();
    EXPECT_EQ(static_cast<int>(m.desktops().size()), WindowModel::kMaxDesktops);
}

TEST(WindowModel, StickyWindowsAreOnEveryDesktop) {
    WindowModel m = singleDisplayModel();
    m.addDesktop();
    m.add(window("notes"), true);
    m.add(window("b"), true);
    EXPECT_TRUE(m.setSticky("notes", true));
    m.setCurrentDesktop(1);
    EXPECT_EQ(m.stacking(1), (Ids{"notes"}));
    EXPECT_EQ(m.active(), "notes");
    EXPECT_EQ(m.windowCount(1), 1);
    EXPECT_FALSE(m.activate("notes").switchedDesktop.has_value());
    EXPECT_TRUE(m.setSticky("notes", false));  // stays where the user is
    EXPECT_EQ(m.find("notes")->desktop, 1);
    // Activating a window on another desktop switches to it.
    const ActivateResult r = m.activate("b");
    EXPECT_EQ(r.switchedDesktop, 0);
    EXPECT_EQ(m.currentDesktop(), 0);
}

TEST(WindowModel, RestoringDesktopsClampsWindows) {
    WindowModel m = singleDisplayModel();
    m.setDesktops({{"One"}, {"Two"}, {"Three"}}, 2);
    EXPECT_EQ(m.currentDesktop(), 2);
    Window w = window("a");
    w.desktop = 2;
    m.add(w, true);
    m.setDesktops({{"Only"}}, 5);
    EXPECT_EQ(m.currentDesktop(), 0);
    EXPECT_EQ(m.find("a")->desktop, 0);
    m.setDesktops({}, 0);
    EXPECT_EQ(m.desktops().size(), 1u);
}

TEST(WindowModel, FrameAndContentGeometry) {
    WindowModel m = singleDisplayModel();
    m.setFrameMetrics({30, 2});
    m.add(window("a", {100, 50}, {800, 600}));
    const Window& a = *m.find("a");
    EXPECT_EQ(m.frameRect(a), (Rect{100, 50, 804, 634}));
    EXPECT_EQ(m.contentRect(a), (Rect{102, 82, 800, 600}));
    EXPECT_DOUBLE_EQ(m.presentation(a).scale, 1.0);
    EXPECT_FALSE(m.presentation(a).letterboxed);
}

TEST(WindowModel, MaximisedFillsTheWorkAreaAndScalesForeignSizes) {
    WindowModel m = singleDisplayModel();  // work area 1920x1040
    m.setFrameMetrics({30, 2});
    EXPECT_EQ(m.maximisedContentSize(0), (Size{1920, 1010}));
    Window w = window("a", {100, 50}, {1920, 1010});
    w.shared.maximised = true;
    m.add(w);
    EXPECT_EQ(m.frameRect(*m.find("a")), (Rect{0, 0, 1920, 1040}));
    EXPECT_EQ(m.contentRect(*m.find("a")), (Rect{0, 30, 1920, 1010}));
    EXPECT_FALSE(m.presentation(*m.find("a")).letterboxed);
    EXPECT_FALSE(m.moveTo("a", {5, 5}));  // maximised windows do not move
    // Another client maximised it for a 2560x1410 work area: scaled to fit, centred.
    SharedState s = m.find("a")->shared;
    s.size = {2560, 1410};
    EXPECT_TRUE(m.updateShared("a", s));
    Presentation p = m.presentation(*m.find("a"));
    EXPECT_LT(p.scale, 1.0);
    EXPECT_TRUE(p.letterboxed);
    EXPECT_EQ(p.dest.h, 1010);
    EXPECT_EQ(p.dest.x, (1920 - p.dest.w) / 2);
    // A smaller remote size is never upscaled.
    s.size = {1280, 700};
    m.updateShared("a", s);
    p = m.presentation(*m.find("a"));
    EXPECT_DOUBLE_EQ(p.scale, 1.0);
    EXPECT_EQ(p.dest, (Rect{320, 30 + 155, 1280, 700}));
    // Restored on the endpoint: back at its own position.
    s.maximised = false;
    m.updateShared("a", s);
    EXPECT_EQ(m.frameRect(*m.find("a")).topLeft(), (Point{100, 50}));
    // Fullscreen covers the display, undecorated.
    s.fullscreen = true;
    m.updateShared("a", s);
    EXPECT_EQ(m.frameRect(*m.find("a")), (Rect{0, 0, 1920, 1080}));
    EXPECT_EQ(m.contentRect(*m.find("a")), (Rect{0, 0, 1920, 1080}));
}

TEST(WindowModel, LocalResizeShowsThePendingSizeUntilTheEndpointConfirms) {
    WindowModel m = singleDisplayModel();
    m.setFrameMetrics({30, 2});
    m.add(window("a", {100, 100}, {800, 600}));
    const GeometryRequest r = m.resizeTo("a", {100, 100, 1004, 734});
    EXPECT_TRUE(r.ok);
    EXPECT_TRUE(r.resize);
    EXPECT_EQ(r.size, (Size{1000, 700}));
    EXPECT_EQ(m.frameRect(*m.find("a")), (Rect{100, 100, 1004, 734}));
    EXPECT_EQ(m.presentation(*m.find("a")).dest, (Rect{102, 132, 800, 600}));  // pixels have not caught up
    EXPECT_TRUE(m.presentation(*m.find("a")).letterboxed);
    SharedState s = m.find("a")->shared;
    s.size = {1000, 700};
    EXPECT_TRUE(m.updateShared("a", s));
    EXPECT_FALSE(m.find("a")->pendingSize.has_value());
    EXPECT_FALSE(m.updateShared("a", s));
    // Size hints bound what is asked for.
    s.hints.min = {400, 300};
    s.hints.inc = {10, 20};
    m.updateShared("a", s);
    const GeometryRequest small = m.resizeTo("a", {100, 100, 104, 134});
    EXPECT_EQ(small.size, (Size{400, 300}));
    const GeometryRequest inc = m.resizeTo("a", {100, 100, 4 + 517, 34 + 355});
    EXPECT_EQ(inc.size, (Size{510, 340}));
    // Resizing back to the confirmed size asks for nothing.
    const GeometryRequest same = m.resizeTo("a", {100, 100, 1004, 734});
    EXPECT_FALSE(same.resize);
    EXPECT_FALSE(m.find("a")->pendingSize.has_value());
}

TEST(WindowModel, SnapStoresTheRestoreRectAndRequestsTheSlotSize) {
    WindowModel m = singleDisplayModel();  // work area 1920x1040
    m.setFrameMetrics({30, 2});
    m.add(window("a", {300, 200}, {800, 600}));
    const GeometryRequest left = m.snapTo("a", SnapSlot::Left);
    EXPECT_TRUE(left.ok);
    EXPECT_TRUE(left.resize);
    EXPECT_EQ(left.pos, (Point{0, 0}));
    EXPECT_EQ(left.size, (Size{960 - 4, 1040 - 34}));
    EXPECT_EQ(m.frameRect(*m.find("a")), (Rect{0, 0, 960, 1040}));
    EXPECT_EQ(m.find("a")->snap, SnapSlot::Left);
    // Until the endpoint resizes, the old pixels are shown centred in the slot.
    EXPECT_TRUE(m.presentation(*m.find("a")).letterboxed);
    // Moving between slots keeps the original restore rectangle.
    m.snapTo("a", SnapSlot::TopRight);
    EXPECT_EQ(m.frameRect(*m.find("a")), (Rect{960, 0, 960, 520}));
    const GeometryRequest back = m.unsnap("a");
    EXPECT_TRUE(back.ok);
    EXPECT_EQ(back.pos, (Point{300, 200}));
    EXPECT_EQ(back.size, (Size{800, 600}));
    EXPECT_FALSE(back.resize);  // the endpoint never changed it
    EXPECT_EQ(m.find("a")->snap, SnapSlot::None);
    EXPECT_FALSE(m.unsnap("a").ok);
    // Dragging a snapped window away leaves the slot.
    m.snapTo("a", SnapSlot::Right);
    EXPECT_TRUE(m.moveTo("a", {500, 400}));
    EXPECT_EQ(m.find("a")->snap, SnapSlot::None);
    EXPECT_EQ(m.frameRect(*m.find("a")).topLeft(), (Point{500, 400}));
    EXPECT_FALSE(m.snapTo("a", SnapSlot::Maximised).ok);  // maximise is shared state, not a snap
}

TEST(WindowModel, SnapOnAnotherDisplayAndDisplayTracking) {
    WindowModel m;
    m.setFrameMetrics({30, 2});
    m.setDisplays({display(0, {0, 0, 1920, 1080}, true), display(1, {1920, 0, 2560, 1440})});
    m.add(window("a", {100, 100}));
    EXPECT_EQ(m.find("a")->display, 0);
    m.moveTo("a", {2400, 300});
    EXPECT_EQ(m.find("a")->display, 1);
    m.snapTo("a", SnapSlot::Right, 0);
    EXPECT_EQ(m.frameRect(*m.find("a")), (Rect{960, 0, 960, 1080}));
    EXPECT_EQ(m.find("a")->display, 0);
}

TEST(WindowModel, ClampKeepsTitleBarsReachableAfterATopologyChange) {
    WindowModel m;
    m.setFrameMetrics({30, 2});
    m.setDisplays({display(0, {0, 0, 1920, 1080}, true), display(1, {1920, 0, 2560, 1440})});
    m.add(window("far", {3900, 1300}, {600, 400}));
    m.add(window("near", {200, 100}, {600, 400}));
    m.setDisplays({display(0, {0, 0, 1920, 1080}, true, 40)});  // the second display is unplugged
    m.clampAll();
    const Rect far = m.frameRect(*m.find("far"));
    EXPECT_EQ(m.find("far")->display, 0);
    EXPECT_LE(far.x, 1920 - 64);
    EXPECT_LE(far.y + 32, 1040);
    EXPECT_EQ(m.find("near")->pos, (Point{200, 100}));
}

TEST(ClampToReachable, PullsFramesBackButLeavesReachableOnesAlone) {
    const std::vector<Display> one{display(0, {0, 0, 1920, 1080}, true, 40)};
    EXPECT_EQ(clampToReachable({100, 100, 800, 600}, one, 32), (Rect{100, 100, 800, 600}));
    // Mostly off the left edge is fine as long as 64 px of the title bar remain.
    EXPECT_EQ(clampToReachable({-700, 100, 800, 600}, one, 32), (Rect{-700, 100, 800, 600}));
    EXPECT_EQ(clampToReachable({-790, 100, 800, 600}, one, 32), (Rect{-736, 100, 800, 600}));
    EXPECT_EQ(clampToReachable({1900, 100, 800, 600}, one, 32), (Rect{1856, 100, 800, 600}));
    // Above the screen, or with the title bar under the taskbar.
    EXPECT_EQ(clampToReachable({100, -50, 800, 600}, one, 32).y, 0);
    EXPECT_EQ(clampToReachable({100, 1060, 800, 600}, one, 32).y, 1040 - 32);
    // Entirely elsewhere: the nearest display.
    const std::vector<Display> two{display(0, {0, 0, 1920, 1080}, true), display(1, {1920, 0, 1280, 1024})};
    const Rect r = clampToReachable({5000, 3000, 400, 300}, two, 32);
    EXPECT_EQ(r, (Rect{3200 - 64, 1024 - 32, 400, 300}));
    EXPECT_EQ(clampToReachable({5, 5, 10, 10}, {}, 32), (Rect{5, 5, 10, 10}));
}

// ADR 0011: an agentless endpoint is its own virtual desktop showing its remote screen.
TEST(WindowModel, EndpointDesktopHoldsOnlyItsFillWindow) {
    WindowModel m = singleDisplayModel();
    m.setDesktops({{"Desktop 1"}}, 0);
    const int rd = m.addDesktop("win11", "ep-win");
    ASSERT_EQ(rd, 1);
    EXPECT_EQ(m.endpointDesktop("ep-win"), 1);
    EXPECT_EQ(m.addDesktop("again", "ep-win"), -1);  // one per endpoint
    EXPECT_TRUE(m.isRemoteDesktop(1));
    EXPECT_FALSE(m.isRemoteDesktop(0));
    Window fill = window("rd:ep-win", {0, 0}, {2560, 1440}, "remote-desktop", "ep-win");
    fill.fill = true;
    fill.desktop = rd;
    ASSERT_TRUE(m.add(fill));
    ASSERT_TRUE(m.add(window("a")));
    const Window* f = m.find("rd:ep-win");
    EXPECT_FALSE(m.decorated(*f));
    EXPECT_EQ(m.frameRect(*f), m.workArea(0));
    // Scaled down to fit the work area, never up.
    const Presentation p = m.presentation(*f);
    EXPECT_LE(p.dest.w, 1920);
    EXPECT_LE(p.dest.h, 1040);
    EXPECT_LT(p.scale, 1.0);
    // Local windows are refused on a remote desktop; the fill window never moves or snaps.
    EXPECT_FALSE(m.moveWindowToDesktop("a", rd));
    EXPECT_FALSE(m.moveWindowToDesktop("rd:ep-win", 0));
    EXPECT_FALSE(m.moveTo("rd:ep-win", {50, 50}));
    EXPECT_FALSE(m.snapTo("rd:ep-win", SnapSlot::Left).ok);
    EXPECT_FALSE(m.setSticky("rd:ep-win", true));
    EXPECT_EQ(m.windowCount(rd), 0);  // the pager shows the screen, not a window count
    // Switching to the remote desktop shows (and can activate) its fill window only.
    EXPECT_TRUE(m.setCurrentDesktop(rd));
    EXPECT_TRUE(m.visible(*m.find("rd:ep-win")));
    EXPECT_FALSE(m.visible(*m.find("a")));
}

TEST(WindowModel, RemovingADesktopNeverDropsWindowsOntoARemoteDesktop) {
    WindowModel m = singleDisplayModel();
    m.setDesktops({{"Desktop 1"}, {"win11", "ep-win"}, {"Desktop 3"}}, 0);
    Window a = window("a");
    a.desktop = 2;
    ASSERT_TRUE(m.add(a));
    EXPECT_TRUE(m.removeDesktop(2));  // its neighbour (index 1) is the remote desktop
    EXPECT_EQ(m.find("a")->desktop, 0);
}
