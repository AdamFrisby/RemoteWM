#include "remotewm/layout/focus.h"
#include "remotewm/layout/transform.h"
#include "test_support.h"

using namespace remotewm::layout;
using namespace remotewm::layout::test;

namespace {
remotewm::TileId tid(const std::string& s) {
    return remotewm::TileId{deterministicUuid("t:" + s)};
}
FocusCandidate cand(const std::string& s, Rect r, std::uint64_t seq = 0) {
    return FocusCandidate{tid(s), r, seq, std::nullopt};
}
}  // namespace

TEST(DirectionalFocus, AcrossDisplaysOnTheDesk) {  // §11.6
    const Topology desk = topo("ultrawide-portraits");
    const TopologyProfile p = deriveProfile(desk);
    const SolvedLayout l = solveOk(codeWorkspace(), p, desk);
    std::vector<FocusCandidate> c;
    for (const auto& t : l.tiles)
        c.push_back({t.id, t.logical, 0, std::nullopt});
    const auto main = tileOf(l, "main-linux").id, win = tileOf(l, "windows-workstation").id;
    const auto gpu = tileOf(l, "gpu-host").id, mac = tileOf(l, "mac-build").id;
    EXPECT_EQ(directionalFocus(c, main, Direction::Right), win);
    EXPECT_EQ(directionalFocus(c, win, Direction::Right), mac);
    EXPECT_EQ(directionalFocus(c, mac, Direction::Right), std::nullopt);
    EXPECT_EQ(directionalFocus(c, mac, Direction::Left), win);
    EXPECT_EQ(directionalFocus(c, win, Direction::Left), main);
    EXPECT_EQ(directionalFocus(c, main, Direction::Left), gpu);
    EXPECT_EQ(directionalFocus(c, gpu, Direction::Left), std::nullopt);
    EXPECT_EQ(directionalFocus(c, main, Direction::Up), std::nullopt);
    EXPECT_EQ(directionalFocus(c, main, Direction::Down), std::nullopt);
    EXPECT_EQ(directionalFocus(c, tid("unknown"), Direction::Left), std::nullopt);
    // insertion order must not matter
    std::reverse(c.begin(), c.end());
    EXPECT_EQ(directionalFocus(c, main, Direction::Right), win);
    EXPECT_EQ(directionalFocus(c, main, Direction::Left), gpu);
}

TEST(DirectionalFocus, MixedSizesOverlapPreferenceAndTieBreak) {
    // big left tile; two stacked on the right; a strip below spanning everything
    std::vector<FocusCandidate> c{cand("big", {0, 0, 1000, 800}), cand("rt", {1000, 0, 500, 400}),
                                  cand("rb", {1000, 400, 500, 400}), cand("strip", {0, 800, 1500, 200}),
                                  cand("far", {3000, 2000, 400, 300})};
    EXPECT_EQ(directionalFocus(c, tid("rt"), Direction::Left), tid("big"));
    EXPECT_EQ(directionalFocus(c, tid("rt"), Direction::Down), tid("rb"));
    EXPECT_EQ(directionalFocus(c, tid("rb"), Direction::Down), tid("strip"));
    EXPECT_EQ(directionalFocus(c, tid("big"), Direction::Down), tid("strip"));
    EXPECT_EQ(directionalFocus(c, tid("strip"), Direction::Up), tid("big"));  // smaller angular deviation
    // overlapping projection beats a nearer diagonal candidate
    std::vector<FocusCandidate> d{cand("a", {0, 0, 100, 100}), cand("diag", {110, 150, 100, 100}),
                                  cand("level", {600, 20, 100, 100})};
    EXPECT_EQ(directionalFocus(d, tid("a"), Direction::Right), tid("level"));
    // only non-overlapping candidates: still reachable
    d.pop_back();
    EXPECT_EQ(directionalFocus(d, tid("a"), Direction::Right), tid("diag"));
    // exact tie from "big" going right (rt / rb symmetric): recent focus order decides, then id
    EXPECT_EQ(directionalFocus(c, tid("big"), Direction::Right), std::min(tid("rt"), tid("rb")));
    c[2].lastFocusSeq = 7;
    EXPECT_EQ(directionalFocus(c, tid("big"), Direction::Right), tid("rb"));
    c[1].lastFocusSeq = 9;
    EXPECT_EQ(directionalFocus(c, tid("big"), Direction::Right), tid("rt"));
    // half-plane rejection: nothing strictly left of "big"
    EXPECT_EQ(directionalFocus(c, tid("big"), Direction::Left), std::nullopt);
}

TEST(Focus, SlotOrderHistoryAndLastTarget) {
    std::vector<FocusCandidate> c{cand("c", {2000, 0, 10, 10}), cand("a", {0, 0, 10, 10}), cand("b", {1000, 0, 10, 10}),
                                  cand("pinned", {5000, 0, 10, 10})};
    c[3].slot = 2;
    EXPECT_EQ(slotOrder(c), (std::vector<remotewm::TileId>{tid("pinned"), tid("a"), tid("b"), tid("c")}));
    EXPECT_EQ(tileForSlot(c, 2), tid("pinned"));
    EXPECT_EQ(tileForSlot(c, 1), tid("a"));
    EXPECT_EQ(tileForSlot(c, 3), tid("b"));
    EXPECT_EQ(tileForSlot(c, 4), tid("c"));
    EXPECT_EQ(tileForSlot(c, 5), std::nullopt);
    EXPECT_EQ(cycleFocus(c, tid("c"), 1), tid("pinned"));
    EXPECT_EQ(cycleFocus(c, tid("pinned"), -1), tid("c"));

    FocusHistory h;
    EXPECT_EQ(h.lastTarget(), std::nullopt);
    h.touch(tid("a"));
    h.touch(tid("b"));
    EXPECT_EQ(h.current(), tid("b"));
    EXPECT_EQ(h.lastTarget(), tid("a"));
    h.touch(tid("a"));  // toggle
    EXPECT_EQ(h.lastTarget(), tid("b"));
    EXPECT_GT(h.seq(tid("a")), h.seq(tid("b")));
    EXPECT_EQ(h.seq(tid("zzz")), 0u);
    h.remove(tid("b"));
    EXPECT_EQ(h.lastTarget(), std::nullopt);
}

TEST(Transform, ContainLetterboxReportsNotOnRemote) {  // §11.8, §13.2, DISP-009
    const ContentMapping m = computeFit({FitMode::Contain, Size{1000, 1000}, PixelSize{1920, 1080}, 2.0, {}});
    EXPECT_TRUE(nearlyEqual(m.content, Rect{0, 218.75, 1000, 562.5}));
    EXPECT_TRUE(nearlyEqual(m.visible, m.content));
    EXPECT_FALSE(tileToRemote(m, TileLocalPoint{500, 100}).has_value());  // top letterbox
    EXPECT_FALSE(tileToRemote(m, TileLocalPoint{500, 900}).has_value());  // bottom letterbox
    EXPECT_FALSE(tileToRemote(m, TileLocalPoint{-1, 500}).has_value());
    auto c = tileToRemote(m, TileLocalPoint{500, 500});
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(c->x, 960);
    EXPECT_EQ(c->y, 540);
    auto tl = tileToRemote(m, TileLocalPoint{0, 218.75});
    ASSERT_TRUE(tl.has_value());
    EXPECT_EQ(tl->x, 0);
    EXPECT_EQ(tl->y, 0);
    // clamping while dragging outside
    auto cl = tileToRemote(m, TileLocalPoint{5000, -50}, true);
    ASSERT_TRUE(cl.has_value());
    EXPECT_EQ(cl->x, 1919);
    EXPECT_EQ(cl->y, 0);
    // degenerate input never divides by zero
    EXPECT_FALSE(computeFit({FitMode::Contain, Size{0, 10}, PixelSize{10, 10}, 1.0, {}}).valid());
    EXPECT_FALSE(tileToRemote(ContentMapping{}, TileLocalPoint{1, 1}, true).has_value());
}

TEST(Transform, RoundTripsForEveryFitMode) {
    struct Case {
        FitMode mode;
        Size tile;
        PixelSize remote;
        double scale;
        NormalizedPoint pan;
    };
    const Case cases[] = {
        {FitMode::Contain, {1000, 1000}, {1920, 1080}, 2.0, {0.5, 0.5}},
        {FitMode::Contain, {1706.67, 960}, {1280, 1024}, 1.5, {0.5, 0.5}},
        {FitMode::Cover, {1440, 2560}, {3840, 2160}, 1.0, {0.5, 0.5}},
        {FitMode::Cover, {1440, 2560}, {3840, 2160}, 1.0, {0.0, 0.5}},
        {FitMode::OneToOne, {800, 600}, {2560, 1440}, 2.0, {1.0, 1.0}},
        {FitMode::OneToOne, {3000, 2000}, {1280, 720}, 1.0, {0.5, 0.5}},
        {FitMode::SmartPan, {800, 600}, {2560, 1440}, 1.25, {0.3, 0.7}},
        {FitMode::Stretch, {1000, 300}, {1920, 1080}, 1.0, {0.5, 0.5}},
    };
    for (const auto& k : cases) {
        const ContentMapping m = computeFit({k.mode, k.tile, k.remote, k.scale, k.pan});
        ASSERT_TRUE(m.valid());
        int visible = 0;
        for (int y = 0; y < k.remote.h; y += 37) {
            for (int x = 0; x < k.remote.w; x += 41) {
                const TileLocalPoint p = remoteToTile(m, RemotePixelPoint{x, y});
                auto back = tileToRemote(m, p);
                if (!back) {  // cropped away: must really be outside the tile
                    EXPECT_FALSE((Rect{0, 0, k.tile.w, k.tile.h}).contains(p.x, p.y));
                    continue;
                }
                ++visible;
                EXPECT_EQ(back->x, x) << toString(k.mode);
                EXPECT_EQ(back->y, y) << toString(k.mode);
            }
        }
        EXPECT_GT(visible, 0);
        // every tile point maps either to a valid remote pixel or to "not on remote"
        for (double ty = -5; ty < k.tile.h + 5; ty += k.tile.h / 13)
            for (double tx = -5; tx < k.tile.w + 5; tx += k.tile.w / 17)
                if (auto r = tileToRemote(m, TileLocalPoint{tx, ty})) {
                    EXPECT_GE(r->x, 0);
                    EXPECT_LT(r->x, k.remote.w);
                    EXPECT_GE(r->y, 0);
                    EXPECT_LT(r->y, k.remote.h);
                }
    }
}

TEST(Transform, FitModeGeometry) {
    const auto cover = computeFit({FitMode::Cover, Size{1000, 1000}, PixelSize{1920, 1080}, 1.0, {0.5, 0.5}});
    EXPECT_TRUE(nearlyEqual(cover.visible, Rect{0, 0, 1000, 1000}));
    EXPECT_NEAR(cover.source.w, 1080, 1e-6);
    EXPECT_NEAR(cover.source.x, 420, 1e-6);
    const auto one = computeFit({FitMode::OneToOne, Size{800, 600}, PixelSize{1280, 720}, 2.0, {0.5, 0.5}});
    EXPECT_TRUE(nearlyEqual(one.content, Rect{80, 120, 640, 360}));  // 1 remote px == 1 physical px, centred
    EXPECT_DOUBLE_EQ(one.remotePerDipX, 2.0);
    const auto stretch = computeFit({FitMode::Stretch, Size{1000, 300}, PixelSize{1920, 1080}, 1.0, {}});
    EXPECT_TRUE(nearlyEqual(stretch.content, Rect{0, 0, 1000, 300}));
    // SmartPan: pan chosen so the focus pixel is centred
    FitParams sp{FitMode::SmartPan, Size{800, 600}, PixelSize{2560, 1440}, 1.0, {}};
    sp.pan = panForFocus(sp, RemotePixelPoint{1500, 900});
    const auto m = computeFit(sp);
    const auto at = remoteToTile(m, RemotePixelPoint{1500, 900});
    EXPECT_NEAR(at.x, 400, 1.0);
    EXPECT_NEAR(at.y, 300, 1.0);
    sp.pan = panForFocus(sp, RemotePixelPoint{0, 0});  // clamped at the corner
    EXPECT_DOUBLE_EQ(sp.pan.x, 0.0);
    EXPECT_DOUBLE_EQ(sp.pan.y, 0.0);
}

TEST(Transform, FullPointerChainWithHiDpiAndDisplayOffset) {  // §13.2
    // 4K display at 150% positioned at (2560, 0); tile is its right half; remote 1920x1080 contained
    PointerTransform t;
    t.displayLogical = Rect{2560, 0, 2560, 1440};
    t.displayScale = 1.5;
    t.tile = Rect{2560 + 1280, 0, 1280, 1440};
    t.mapping = computeFit({FitMode::Contain, Size{1280, 1440}, PixelSize{1920, 1080}, 1.5, {}});
    EXPECT_TRUE(nearlyEqual(t.mapping.content, Rect{0, 360, 1280, 720}));
    // physical pixel in the left half of the display: not in tile
    EXPECT_FALSE(t.physicalToRemote(PhysicalPixelPoint{100, 1000}).has_value());
    // letterbox above the content
    EXPECT_FALSE(t.physicalToRemote(PhysicalPixelPoint{2500, 100}).has_value());
    // content top-left: tile-local (0,360) DIP → physical (1920, 540)
    auto r = t.physicalToRemote(PhysicalPixelPoint{1920, 540});
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->x, 0);
    EXPECT_EQ(r->y, 0);
    auto br = t.physicalToRemote(PhysicalPixelPoint{3839, 1619});
    ASSERT_TRUE(br.has_value());
    EXPECT_EQ(br->x, 1919);
    EXPECT_EQ(br->y, 1079);
    EXPECT_FALSE(t.physicalToRemote(PhysicalPixelPoint{3839, 1620}).has_value());
    // inverse: remote → physical → remote (remote px == physical px here)
    for (int y = 0; y < 1080; y += 53)
        for (int x = 0; x < 1920; x += 59) {
            const auto ph = t.remoteToPhysical(RemotePixelPoint{x, y});
            auto back = t.physicalToRemote(ph);
            ASSERT_TRUE(back.has_value());
            EXPECT_EQ(back->x, x);
            EXPECT_EQ(back->y, y);
        }
    const auto dip = t.physicalToDip(PhysicalPixelPoint{301, 77});
    EXPECT_EQ(t.dipToPhysical(dip).x, 301);
    EXPECT_EQ(t.dipToPhysical(dip).y, 77);
    const auto w = t.dipToWorkspace(dip);
    EXPECT_DOUBLE_EQ(t.workspaceToDip(w).x, dip.x);
}
