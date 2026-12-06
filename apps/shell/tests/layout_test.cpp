// Topology -> profile -> remotewm::layout::solve integration through WorkspaceController (design §11, §27, §38.3,
// §38.4).
#include <gtest/gtest.h>

#include <set>

#include "demo_backend.h"
#include "fake_backend.h"
#include "remotewm/layout/json.h"
#include "shell_settings.h"
#include "workspace_controller.h"

namespace L = remotewm::layout;

namespace {
L::Topology topo(const char* name) {
    return *L::standardTopology(name);
}
QVariantMap tileOf(WorkspaceController& ws, const QString& endpointId) {
    for (const QVariantMap& t : ws.tiles()->rows())
        if (t.value("endpointId").toString() == endpointId)
            return t;
    return {};
}
QRectF rectOf(const QVariantMap& t) {
    return QRectF(t.value("x").toDouble(), t.value("y").toDouble(), t.value("w").toDouble(), t.value("h").toDouble());
}
const L::DebounceConfig kFast{std::chrono::milliseconds(20), std::chrono::milliseconds(200)};
}  // namespace

TEST(Layout, AutomaticLayoutUsesUltrawideTemplateAndStageRect) {
    FakeBackend backend;
    backend.add("a", 1);
    backend.add("b", 2);
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setInitialTopology(topo("ultrawide-only"));  // 5120x1440
    ws.setStageRect(0, 0, 32, 5120, 1408);          // window minus the status rail
    spin(20);
    ASSERT_EQ(ws.tiles()->count(), 2);
    EXPECT_TRUE(ws.layoutIsAutomatic());
    const QRectF a = rectOf(tileOf(ws, FakeBackend::endpointId("a"))),
                 b = rectOf(tileOf(ws, FakeBackend::endpointId("b")));
    EXPECT_NEAR(a.width(), 5120 * 0.66, 1.0);  // 66 / 34 on an ultrawide
    EXPECT_NEAR(b.width(), 5120 * 0.34, 1.0);
    EXPECT_NEAR(b.x(), a.width(), 0.5);
    EXPECT_NEAR(a.height(), 1408, 0.5);  // DIP inside the stage, not the raw display
    EXPECT_EQ(tileOf(ws, FakeBackend::endpointId("a")).value("displayIndex").toInt(), 0);
    EXPECT_EQ(tileOf(ws, FakeBackend::endpointId("a")).value("fitMode").toString(), "contain");  // DISP-008
    EXPECT_FALSE(backend.only("save_topology:").isEmpty());  // derived profile was handed to the backend to persist
    EXPECT_FALSE(backend.only("topology:").isEmpty());
    // The first tile is focused once there is something to focus (§11.1 step 9).
    EXPECT_EQ(ws.focusedTileId(), tileOf(ws, FakeBackend::endpointId("a")).value("id").toString());
}

TEST(Layout, DemoWorkspacesSolveToSixtySixThirtyFourAndThirds) {
    DemoBackend backend(topo("ultrawide-only"));
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setInitialTopology(topo("ultrawide-only"));
    const QRectF forge = rectOf(tileOf(ws, DemoBackend::endpointId("forge")));
    EXPECT_NEAR(forge.width() / 5120, 0.66, 1e-3);
    backend.invokeCommand("workspace.activate", {{"slot", 2}});
    spin(20);
    ASSERT_EQ(ws.tiles()->count(), 3);
    EXPECT_NEAR(rectOf(tileOf(ws, DemoBackend::endpointId("forge"))).width() / 5120, 0.33, 1e-3);
    EXPECT_NEAR(rectOf(tileOf(ws, DemoBackend::endpointId("winbox"))).width() / 5120, 0.34, 1e-3);
    EXPECT_NEAR(rectOf(tileOf(ws, DemoBackend::endpointId("macmini"))).x() / 5120, 0.67, 1e-3);
    EXPECT_EQ(ws.activeWorkspace().value("name").toString(), "Cross-platform QA");
    // Each workspace keeps its own focus; a fresh one focuses its primary endpoint.
    EXPECT_EQ(ws.focusedEndpoint().value("alias").toString(), "forge");
}

TEST(Layout, TilesAreAssignedToTheirDisplays) {
    DemoBackend backend(topo("dual-4k"));
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setInitialTopology(topo("dual-4k"));
    ASSERT_EQ(ws.displays()->count(), 2);
    EXPECT_EQ(tileOf(ws, DemoBackend::endpointId("forge")).value("displayIndex").toInt(), 0);
    EXPECT_EQ(tileOf(ws, DemoBackend::endpointId("winbox")).value("displayIndex").toInt(), 0);
    const QVariantMap mac = tileOf(ws, DemoBackend::endpointId("macmini"));
    EXPECT_EQ(mac.value("displayIndex").toInt(), 1);
    EXPECT_TRUE(mac.value("visible").toBool());
    // Display-local DIP: the second 4K panel is 1920x1080 logical at scale 2 and its tile starts at its own origin.
    EXPECT_NEAR(rectOf(mac).x(), 0, 0.5);
    EXPECT_NEAR(rectOf(mac).width(), 1920, 0.5);
    // Directional focus crosses displays spatially (§11.6).
    ASSERT_TRUE(ws.focusEndpoint(DemoBackend::endpointId("winbox")));
    EXPECT_TRUE(ws.focusDirection("right"));
    EXPECT_EQ(ws.focusedEndpoint().value("alias").toString(), "macmini");
}

TEST(Layout, MaximisePeekAndPipAreTemporaryAndNeverSaved) {
    FakeBackend backend;
    backend.add("a", 1);
    backend.add("b", 2);
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setInitialTopology(topo("ultrawide-only"));
    ASSERT_TRUE(ws.saveLayout());  // turn the automatic layout into a saved workspace
    spin(20);
    ASSERT_EQ(backend.saved.size(), 1u);
    ASSERT_FALSE(ws.layoutIsAutomatic());
    const std::string savedJson = L::workspaceToJson(backend.stored.front().layout);
    const QString a = FakeBackend::endpointId("a"), b = FakeBackend::endpointId("b");
    ASSERT_TRUE(ws.focusEndpoint(a));
    const QRectF before = rectOf(tileOf(ws, a));

    ASSERT_TRUE(ws.toggleMaximise());
    EXPECT_NEAR(rectOf(tileOf(ws, a)).width(), 5120, 0.5);
    EXPECT_TRUE(tileOf(ws, a).value("temporary").toBool());
    EXPECT_FALSE(tileOf(ws, b).value("visible").toBool());
    ASSERT_TRUE(ws.togglePip());  // the other tile floats over the maximised one
    EXPECT_TRUE(tileOf(ws, b).value("visible").toBool());
    EXPECT_TRUE(tileOf(ws, b).value("pip").toBool());
    ASSERT_TRUE(ws.toggleMaximise());
    EXPECT_EQ(rectOf(tileOf(ws, a)), before);
    ASSERT_TRUE(ws.togglePeek());
    EXPECT_TRUE(tileOf(ws, a).value("temporary").toBool());
    ASSERT_TRUE(ws.togglePeek());
    ASSERT_TRUE(ws.swapDirection("right"));
    EXPECT_NEAR(rectOf(tileOf(ws, a)).x(), before.width(), 0.5);  // a is where b was
    ws.clearTemporary();
    EXPECT_EQ(rectOf(tileOf(ws, a)), before);

    spin(20);
    EXPECT_EQ(backend.saved.size(), 1u);  // DISP-007: nothing above wrote to the backend
    EXPECT_EQ(L::workspaceToJson(backend.stored.front().layout), savedJson);
}

TEST(Layout, StableCanvasNeverResizesRemoteExceptOnExplicitRequest) {
    FakeBackend backend;
    backend.add("a", 1);
    backend.add("b", 2);
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setInitialTopology(topo("ultrawide-only"));
    ASSERT_TRUE(ws.focusEndpoint(FakeBackend::endpointId("a")));
    // §38.3: resize, maximise, overview, restore — the remote resolution is never touched.
    ws.toggleMaximise();
    ws.setOverview(true);
    ws.setOverview(false);
    ws.toggleMaximise();
    ws.setStageRect(0, 0, 32, 3000, 1000);
    spin(1200);  // longer than the adaptive-focus debounce would be
    EXPECT_EQ(ws.remoteResizeRequests(), 0);
    EXPECT_TRUE(backend.only("resize:").isEmpty());
    // The explicit one-off command asks once, for the tile's pixel size (even, clamped).
    ASSERT_TRUE(ws.requestRemoteResize());
    ASSERT_EQ(backend.only("resize:").size(), 1);
    EXPECT_EQ(backend.only("resize:").front(), "resize:a:1980x1000");
    spin(300);
    EXPECT_EQ(ws.remoteResizeRequests(), 1);
    // An endpoint that cannot resize says so instead of pretending.
    backend.ep("b")->dynamicResolution = false;
    backend.publish();
    ASSERT_TRUE(ws.focusEndpoint(FakeBackend::endpointId("b")));
    Spy note(&ws, &WorkspaceController::notification);
    EXPECT_FALSE(ws.requestRemoteResize());
    ASSERT_FALSE(note.isEmpty());
    EXPECT_TRUE(note.last().at(2).toString().contains("Not supported"));
}

TEST(Layout, UndockCollapsesOntoLaptopAndDockRestoresTheDeskLayout) {
    const L::Topology desk = topo("ultrawide-portraits"), laptop = topo("laptop");
    DemoBackend backend(desk);
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setDebounce(kFast);
    ws.setInitialTopology(desk);
    ASSERT_EQ(ws.displays()->count(), 3);
    const QString forge = DemoBackend::endpointId("forge"), winbox = DemoBackend::endpointId("winbox"),
                  mac = DemoBackend::endpointId("macmini"), tensor = DemoBackend::endpointId("tensor");
    QHash<QString, QRectF> deskRects;
    QHash<QString, int> deskDisplays;
    for (const QVariantMap& t : ws.tiles()->rows()) {
        deskRects.insert(t.value("endpointId").toString(), rectOf(t));
        deskDisplays.insert(t.value("endpointId").toString(), t.value("displayIndex").toInt());
        EXPECT_TRUE(t.value("visible").toBool());
    }
    ASSERT_EQ(deskRects.size(), 4);
    EXPECT_FALSE(ws.remapped());
    const std::string savedBefore = L::workspaceToJson(backend.workspaceInfos().front().layout);
    const int endpointsBefore = backend.endpoints()->count();
    const QString sessionBefore = backend.endpoint(forge).value("sessionId").toString();
    ASSERT_TRUE(ws.focusEndpoint(forge));

    Spy applied(&ws, &WorkspaceController::topologyApplied);
    ws.onDisplayChange(laptop);  // undock
    EXPECT_EQ(ws.topologyState(), "settling");
    EXPECT_EQ(applied.count(), 0);  // nothing moves until the topology settles (§27.4)
    spin(120);
    ASSERT_EQ(applied.count(), 1);
    EXPECT_EQ(ws.topologyState(), "stable");
    ASSERT_EQ(ws.displays()->count(), 1);
    EXPECT_TRUE(ws.remapped());
    // The primary (focused) endpoint keeps the main area of the laptop; the others go to the compact strip.
    const QVariantMap main = tileOf(ws, forge);
    EXPECT_TRUE(main.value("visible").toBool());
    EXPECT_FALSE(main.value("compact").toBool());
    EXPECT_GT(rectOf(main).height(), 600);
    int strip = 0;
    for (const QString& ep : {winbox, mac, tensor}) {
        const QVariantMap t = tileOf(ws, ep);
        EXPECT_EQ(t.value("displayIndex").toInt(), 0);
        EXPECT_FALSE(t.value("reason").toString().isEmpty());
        if (t.value("compact").toBool())
            ++strip;
        else
            EXPECT_TRUE(t.value("overviewOnly").toBool());
    }
    EXPECT_GE(strip, 1);
    EXPECT_EQ(ws.focusedEndpoint().value("alias").toString(), "forge");  // focus survived: its tile is still visible
    // No session was touched and the saved desk layout is byte-for-byte the same (DISP-006).
    EXPECT_EQ(backend.endpoints()->count(), endpointsBefore);
    EXPECT_EQ(backend.endpoint(forge).value("sessionId").toString(), sessionBefore);
    EXPECT_EQ(L::workspaceToJson(backend.workspaceInfos().front().layout), savedBefore);

    ws.onDisplayChange(desk);  // dock again
    spin(120);
    ASSERT_EQ(applied.count(), 2);
    EXPECT_FALSE(ws.remapped());
    for (const QVariantMap& t : ws.tiles()->rows()) {
        const QString ep = t.value("endpointId").toString();
        const QRectF r = rectOf(t), want = deskRects.value(ep);
        EXPECT_NEAR(r.x(), want.x(), 0.01);
        EXPECT_NEAR(r.y(), want.y(), 0.01);
        EXPECT_NEAR(r.width(), want.width(), 0.01);
        EXPECT_NEAR(r.height(), want.height(), 0.01);
        EXPECT_EQ(t.value("displayIndex").toInt(), deskDisplays.value(ep));
    }
}

TEST(Layout, FlappingDockIsDebouncedAndFocusedEndpointSurvivesOverviewOnlyCollapse) {
    const L::Topology desk = topo("dual-4k");
    L::Topology one = desk;
    one.displays.pop_back();
    DemoBackend backend(desk);
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setDebounce(kFast);
    ws.setInitialTopology(desk);
    Spy applied(&ws, &WorkspaceController::topologyApplied), dropped(&ws, &WorkspaceController::inputFocusDropped);
    // A dock that flaps back to where it started changes nothing.
    ws.onDisplayChange(one);
    EXPECT_EQ(ws.topologyState(), "settling");
    ws.onDisplayChange(desk);
    spin(120);
    EXPECT_EQ(applied.count(), 0);
    EXPECT_EQ(ws.topologyState(), "stable");
    // Overview-only collapse policy: the focused endpoint (on the display that goes away) is priority 1 and takes
    // the remaining display; the tiles it displaces are kept for the overview, not drawn.
    L::WorkspaceLayout layout = backend.workspaceInfos().front().layout;
    layout.policy.collapse = L::CollapsePolicy::OverviewOnly;
    backend.saveWorkspace(layout, false);
    spin(20);
    ASSERT_TRUE(ws.focusEndpoint(DemoBackend::endpointId("macmini")));  // lives on the second display
    ws.onDisplayChange(one);
    spin(120);
    EXPECT_EQ(applied.count(), 1);
    EXPECT_EQ(dropped.count(), 0);
    EXPECT_EQ(ws.focusedEndpoint().value("alias").toString(), "macmini");
    const QVariantMap mac = tileOf(ws, DemoBackend::endpointId("macmini"));
    EXPECT_TRUE(mac.value("visible").toBool());
    EXPECT_EQ(mac.value("displayIndex").toInt(), 0);
    for (const char* alias : {"forge", "winbox"}) {
        const QVariantMap t = tileOf(ws, DemoBackend::endpointId(alias));
        EXPECT_TRUE(t.value("overviewOnly").toBool());
        EXPECT_FALSE(t.value("visible").toBool());
        EXPECT_EQ(t.value("reason").toString(), "displaced_by_primary");
    }
    // Clearing the focus lets the layout's own primary endpoint have the display again.
    ws.clearFocus();
    EXPECT_TRUE(tileOf(ws, DemoBackend::endpointId("forge")).value("visible").toBool());
}

TEST(Layout, ZoneEditorUsesLayoutLibraryAndSavesThroughBackend) {
    FakeBackend backend;
    backend.add("a", 1);
    backend.add("b", 2);
    backend.add("c", 3);
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setInitialTopology(topo("ultrawide-only"));
    ASSERT_TRUE(ws.editBegin(0));
    EXPECT_EQ(ws.editZones().size(), 3);  // seeded from the layout on screen (33/34/33)
    ASSERT_TRUE(ws.editApplyTemplate("66/34"));
    ASSERT_EQ(ws.editZones().size(), 2);
    EXPECT_NEAR(ws.editZones()[0].toMap().value("w").toDouble(), 0.66, 1e-9);
    EXPECT_FALSE(ws.editSnapLinesX().isEmpty());
    // Nudge the divider left by 1%: 65/35, the neighbour follows (gap-free).
    ASSERT_TRUE(ws.editResize("auto-x", -0.01));
    EXPECT_NEAR(ws.editZones()[0].toMap().value("w").toDouble(), 0.65, 1e-9);
    EXPECT_NEAR(ws.editZones()[1].toMap().value("x").toDouble(), 0.65, 1e-9);
    // Snapping: moving from 65% by +1.5% lands on the 2/3 snap line, not on 66.5%.
    ASSERT_TRUE(ws.editResize("auto-x", 0.015));
    EXPECT_NEAR(ws.editZones()[0].toMap().value("w").toDouble(), 2.0 / 3.0, 1e-9);
    // Minimum size is enforced by the library and reported, not silently clamped.
    EXPECT_FALSE(ws.editResize("auto-x", -0.62));
    EXPECT_FALSE(ws.editMessage().isEmpty());
    // Split the second zone top/bottom, rename, merge back, split again.
    ws.editSelect(1);
    ASSERT_TRUE(ws.editSplit(false, 0.5));
    ASSERT_EQ(ws.editZones().size(), 3);
    ASSERT_TRUE(ws.editRename("Main/Logs"));
    EXPECT_FALSE(ws.editRename(""));
    ASSERT_TRUE(ws.editMerge());
    ASSERT_EQ(ws.editZones().size(), 2);
    ASSERT_TRUE(ws.editSplit(false, 0.5));
    // Percentage entry.
    ws.editSelect(-1);
    EXPECT_FALSE(ws.editSetPercent("0 0 90 100"));  // would overlap its neighbours
    ASSERT_TRUE(ws.editSetPercent("0 0 60 100"));
    EXPECT_TRUE(backend.saved.empty());  // nothing saved until apply
    ASSERT_TRUE(ws.editApply());
    spin(20);
    ASSERT_EQ(backend.saved.size(), 1u);
    const L::WorkspaceLayout& saved = backend.saved.front();
    EXPECT_EQ(saved.zones.size(), 3u);
    ASSERT_EQ(saved.tiles.size(), 3u);
    EXPECT_TRUE(saved.preferredTopology.has_value());  // bound to the topology it was made on
    std::set<remotewm::ZoneId> zoneIds;
    for (const auto& z : saved.zones) {
        EXPECT_FALSE(z.id.isNil());
        zoneIds.insert(z.id);
        EXPECT_EQ(z.display, "main");
    }
    EXPECT_EQ(zoneIds.size(), 3u);
    for (const auto& t : saved.tiles) {
        EXPECT_TRUE(zoneIds.count(t.zoneId));
        EXPECT_FALSE(t.id.isNil());
    }
    // The shell now shows the saved workspace, with the leftmost endpoint in the 60% zone.
    EXPECT_FALSE(ws.layoutIsAutomatic());
    EXPECT_NEAR(rectOf(tileOf(ws, FakeBackend::endpointId("a"))).width() / 5120, 0.60, 1e-6);
    EXPECT_FALSE(ws.editing());
    // Keyboard resize of the focused tile's zone also goes through the library and is saved.
    ASSERT_TRUE(ws.focusEndpoint(FakeBackend::endpointId("a")));
    ASSERT_TRUE(ws.resizeDirection("right"));
    spin(20);
    EXPECT_EQ(backend.saved.size(), 2u);
    EXPECT_GT(rectOf(tileOf(ws, FakeBackend::endpointId("a"))).width() / 5120, 0.60);
    // Fit mode is a saved per-tile setting.
    ASSERT_TRUE(ws.cycleFit());
    spin(20);
    EXPECT_EQ(tileOf(ws, FakeBackend::endpointId("a")).value("fitMode").toString(), "cover");
    EXPECT_EQ(backend.saved.back().tiles.front().fit, L::FitMode::Cover);
}

TEST(Layout, EditingOnAnotherTopologySavesAVariantNotTheDeskLayout) {
    const L::Topology desk = topo("dual-4k"), laptop = topo("laptop");
    DemoBackend backend(desk);
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setDebounce(kFast);
    ws.setInitialTopology(desk);
    const std::string deskLayout = L::workspaceToJson(backend.workspaceInfos().front().layout);
    ws.onDisplayChange(laptop);
    spin(120);
    ASSERT_TRUE(ws.remapped());
    ASSERT_TRUE(ws.editBegin(0));
    ASSERT_TRUE(ws.editApplyTemplate("50/50"));
    ASSERT_TRUE(ws.editApply());
    spin(20);
    const auto variants = [&] {
        return std::count_if(backend.workspaceInfos().begin(), backend.workspaceInfos().end(),
                             [](const WorkspaceInfo& w) { return !w.variantOf.isEmpty(); });
    };
    EXPECT_EQ(variants(), 1);  // a workspace of its own beside the base, kept by the backend
    EXPECT_TRUE(settings.legacyVariantKeys().isEmpty());
    EXPECT_TRUE(ws.layoutIsVariant());
    EXPECT_EQ(L::workspaceToJson(backend.workspaceInfos().front().layout), deskLayout);   // DISP-005/006
    EXPECT_NEAR(rectOf(tileOf(ws, DemoBackend::endpointId("forge"))).width(), 720, 0.5);  // 50% of the 1440-DIP panel
    // Back at the desk the original layout is used; the variant waits for the next undock.
    ws.onDisplayChange(desk);
    spin(120);
    EXPECT_FALSE(ws.layoutIsVariant());
    EXPECT_FALSE(ws.remapped());
    EXPECT_EQ(tileOf(ws, DemoBackend::endpointId("macmini")).value("displayIndex").toInt(), 1);
    ws.onDisplayChange(laptop);
    spin(120);
    EXPECT_TRUE(ws.layoutIsVariant());
    ASSERT_TRUE(ws.revertLayout());
    EXPECT_EQ(variants(), 0);
    EXPECT_FALSE(ws.layoutIsVariant());
}

TEST(Layout, KnownProfileIsReusedWhenTheDockRenamesConnectors) {
    FakeBackend backend;
    backend.add("a", 1);
    ShellSettings settings;
    WorkspaceController ws(&backend, &settings);
    ws.setDebounce(kFast);
    L::Topology t = topo("dual-4k");
    ws.setInitialTopology(t);
    const remotewm::TopologyProfileId first = ws.profile().id;
    ASSERT_EQ(backend.topologyProfiles().size(), 1u);
    for (auto& d : t.displays)
        d.connector = "DP-" + std::to_string(7 + (&d - t.displays.data()));  // dock re-enumerated
    ws.onDisplayChange(t);
    spin(120);
    EXPECT_EQ(ws.profile().id, first);  // fuzzy match (§11.4), not a new profile
    EXPECT_EQ(backend.topologyProfiles().size(), 1u);
}
