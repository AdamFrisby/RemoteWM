// One QQuickWindow per display, all sharing one backend/workspace/shell (DISP-001), using the real QML.
#include <gtest/gtest.h>

#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>

#include "demo_backend.h"
#include "fake_backend.h"
#include "shell_controller.h"
#include "shell_settings.h"
#include "window_manager.h"
#include "workspace_controller.h"

namespace L = remotewm::layout;

namespace {
struct Ui {
    DemoBackend backend;
    ShellSettings settings;
    WorkspaceController workspace{&backend, &settings};
    ShellController shell{&backend, &workspace, &settings};
    QQmlApplicationEngine engine;
    std::unique_ptr<WindowManager> windows;

    explicit Ui(const L::Topology& desk) : backend(desk) {
        workspace.setDebounce(L::DebounceConfig{std::chrono::milliseconds(20), std::chrono::milliseconds(200)});
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("workspace", &workspace);
        engine.rootContext()->setContextProperty("shell", &shell);
        engine.rootContext()->setContextProperty("settings", &settings);
        engine.rootContext()->setContextProperty("headless", true);
        windows = std::make_unique<WindowManager>(&engine, &workspace, &shell, WindowManager::Options{});
    }
    // Visible items of a QML type in a window (visual tree).
    static int count(QQuickItem* root, const char* type) {
        int n =
            QString::fromLatin1(root->metaObject()->className()).startsWith(QLatin1String(type)) && root->isVisible()
                ? 1
                : 0;
        for (QQuickItem* child : root->childItems())
            n += count(child, type);
        return n;
    }
    int tilesIn(QQuickWindow* w) { return count(w->contentItem(), "Tile_QMLTYPE"); }
};
}  // namespace

TEST(Windows, FullscreenRoundTripKeepsWindowsAndRestoresGeometry) {
    Ui ui(WindowManager::topologyFromScreens(false));
    ASSERT_TRUE(ui.windows->start());
    spin(50);
    const auto list = ui.windows->displayWindows();
    ASSERT_FALSE(list.isEmpty());
    // Use an interior rectangle so the platform need not clamp the restored frame to the screen edge.
    list.first()->setGeometry(50, 60, 650, 500);
    spin(50);
    const auto before = list.first()->geometry();
    ASSERT_TRUE(ui.shell.invoke("view.fullscreen.toggle"));
    spin(50);
    EXPECT_EQ(list, ui.windows->displayWindows());
    for (auto* window : list)
        EXPECT_EQ(window->visibility(), QWindow::FullScreen);
    ASSERT_TRUE(ui.shell.invoke("view.fullscreen.toggle"));
    spin(50);
    EXPECT_EQ(list.first()->geometry(), before);
    ASSERT_TRUE(ui.shell.invoke("view.host"));
    spin(50);
    for (auto* window : list)
        EXPECT_EQ(window->visibility(), QWindow::Minimized);
}

TEST(Windows, OneWindowPerDisplaySharingTheModels) {
    const L::Topology desk = *L::standardTopology("ultrawide-portraits");
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk)) << ui.windows->lastError().toStdString();
    spin(100);
    const auto windows = ui.windows->displayWindows();
    ASSERT_EQ(windows.size(), 3);
    for (int i = 0; i < 3; ++i) {
        QQuickWindow* w = ui.windows->windowForDisplay(i);
        ASSERT_TRUE(w);
        EXPECT_TRUE(w->isVisible());
        const auto& d = desk.displays[static_cast<std::size_t>(i)].logical;
        EXPECT_EQ(w->geometry(), QRect(int(d.x), int(d.y), int(d.w), int(d.h)));  // on its display
        // The stage each window reported is what its display's zones resolve against.
        EXPECT_NEAR(ui.workspace.stageRect(i).width(), d.w, 0.5);
        EXPECT_LT(ui.workspace.stageRect(i).height(), d.h);  // minus the status rail
    }
    // Code workspace: two tiles on the ultrawide (display 1), one on each portrait display.
    EXPECT_EQ(ui.tilesIn(ui.windows->windowForDisplay(0)), 1);
    EXPECT_EQ(ui.tilesIn(ui.windows->windowForDisplay(1)), 2);
    EXPECT_EQ(ui.tilesIn(ui.windows->windowForDisplay(2)), 1);
    // One model, one focus: changing it is seen by every window at once.
    ASSERT_TRUE(ui.shell.invoke("workspace.activate", {{"slot", 2}}));
    spin(100);
    EXPECT_EQ(ui.tilesIn(ui.windows->windowForDisplay(1)), 3);
    for (QQuickWindow* w : windows)
        EXPECT_TRUE(w->title().contains("demo"));
    // The transient UI lives on exactly one display's window.
    ui.shell.setUiDisplay(2);
    ASSERT_TRUE(ui.shell.invoke("palette.open"));
    spin(50);
    int palettes = 0;
    for (QQuickWindow* w : windows) {
        const int n = Ui::count(w->contentItem(), "CommandPalette_QMLTYPE");
        palettes += n;
        if (n) {
            EXPECT_EQ(w, ui.windows->windowForDisplay(2));
        }
    }
    EXPECT_EQ(palettes, 1);
}

TEST(Windows, HotPlugKeepsSurvivingWindowsAndCollapsesOntoTheLaptop) {
    const L::Topology desk = *L::standardTopology("laptop-external");
    L::Topology laptop;
    laptop.displays.push_back(desk.displays[1]);  // the internal panel stays
    laptop.displays[0].logical.x = 0;
    laptop.displays[0].logical.y = 0;
    laptop.displays[0].primary = true;
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk)) << ui.windows->lastError().toStdString();
    spin(100);
    ASSERT_EQ(ui.windows->displayWindows().size(), 2);
    QPointer<QQuickWindow> external = ui.windows->windowForDisplay(0), panel = ui.windows->windowForDisplay(1);
    const QString session = ui.backend.endpoint(DemoBackend::endpointId("forge")).value("sessionId").toString();

    ui.windows->simulateDisplayChange(laptop);  // undock
    spin(250);
    ASSERT_EQ(ui.windows->displayWindows().size(), 1);
    EXPECT_EQ(ui.windows->windowForDisplay(0), panel.data());  // the laptop panel kept its window…
    EXPECT_TRUE(external.isNull() || !external->isVisible());  // …the external display's window is gone
    EXPECT_EQ(panel->position(), QPoint(0, 0));
    EXPECT_TRUE(ui.workspace.remapped());
    EXPECT_GE(ui.tilesIn(panel), 2);  // primary endpoint + compact strip
    EXPECT_EQ(ui.backend.endpoint(DemoBackend::endpointId("forge")).value("sessionId").toString(),
              session);  // sessions untouched

    ui.windows->simulateDisplayChange(desk);  // dock
    spin(250);
    ASSERT_EQ(ui.windows->displayWindows().size(), 2);
    EXPECT_EQ(ui.windows->windowForDisplay(1), panel.data());
    EXPECT_FALSE(ui.workspace.remapped());
    EXPECT_EQ(ui.tilesIn(ui.windows->windowForDisplay(0)), 2);
    EXPECT_EQ(ui.tilesIn(ui.windows->windowForDisplay(1)), 1);
    // The composed screenshot covers both displays.
    const QImage shot = ui.windows->grabAll();
    EXPECT_EQ(shot.size(), QSize(2560 + 1440, 1440));
}
