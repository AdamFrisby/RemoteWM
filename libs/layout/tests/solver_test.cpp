#include "remotewm/layout/stability.h"
#include "test_support.h"

using namespace remotewm::layout;
using namespace remotewm::layout::test;
using std::chrono::milliseconds;

namespace {
void expectInBoundsNoOverlap(const SolvedLayout& l, const Topology& t) {
    for (std::size_t i = 0; i < l.tiles.size(); ++i) {
        const auto& a = l.tiles[i];
        if (!a.visible)
            continue;
        ASSERT_GE(a.displayIndex, 0);
        const Rect D = t.displays[static_cast<std::size_t>(a.displayIndex)].logical;
        EXPECT_TRUE(nearlyEqual(intersect(a.logical, D), a.logical, 1e-6)) << a.endpointAlias;
        for (std::size_t j = i + 1; j < l.tiles.size(); ++j) {
            const auto& b = l.tiles[j];
            if (!b.visible || a.pip || b.pip)
                continue;
            EXPECT_LT(intersect(a.logical, b.logical).area(), 1e-6) << a.endpointAlias << " vs " << b.endpointAlias;
        }
    }
}
bool sameGeometry(const SolvedLayout& a, const SolvedLayout& b, double tol = 1e-6) {
    if (a.tiles.size() != b.tiles.size())
        return false;
    for (std::size_t i = 0; i < a.tiles.size(); ++i) {
        const auto& x = a.tiles[i];
        const auto& y = b.tiles[i];
        if (!(x.id == y.id) || x.displayIndex != y.displayIndex || !nearlyEqual(x.logical, y.logical, tol) ||
            !(x.physical == y.physical) || x.visible != y.visible || x.tier != y.tier || x.z != y.z)
            return false;
    }
    return true;
}
}  // namespace

TEST(Solver, UltrawideWithPortraitSidesDesk) {  // §3.3 #4, A.2 + A.3
    const Topology desk = topo("ultrawide-portraits");
    const TopologyProfile p = deriveProfile(desk);
    const WorkspaceLayout ws = codeWorkspace();
    const SolvedLayout l = solveOk(ws, p, desk);
    EXPECT_FALSE(l.remapped);
    expectInBoundsNoOverlap(l, desk);
    const auto& main = tileOf(l, "main-linux");
    EXPECT_TRUE(nearlyEqual(main.logical, Rect{1440, 560, 5120 * 0.66, 1440}, 1e-6));
    EXPECT_EQ(main.displayIndex, 1);
    EXPECT_EQ(main.physical, (PixelRect{0, 0, 3379, 1440}));
    const auto& win = tileOf(l, "windows-workstation");
    EXPECT_EQ(win.physical.x, 3379);  // gap-free in pixels
    EXPECT_EQ(win.physical.x + win.physical.w, 5120);
    EXPECT_EQ(tileOf(l, "gpu-host").physical, (PixelRect{0, 0, 1440, 2560}));
    EXPECT_EQ(tileOf(l, "gpu-host").fit, FitMode::Cover);
    EXPECT_EQ(tileOf(l, "mac-build").displayIndex, 2);
    for (const auto& t : l.tiles) {
        EXPECT_TRUE(t.visible);
        EXPECT_EQ(t.tier, VisibilityTier::Visible);  // focus is None until input-ready (§11.1 step 8)
        EXPECT_EQ(t.reason, RemapReason::None);
    }
    ASSERT_TRUE(l.primary.has_value());
    EXPECT_EQ(*l.primary, main.id);
    EXPECT_EQ(*l.focusHint, main.id);
}

TEST(Solver, UndockToLaptopAndBackPreservesDeskLayout) {  // §11.5, §38.4, DISP-006
    const Topology desk = topo("ultrawide-portraits"), laptop = topo("laptop");
    const TopologyProfile p = deriveProfile(desk);
    const WorkspaceLayout ws = codeWorkspace();
    const std::string savedBefore = workspaceToJson(ws);
    const SolvedLayout onDesk = solveOk(ws, p, desk);

    const SolvedLayout onLaptop = solveOk(ws, p, laptop);
    EXPECT_TRUE(onLaptop.remapped);
    expectInBoundsNoOverlap(onLaptop, laptop);
    const auto& main = tileOf(onLaptop, "main-linux");
    EXPECT_TRUE(main.visible);
    EXPECT_FALSE(main.compact);
    EXPECT_DOUBLE_EQ(main.logical.w, 1440);  // main laptop zone, full width
    EXPECT_GT(main.logical.h, 900 * 0.65);
    EXPECT_EQ(main.physical.w, 2880);  // HiDPI scale 2
    for (const char* e : {"windows-workstation", "mac-build", "gpu-host"}) {
        const auto& t = tileOf(onLaptop, e);
        EXPECT_TRUE(t.visible) << e;
        EXPECT_TRUE(t.compact) << e;
        EXPECT_EQ(t.reason, RemapReason::DisplayMissing) << e;
        EXPECT_FALSE(t.reasonDetail.empty());
        EXPECT_NEAR(t.logical.bottom(), 900, 1e-9);
    }
    // relative ordering preserved; low priority last
    EXPECT_LT(tileOf(onLaptop, "windows-workstation").logical.x, tileOf(onLaptop, "mac-build").logical.x);
    EXPECT_LT(tileOf(onLaptop, "mac-build").logical.x, tileOf(onLaptop, "gpu-host").logical.x);

    // determinism
    EXPECT_TRUE(sameGeometry(onLaptop, solveOk(ws, p, laptop)));
    // saved desk geometry untouched; desk restores exactly
    EXPECT_EQ(workspaceToJson(ws), savedBefore);
    EXPECT_TRUE(sameGeometry(onDesk, solveOk(ws, p, desk)));

    // focused endpoint is preserved as primary on the laptop
    TemporaryState temp;
    temp.focused = tileOf(onDesk, "mac-build").id;
    const SolvedLayout focusedMac = solveOk(ws, p, laptop, temp);
    EXPECT_FALSE(tileOf(focusedMac, "mac-build").compact);
    EXPECT_EQ(tileOf(focusedMac, "mac-build").tier, VisibilityTier::Focused);
    EXPECT_TRUE(tileOf(focusedMac, "main-linux").compact);
    EXPECT_EQ(*focusedMac.focusHint, tileOf(onDesk, "mac-build").id);
}

TEST(Solver, CollapsePoliciesOverviewAndTabStack) {
    const Topology desk = topo("ultrawide-portraits"), laptop = topo("laptop");
    const TopologyProfile p = deriveProfile(desk);
    WorkspaceLayout ws = codeWorkspace();
    ws.policy.collapse = CollapsePolicy::OverviewOnly;
    SolvedLayout l = solveOk(ws, p, laptop);
    EXPECT_TRUE(nearlyEqual(tileOf(l, "main-linux").logical, laptop.displays[0].logical));
    for (const char* e : {"windows-workstation", "mac-build", "gpu-host"}) {
        EXPECT_FALSE(tileOf(l, e).visible);
        EXPECT_TRUE(tileOf(l, e).overviewOnly);
        EXPECT_EQ(tileOf(l, e).tier, VisibilityTier::Thumbnail);
    }
    ws.policy.collapse = CollapsePolicy::TabStack;
    l = solveOk(ws, p, laptop);
    for (const char* e : {"windows-workstation", "mac-build", "gpu-host"}) {
        EXPECT_TRUE(tileOf(l, e).tabbed);
        EXPECT_FALSE(tileOf(l, e).visible);
        EXPECT_EQ(tileOf(l, e).tier, VisibilityTier::HiddenPersistent);
        EXPECT_TRUE(nearlyEqual(tileOf(l, e).logical, tileOf(l, "main-linux").logical));
    }
    // tiny display: the strip only holds what fits; the rest collapse to overview (priority 10), low priority first
    ws.policy.collapse = CollapsePolicy::CompactStrip;
    Topology tiny = laptop;
    tiny.displays[0].logical = Rect{0, 0, 400, 400};
    tiny.displays[0].pixels = PixelSize{400, 400};
    tiny.displays[0].scale = 1.0;
    l = solveOk(ws, p, tiny);
    EXPECT_TRUE(tileOf(l, "main-linux").visible);
    EXPECT_TRUE(tileOf(l, "gpu-host").overviewOnly);
    expectInBoundsNoOverlap(l, tiny);
}

TEST(Solver, DisplayDisappearingDuringDockNegotiation) {  // partial hotplug
    const Topology desk = topo("ultrawide-portraits");
    const TopologyProfile p = deriveProfile(desk);
    const WorkspaceLayout ws = codeWorkspace();
    Topology partial = desk;
    partial.displays.pop_back();  // right portrait gone
    const SolvedLayout l = solveOk(ws, p, partial);
    EXPECT_TRUE(l.remapped);
    expectInBoundsNoOverlap(l, partial);
    EXPECT_EQ(tileOf(l, "gpu-host").reason, RemapReason::None);  // untouched display keeps its layout
    EXPECT_EQ(tileOf(l, "gpu-host").physical, (PixelRect{0, 0, 1440, 2560}));
    EXPECT_EQ(tileOf(l, "main-linux").reason, RemapReason::ShrunkForStrip);
    EXPECT_EQ(tileOf(l, "mac-build").displayIndex, 1);
    EXPECT_TRUE(tileOf(l, "mac-build").compact);
    EXPECT_TRUE(tileOf(l, "mac-build").visible);
    // unknown zone is reported, not silently dropped
    WorkspaceLayout broken = ws;
    broken.tiles[3].zone = "Nowhere";
    const SolvedLayout b = solveOk(broken, p, desk);
    EXPECT_EQ(tileOf(b, "mac-build").reason, RemapReason::ZoneMissing);
    EXPECT_TRUE(tileOf(b, "mac-build").visible);
}

TEST(Solver, TemporaryMaximiseDoesNotMutateSavedLayout) {  // §11.2, DISP-007
    const Topology desk = topo("ultrawide-portraits");
    const TopologyProfile p = deriveProfile(desk);
    const WorkspaceLayout ws = codeWorkspace();
    const std::string saved = workspaceToJson(ws);
    const SolvedLayout base = solveOk(ws, p, desk);
    TemporaryState temp;
    temp.focused = temp.maximised = tileOf(base, "windows-workstation").id;
    temp.pip = {tileOf(base, "main-linux").id};
    const SolvedLayout l = solveOk(ws, p, desk, temp);
    const auto& win = tileOf(l, "windows-workstation");
    EXPECT_TRUE(nearlyEqual(win.logical, desk.displays[1].logical));
    EXPECT_TRUE(win.temporary);
    EXPECT_EQ(win.tier, VisibilityTier::Focused);
    const auto& pip = tileOf(l, "main-linux");
    EXPECT_TRUE(pip.visible && pip.pip);
    EXPECT_GT(pip.z, win.z);
    EXPECT_TRUE(nearlyEqual(intersect(pip.logical, win.logical), pip.logical));
    EXPECT_TRUE(tileOf(l, "gpu-host").visible);  // other displays unaffected
    EXPECT_EQ(workspaceToJson(ws), saved);
    EXPECT_TRUE(sameGeometry(base, solveOk(ws, p, desk)));

    TemporaryState noPip;
    noPip.maximised = tileOf(base, "windows-workstation").id;
    const SolvedLayout covered = solveOk(ws, p, desk, noPip);
    EXPECT_FALSE(tileOf(covered, "main-linux").visible);
    EXPECT_EQ(tileOf(covered, "main-linux").tier, VisibilityTier::HiddenPersistent);

    TemporaryState sw;
    sw.swap = {tileOf(base, "main-linux").id, tileOf(base, "gpu-host").id};
    const SolvedLayout swapped = solveOk(ws, p, desk, sw);
    EXPECT_TRUE(nearlyEqual(tileOf(swapped, "main-linux").logical, tileOf(base, "gpu-host").logical));
    EXPECT_TRUE(nearlyEqual(tileOf(swapped, "gpu-host").logical, tileOf(base, "main-linux").logical));
}

TEST(Solver, DisplayMatrixMixedScaleAndOrientation) {  // §39.4
    // dual 4K at 150% and 200%: identical physical size, different logical size
    {
        const Topology t = topo("dual-4k");
        const TopologyProfile p = deriveProfile(t);
        auto ws = *workspaceFromJson(R"({"workspace":{"name":"Dual","tiles":[
            {"endpoint":"a","zone":"Left/Full"},{"endpoint":"b","zone":"Right/Full"}]}})");
        const SolvedLayout l = solveOk(ws, p, t);
        EXPECT_EQ(tileOf(l, "a").physical, (PixelRect{0, 0, 3840, 2160}));
        EXPECT_EQ(tileOf(l, "b").physical, (PixelRect{0, 0, 3840, 2160}));
        EXPECT_DOUBLE_EQ(tileOf(l, "a").logical.w, 2560);
        EXPECT_DOUBLE_EQ(tileOf(l, "b").logical.w, 1920);
        EXPECT_DOUBLE_EQ(tileOf(l, "b").logical.x, 2560);
        expectInBoundsNoOverlap(l, t);
    }
    // 4K HiDPI primary + 1440p ultrawide + 1080 portrait
    {
        const Topology t = topo("mixed-dpi");
        const TopologyProfile p = deriveProfile(t);
        auto ws = *workspaceFromJson(R"({"workspace":{"name":"Mixed","tiles":[
            {"endpoint":"a","zone":"Left/Full"},{"endpoint":"b","zone":"Centre/Main"},
            {"endpoint":"c","zone":"Centre/Secondary"},{"endpoint":"d","zone":"Right/Full"},
            {"endpoint":"e","zone":"All Displays","rect":[0.4,0.4,0.2,0.2],"z":5}]}})");
        const SolvedLayout l = solveOk(ws, p, t);
        EXPECT_EQ(tileOf(l, "a").physical, (PixelRect{0, 0, 3840, 2160}));
        EXPECT_EQ(tileOf(l, "d").physical, (PixelRect{0, 0, 1080, 1920}));
        EXPECT_EQ(tileOf(l, "b").physical.w + tileOf(l, "c").physical.w, 3440);
        EXPECT_TRUE(tileOf(l, "e").pip);  // floating group zone overlaps intentionally
        EXPECT_GT(tileOf(l, "e").z, tileOf(l, "b").z);
        expectInBoundsNoOverlap(l, t);
    }
    // every single-display entry of the matrix with every template
    for (const char* name : {"1080p", "1440p", "3440x1440", "ultrawide-only", "4k-100", "4k-150", "4k-200", "laptop"}) {
        const Topology t = topo(name);
        TopologyProfile p = deriveProfile(t);
        const auto& d = t.displays[0];
        for (const auto& tpl : templateNames()) {
            auto zones = makeTemplate(tpl, p.displays[0].alias, d.logical.w / d.logical.h);
            if (!zones)
                continue;
            WorkspaceLayout ws;
            ws.name = tpl;
            ws.zones = *zones;
            ws.policy.minTile = Size{50, 50};
            long pixelArea = 0;
            for (std::size_t i = 0; i < zones->size(); ++i) {
                TilePlacement tp;
                tp.id = remotewm::TileId{deterministicUuid(tpl + std::to_string(i))};
                tp.endpointAlias = "e" + std::to_string(i);
                tp.zone = (*zones)[i].name;
                ws.tiles.push_back(tp);
            }
            const SolvedLayout l = solveOk(ws, p, t);
            expectInBoundsNoOverlap(l, t);
            for (const auto& s : l.tiles)
                if (!s.pip)
                    pixelArea += static_cast<long>(s.physical.w) * s.physical.h;
            EXPECT_EQ(pixelArea, static_cast<long>(d.pixels.w) * d.pixels.h) << name << " " << tpl;  // gap-free pixels
        }
    }
}

TEST(Solver, WorkspaceVariantsAndProjectionSemantics) {
    const Topology desk = topo("ultrawide-portraits");
    const TopologyProfile p = deriveProfile(desk), lp = deriveProfile(topo("laptop"));
    WorkspaceLayout ws = codeWorkspace();
    WorkspaceVariants v;
    v.save(p.id, ws);
    EXPECT_EQ(v.resolve(lp.id), v.find(p.id));  // no laptop variant yet: desk variant gets remapped
    WorkspaceLayout lws = ws;
    lws.name = "Code (laptop)";
    v.save(lp.id, lws);
    EXPECT_EQ(v.resolve(lp.id)->name, "Code (laptop)");
    EXPECT_EQ(v.find(p.id)->name, "Code");  // DISP-005/006

    // §11.10: unavailable projection keeps its tile in place with an overlay state
    ws.tiles[3].projection = remotewm::ProjectionId{deterministicUuid("proj")};
    ws.tiles[3].sourceLabel = "Presentation Space";
    const SolvedLayout base = solveOk(ws, p, desk);
    TemporaryState temp;
    temp.availability[ws.tiles[3].id] = SurfaceAvailability::PermissionRequired;
    const SolvedLayout l = solveOk(ws, p, desk, temp);
    EXPECT_EQ(tileOf(l, "mac-build").availability, SurfaceAvailability::PermissionRequired);
    EXPECT_TRUE(nearlyEqual(tileOf(l, "mac-build").logical, tileOf(base, "mac-build").logical));
    EXPECT_TRUE(tileOf(l, "mac-build").visible);
    EXPECT_EQ(tileLabel("Mac Build", "Presentation Space"), "Mac Build / Presentation Space");
    EXPECT_EQ(tileLabel("Mac Build", "Presentation Space", "Demo"), "Demo");
    EXPECT_EQ(tileLabel("Mac Build", ""), "Mac Build");

    auto back = workspaceFromJson(workspaceToJson(ws));
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(workspaceToJson(*back), workspaceToJson(ws));
    EXPECT_EQ(*back->directSlot, 1);
    EXPECT_EQ(back->tiles[2].priority, VisibilityPriority::Low);
    EXPECT_EQ(back->tiles[3].projection, ws.tiles[3].projection);

    SolveInput bad;
    EXPECT_FALSE(solve(bad).has_value());
    Topology none;
    bad.workspace = &ws;
    bad.profile = &p;
    bad.current = &none;
    EXPECT_FALSE(solve(bad).has_value());
}

// ---- §11.7 remote display stability ----
TEST(Stability, StableCanvasNeverResizesOnLocalGeometry) {  // §38.3, DISP-010
    ResizeGovernor g(StabilityPolicy::StableCanvas, PixelSize{2560, 1440});
    int t = 0;
    for (PixelSize s : {PixelSize{1000, 700}, PixelSize{5120, 1440}, PixelSize{300, 200}, PixelSize{2560, 1440}}) {
        g.onTileGeometry(milliseconds(t), s, true, false);
        t += 5000;
        EXPECT_FALSE(g.poll(milliseconds(t)).has_value());
    }
    g.onWorkspaceActivated(milliseconds(t), PixelSize{1920, 1080});
    EXPECT_FALSE(g.poll(milliseconds(t + 10000)).has_value());
    EXPECT_EQ(g.remoteSize(), (PixelSize{2560, 1440}));
    EXPECT_FALSE(g.nextDeadline().has_value());
    // explicit one-off request by the user
    EXPECT_TRUE(g.requestOneOff(PixelSize{5121, 1441}));
    auto r = g.poll(milliseconds(t + 10001));
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->cause, ResizeCause::UserOneOff);
    EXPECT_EQ(r->size, (PixelSize{5120, 1440}));
    EXPECT_FALSE(g.poll(milliseconds(t + 10002)).has_value());
}

TEST(Stability, AdaptiveFocusDebouncesAndNeverResizesDuringAnimation) {  // DISP-011
    ResizeGovernor g(StabilityPolicy::AdaptiveFocus, PixelSize{1920, 1080});
    // animation frames: continuous geometry changes
    for (int t = 0; t <= 300; t += 16) {
        g.onTileGeometry(milliseconds(t), PixelSize{2000 + t, 1200 + t}, true, true);
        EXPECT_FALSE(g.poll(milliseconds(t)).has_value());
    }
    EXPECT_FALSE(g.poll(milliseconds(5000)).has_value());  // still flagged animating
    g.onTileGeometry(milliseconds(5000), PixelSize{2560, 1440}, true, false);
    EXPECT_EQ(*g.nextDeadline(), milliseconds(5750));
    EXPECT_FALSE(g.poll(milliseconds(5700)).has_value());
    auto r = g.poll(milliseconds(5750));
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size, (PixelSize{2560, 1440}));
    EXPECT_EQ(r->cause, ResizeCause::AdaptiveFocus);
    EXPECT_FALSE(g.poll(milliseconds(9000)).has_value());  // once
    // focus loss: no accordion back
    g.onTileGeometry(milliseconds(9000), PixelSize{800, 600}, false, false);
    EXPECT_FALSE(g.poll(milliseconds(20000)).has_value());
    EXPECT_EQ(g.remoteSize(), (PixelSize{2560, 1440}));
    // hotplug freeze (§27.4 steps 1 and 9)
    g.freeze();
    g.onTileGeometry(milliseconds(20000), PixelSize{3000, 1600}, true, false);
    EXPECT_FALSE(g.poll(milliseconds(30000)).has_value());
    g.unfreeze(milliseconds(30000));
    EXPECT_FALSE(g.poll(milliseconds(30100)).has_value());
    ASSERT_TRUE(g.poll(milliseconds(30750)).has_value());
    // tiny changes ignored
    g.onTileGeometry(milliseconds(40000), PixelSize{3004, 1604}, true, false);
    EXPECT_FALSE(g.poll(milliseconds(50000)).has_value());
}

TEST(Stability, WorkspaceBoundAndExplicitMultiMonitor) {
    ResizeGovernor g(StabilityPolicy::WorkspaceBound, PixelSize{1920, 1080});
    g.onTileGeometry(milliseconds(0), PixelSize{3840, 2160}, true, false);  // temporary zoom
    EXPECT_FALSE(g.poll(milliseconds(10000)).has_value());
    EXPECT_FALSE(g.requestOneOff(PixelSize{3840, 2160}));
    g.onWorkspaceActivated(milliseconds(10000), PixelSize{2560, 1440});
    auto r = g.poll(milliseconds(10000));
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->cause, ResizeCause::WorkspaceActivated);
    g.onWorkspaceActivated(milliseconds(11000), PixelSize{2560, 1440});
    EXPECT_FALSE(g.poll(milliseconds(11000)).has_value());  // same canonical size: nothing

    ResizeGovernor m(StabilityPolicy::ExplicitMultiMonitor, PixelSize{1920, 1080});
    m.proposeMultiMonitor(PixelSize{5120, 1440});
    EXPECT_TRUE(m.needsConfirmation());
    EXPECT_FALSE(m.poll(milliseconds(99999)).has_value());  // requires confirmation
    m.confirmMultiMonitor(false);
    EXPECT_FALSE(m.poll(milliseconds(99999)).has_value());
    m.proposeMultiMonitor(PixelSize{5120, 1440});
    m.confirmMultiMonitor(true);
    ASSERT_TRUE(m.poll(milliseconds(99999)).has_value());
    EXPECT_EQ(m.remoteSize(), (PixelSize{5120, 1440}));
}
