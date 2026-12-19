#include "remotewm/seamless/tracker.h"

#include <gtest/gtest.h>

using namespace remotewm::seamless;

namespace {
RemoteWindow win(RemoteWindowId id, std::uint32_t stack, Rect r, WindowType t = WindowType::Normal) {
    RemoteWindow w;
    w.id = id;
    w.title = "w" + std::to_string(id);
    w.rect = r;
    w.stacking = stack;
    w.type = t;
    return w;
}
int count(const std::vector<WindowEvent>& ev, WindowEvent::Kind k) {
    int n = 0;
    for (const auto& e : ev)
        n += e.kind == k;
    return n;
}
}  // namespace

TEST(Tracker, PlaybackChangesReachTheShellWithoutWindowMovement) {
    WindowTracker tracker(remotewm::SessionId::generate(), remotewm::EndpointId::generate());
    auto window = win(10, 0, {0, 0, 100, 100});
    ASSERT_EQ(tracker.upsert(window).size(), 1u);
    for (auto [level, muted] : {std::pair{100, false}, {29, false}, {29, true}, {29, false}, {-1, false}}) {
        window.volumePercent = level;
        window.audioMuted = muted;
        auto events = tracker.upsert(window);
        ASSERT_EQ(events.size(), 1u);
        EXPECT_EQ(events.front().kind, WindowEvent::Kind::Changed);
        EXPECT_EQ(events.front().tracked.window.volumePercent, level);
        EXPECT_EQ(events.front().tracked.window.audioMuted, muted);
        EXPECT_TRUE(tracker.upsert(window).empty());
    }
}

TEST(Tracker, SnapshotDiffAddedChangedRemoved) {
    const auto session = remotewm::SessionId::generate();
    const auto endpoint = remotewm::EndpointId::generate();
    WindowTracker t(session, endpoint);
    DesktopSnapshot s;
    s.windows = {win(10, 0, {0, 0, 100, 100}), win(11, 1, {200, 0, 100, 100})};
    auto ev = t.applySnapshot(s);
    ASSERT_EQ(ev.size(), 2u);
    EXPECT_TRUE(ev[0].fromSnapshot);
    EXPECT_TRUE(ev[1].fromSnapshot);
    EXPECT_EQ(ev[0].kind, WindowEvent::Kind::Added);
    EXPECT_EQ(ev[0].tracked.window.id, 10u);  // bottom-most first
    EXPECT_EQ(ev[0].tracked.window.session, session);
    EXPECT_EQ(ev[0].tracked.window.endpoint, endpoint);
    const auto local10 = ev[0].tracked.localId, local11 = ev[1].tracked.localId;
    EXPECT_NE(local10, local11);

    EXPECT_TRUE(t.applySnapshot(s).empty());  // identical snapshot: no events

    s.windows[0].title = "renamed";
    s.windows[0].rect.x = 5;
    s.windows[1] = win(12, 1, {0, 0, 50, 50});
    ev = t.applySnapshot(s);
    ASSERT_EQ(ev.size(), 3u);
    EXPECT_EQ(ev[0].kind, WindowEvent::Kind::Removed);
    EXPECT_EQ(ev[0].tracked.localId, local11);
    EXPECT_EQ(ev[1].kind, WindowEvent::Kind::Added);
    EXPECT_EQ(ev[2].kind, WindowEvent::Kind::Changed);
    EXPECT_EQ(ev[2].changed, kChangedGeometry | kChangedTitle);
    EXPECT_EQ(ev[2].tracked.localId, local10);  // stable id
}

TEST(Tracker, ReusedRemoteIdGetsNewLocalId) {
    WindowTracker t;
    auto ev = t.upsert(win(10, 0, {0, 0, 10, 10}));
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_FALSE(ev[0].fromSnapshot);
    const auto first = ev[0].tracked.localId;
    EXPECT_EQ(count(t.remove(10), WindowEvent::Kind::Removed), 1);
    EXPECT_TRUE(t.remove(10).empty());
    ev = t.upsert(win(10, 0, {0, 0, 10, 10}));
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_NE(ev[0].tracked.localId, first);
    EXPECT_EQ(t.findLocal(ev[0].tracked.localId)->window.id, 10u);
    EXPECT_EQ(t.findLocal(first), nullptr);
}

TEST(Tracker, FiltersDocksDesktopTooltipsAndUnmapped) {
    WindowTracker t;
    DesktopSnapshot s;
    s.windows = {win(1, 0, {0, 0, 1920, 1080}, WindowType::Desktop),
                 win(2, 1, {0, 1050, 1920, 30}, WindowType::Dock),
                 win(3, 2, {0, 0, 100, 100}),
                 win(4, 3, {5, 5, 40, 12}, WindowType::Tooltip),
                 win(5, 4, {0, 0, 100, 100}),
                 win(6, 5, {0, 0, 0, 100})};
    s.windows[4].state.mapped = false;
    auto ev = t.applySnapshot(s);
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].tracked.window.id, 3u);
    EXPECT_EQ(ev[0].tracked.role, SurfaceRole::TopLevel);

    // Window becomes mapped -> Added; becomes a dock -> Removed.
    s.windows[4].state.mapped = true;
    ev = t.applySnapshot(s);
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, WindowEvent::Kind::Added);
    s.windows[4].type = WindowType::Dock;
    ev = t.applySnapshot(s);
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, WindowEvent::Kind::Removed);
}

TEST(Tracker, MinimisedWindowsStayTrackedByDefault) {
    WindowTracker t;
    auto w = win(3, 0, {0, 0, 100, 100});
    t.upsert(w);
    w.state.minimised = true;
    w.state.mapped = false;
    auto ev = t.upsert(w);
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, WindowEvent::Kind::Changed);
    EXPECT_EQ(ev[0].changed, kChangedState);
    TrackerOptions o;
    o.keepMinimised = false;
    WindowTracker t2({}, {}, o);
    EXPECT_TRUE(t2.upsert(w).empty());
}

TEST(Tracker, PopupsAttachToParentOrFocusedTopLevel) {
    WindowTracker t;
    DesktopSnapshot s;
    auto a = win(1, 0, {0, 0, 300, 300});
    auto b = win(2, 1, {400, 0, 300, 300});
    b.state.focused = true;
    auto menu = win(3, 2, {10, 20, 80, 120}, WindowType::PopupMenu);
    menu.parent = 1;
    menu.state.overrideRedirect = true;
    auto orphan = win(4, 3, {410, 20, 80, 120});  // override-redirect, untyped, no parent
    orphan.state.overrideRedirect = true;
    auto nested = win(5, 4, {90, 30, 80, 120}, WindowType::PopupMenu);
    nested.parent = 3;  // submenu of the menu
    s.windows = {a, b, menu, orphan, nested};
    t.applySnapshot(s);
    ASSERT_NE(t.find(3), nullptr);
    EXPECT_EQ(t.find(3)->role, SurfaceRole::ChildSurface);
    EXPECT_EQ(t.find(3)->attachedTo, 1u);
    EXPECT_EQ(t.find(4)->attachedTo, 2u);  // focused top-level
    EXPECT_EQ(t.find(5)->attachedTo, 1u);  // resolved through the parent chain
    EXPECT_EQ(t.focused(), 2u);

    // Parent closes: the popup re-attaches (Changed/parent) rather than dangling.
    auto ev = t.remove(1);
    bool reattached = false;
    for (const auto& e : ev)
        if (e.kind == WindowEvent::Kind::Changed && e.tracked.window.id == 3) {
            reattached = (e.changed & kChangedParent) != 0;
            EXPECT_EQ(e.tracked.attachedTo, 2u);
        }
    EXPECT_TRUE(reattached);
}

TEST(Tracker, OrphanPopupWithoutAnyTopLevelIsNotShown) {
    WindowTracker t;
    auto menu = win(3, 0, {10, 20, 80, 120}, WindowType::PopupMenu);
    EXPECT_TRUE(t.upsert(menu).empty());
    EXPECT_TRUE(t.windows().empty());
}

TEST(Tracker, ParentCycleDoesNotHang) {
    WindowTracker t;
    DesktopSnapshot s;
    auto top = win(1, 0, {0, 0, 10, 10});
    auto m1 = win(2, 1, {0, 0, 10, 10}, WindowType::Menu);
    auto m2 = win(3, 2, {0, 0, 10, 10}, WindowType::Menu);
    m1.parent = 3;
    m2.parent = 2;
    s.windows = {top, m1, m2};
    t.applySnapshot(s);
    EXPECT_EQ(t.find(2)->attachedTo, 1u);
    EXPECT_EQ(t.find(3)->attachedTo, 1u);
}

TEST(Tracker, CapsTrackedWindowsAndResetRemovesAll) {
    TrackerOptions o;
    o.maxTracked = 4;
    WindowTracker t({}, {}, o);
    DesktopSnapshot s;
    for (std::uint32_t i = 1; i <= 100; ++i)
        s.windows.push_back(win(i, i, {0, 0, 10, 10}));
    EXPECT_EQ(t.applySnapshot(s).size(), 4u);
    EXPECT_EQ(t.windows().size(), 4u);
    EXPECT_EQ(count(t.reset(), WindowEvent::Kind::Removed), 4);
}

TEST(Occlusion, FlagsLowerOverlappedWindowsOnly) {
    std::vector<RemoteWindow> ws = {win(1, 0, {0, 0, 100, 100}), win(2, 1, {50, 50, 100, 100}),
                                    win(3, 2, {500, 500, 10, 10}), win(4, 3, {0, 0, 100, 100})};
    ws[3].state.minimised = true;  // minimised windows cover nothing
    computeOcclusion(ws);
    EXPECT_TRUE(ws[0].state.occluded);
    EXPECT_FALSE(ws[1].state.occluded);
    EXPECT_FALSE(ws[2].state.occluded);
    EXPECT_FALSE(ws[3].state.occluded);
    // Frame extents count: window 3's frame now reaches window 2.
    ws[2].rect = {151, 60, 10, 10};
    computeOcclusion(ws);
    EXPECT_FALSE(ws[1].state.occluded);
    ws[2].frame.left = 4;
    computeOcclusion(ws);
    EXPECT_TRUE(ws[1].state.occluded);
}
