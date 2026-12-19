// Desktop mode (ADR 0010): DesktopController against the fake backend, and the real QML surface (offscreen)
// against the demo backend.
#include <gtest/gtest.h>

#include <QFile>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QNetworkInterface>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QUdpSocket>
#include <cmath>

#include "demo_backend.h"
#include "desktop_controller.h"
#include "fake_backend.h"
#include "onboarding.h"
#include "platform/app_shortcut.h"
#include "platform/desktop_integration.h"
#include "problem_report.h"
#include "remotewm/base/host_announcement.h"
#include "remotewm/input/keymap.h"
#include "shell_controller.h"
#include "shell_settings.h"
#include "window_manager.h"
#include "workspace_controller.h"

namespace in = remotewm::input;
namespace L = remotewm::layout;

namespace {
L::Topology topology(std::initializer_list<QRect> displays) {
    L::Topology t;
    int i = 0;
    for (const QRect& r : displays) {
        L::DisplayInfo d;
        d.connector = "TEST-" + std::to_string(++i);
        d.vendor = "RemoteWM";
        d.product = "Test";
        d.serial = std::to_string(i);
        d.name = d.connector;
        d.logical = {double(r.x()), double(r.y()), double(r.width()), double(r.height())};
        d.pixels = {r.width(), r.height()};
        d.primary = i == 1;
        t.displays.push_back(d);
    }
    return t;
}
const QRect kFullHd(0, 0, 1920, 1080);
const int kBar = 44, kTitle = 30, kBorder = 2;  // defaults of the controller

struct Rig {
    FakeBackend backend;
    ShellSettings settings;
    WorkspaceController workspace{&backend, &settings};
    ShellController shell{&backend, &workspace, &settings};
    std::unique_ptr<DesktopController> desktop;
    std::uint32_t mods = 0;

    explicit Rig(const L::Topology& t = topology({kFullHd}), bool start = true) {
        backend.add("forge", 1);
        backend.add("mac", 2);
        backend.applySizeCommands = true;
        backend.applyWindowCommands = true;
        workspace.setInitialTopology(t);
        if (start)
            enter();
    }
    void enter() {
        desktop = std::make_unique<DesktopController>(&backend, &workspace, &shell);
        desktop->setSaveDelayMs(1'000'000);  // tests flush explicitly
        shell.setMode("desktop");
        sync();
        backend.log.clear();
    }
    void sync() {
        spin(5);  // the controller reads the backend's rows once they have settled
        desktop->syncNow();
    }
    QVariantMap row(const QString& id) const { return desktop->windows()->byId(id); }
    QRect frame(const QString& id) const {
        const QVariantMap r = row(id);
        return QRect(r.value("x").toInt(), r.value("y").toInt(), r.value("w").toInt(), r.value("h").toInt());
    }
    // Physical key the way a platform delivers it (modifier state tracked like a real keyboard).
    bool key(in::Usage usage, bool pressed, bool repeat = false) {
        if (const std::uint32_t bit = in::modifierBitFor(usage))
            mods = pressed ? (mods | bit) : (mods & ~bit);
        in::KeyEvent ev;
        ev.usage = usage;
        ev.pressed = pressed;
        ev.repeat = repeat;
        ev.modifiers = mods;
        if (!(mods & (in::ModCtrl | in::ModAlt | in::ModSuper)))
            ev.unicode = in::usLayoutChar(usage, mods & in::ModShift);
        return shell.processKey(ev, remotewm::shell::usageToQtKey(usage),
                                static_cast<int>(remotewm::shell::toQtMods(mods).toInt()),
                                ev.unicode ? QString::fromUcs4(&ev.unicode, 1) : QString());
    }
    void tap(in::Usage usage) {
        key(usage, true);
        key(usage, false);
    }
    void chord(std::initializer_list<in::Usage> modifiers, in::Usage usage) {
        for (in::Usage m : modifiers)
            key(m, true);
        tap(usage);
        for (auto it = std::rbegin(modifiers); it != std::rend(modifiers); ++it)
            key(*it, false);
    }
    QStringList sizes() const { return backend.only("size:"); }
    QStringList keysSent() const { return backend.only("key:"); }
};
}  // namespace

// ---------------------------------------------------------------- controller ----

TEST(Desktop, SearchRulesAndSessionsFollowTheSelectedWindow) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600},
                               {{"wmClass", "kate"}, {"desktopFile", "org.kde.kate"}, {"title", "notes - Kate"}});
    r.backend.addDesktopWindow("b", "mac", 12, {640, 480}, {{"wmClass", "firefox"}});
    r.sync();
    r.desktop->minimise("a");
    QVariantMap hit;
    for (const auto& item : r.desktop->desktopSearchItems())
        if (item.toMap().value("title") == "notes - Kate")
            hit = item.toMap();
    ASSERT_EQ(hit.value("kind"), "window");
    EXPECT_TRUE(r.desktop->runCommand(hit.value("id").toString(), hit.value("args").toMap()));
    EXPECT_EQ(r.desktop->activeWindowId(), "a");
    EXPECT_FALSE(r.desktop->runCommand("desktop.app.launch", {{"appId", "unknown"}}));
    r.desktop->windowAction("a", "rule");
    ASSERT_EQ(r.desktop->rules().size(), 1);
    EXPECT_TRUE(r.desktop->saveSessionWithFeedback("   ").contains("name"));
    EXPECT_TRUE(r.desktop->saveSession("Writing"));
    EXPECT_TRUE(r.desktop->saveSessionWithFeedback("Writing").contains("already"));
    EXPECT_FALSE(r.desktop->saveSession(" Writing "));
    r.desktop->flushPersistence();
    r.shell.setMode("tiles");
    r.shell.setMode("desktop");
    r.sync();
    EXPECT_EQ(r.desktop->sessions().value("Writing").toList().size(), 1);
    ASSERT_EQ(r.desktop->rules().size(), 1);
    const auto savedRules = r.desktop->rules();
    r.desktop->removeRule(r.desktop->rules().firstKey());
    ASSERT_FALSE(r.desktop->undoRemovalLabel().isEmpty());
    r.desktop->undoRemoval();
    EXPECT_EQ(r.desktop->rules(), savedRules);
    r.desktop->removeRule(r.desktop->rules().firstKey());
    r.desktop->minimise("a");
    r.desktop->restoreSession("Writing");
    EXPECT_EQ(r.desktop->activeWindowId(), "a");
    r.desktop->removeSession("Writing");
    EXPECT_TRUE(r.desktop->sessions().isEmpty());
    EXPECT_TRUE(r.desktop->rules().isEmpty());
}

TEST(Desktop, LocalShortcutUsesOnlyACatalogueIdAndDoesNotOverwrite) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const auto save = [&](const QString& id) {
        return remotewm::shell::saveAppShortcut(temp.path(), QCoreApplication::applicationFilePath(),
                                                "Editor\\name\nExec=bad", FakeBackend::endpointId("forge"), id);
    };
    EXPECT_FALSE(save("../path"));
    EXPECT_FALSE(save("editor --arg"));
    EXPECT_FALSE(save("-bad"));
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN)
    ASSERT_TRUE(save("editor.desktop"));
    EXPECT_FALSE(save("editor.desktop"));
    const auto files = QDir(temp.path()).entryList(QDir::Files);
    ASSERT_EQ(files.size(), 1);
#ifdef Q_OS_LINUX
    QFile file(temp.filePath(files.first()));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto bytes = file.readAll();
    EXPECT_EQ(bytes.count("\nExec="), 1);
    EXPECT_TRUE(bytes.endsWith(" editor.desktop\n"));
#endif
#endif
}

TEST(Desktop, ReconnectingKeepsPlacementWithoutOldPixelsOrInput) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600}, {{"wmClass", "kate"}});
    r.sync();
    const auto x = r.row("a").value("x");
    r.backend.ep("forge")->reconnecting = true;
    r.backend.publish();
    r.backend.removeWindow("a");
    r.sync();
    ASSERT_FALSE(r.row("a").isEmpty());
    EXPECT_FALSE(r.row("a").value("live").toBool());
    EXPECT_TRUE(r.row("a").value("surfaceId").toString().isEmpty());
    EXPECT_TRUE(r.shell.targetWindowId().isEmpty());
    r.backend.ep("forge")->reconnecting = false;
    r.backend.publish();
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600}, {{"wmClass", "kate"}});
    r.sync();
    EXPECT_EQ(r.row("a").value("x"), x);
    EXPECT_TRUE(r.row("a").value("live").toBool());
    r.backend.removeWindow("a");
    r.sync();
    EXPECT_TRUE(r.row("a").isEmpty());
}

TEST(Desktop, SessionPreservesTwoWindowsOfOneAppAndHostSearchScopesTitles) {
    Rig r;
    for (const QString& id : {QString("a"), QString("b")})
        r.backend.addDesktopWindow(id, "forge", id == "a" ? 11 : 12, {800, 600},
                                   {{"wmClass", "kate"}, {"desktopFile", "org.kde.kate"}, {"title", "notes - Kate"}});
    r.backend.addDesktopWindow("c", "mac", 13, {640, 480}, {{"wmClass", "other"}, {"title", "notes - Other"}});
    r.sync();
    int found = 0;
    for (const auto& item : r.shell.paletteSearch("notes @forge", 12)) {
        auto row = item.toMap();
        if (row.value("kind") != "window")
            continue;
        EXPECT_TRUE(row.value("title").toString().contains("Kate"));
        ++found;
    }
    EXPECT_EQ(found, 2);
    ASSERT_TRUE(r.desktop->saveSession("Editors"));
    EXPECT_EQ(r.desktop->sessions().value("Editors").toList().size(), 2);
    r.desktop->setStartupSession("Editors");
    EXPECT_EQ(r.desktop->startupSession(), "Editors");
    r.desktop->minimise("a");
    r.desktop->minimise("b");
    r.desktop->restoreSession("Editors");
    EXPECT_TRUE(r.desktop->restoreStatus().isEmpty());
    r.desktop->removeSession("Editors");
    EXPECT_TRUE(r.desktop->startupSession().isEmpty());
    r.desktop->undoRemoval();
    EXPECT_EQ(r.desktop->startupSession(), "Editors");
    EXPECT_EQ(r.desktop->sessions().value("Editors").toList().size(), 2);
    r.desktop->removeSession("Editors");
    ASSERT_TRUE(r.desktop->saveSession("Editors"));
    EXPECT_TRUE(r.desktop->undoRemoval().contains("newer"));
    EXPECT_TRUE(r.desktop->startupSession().isEmpty());
    r.desktop->removeSession("Editors");
    r.backend.setShield(true);
    EXPECT_TRUE(r.desktop->undoRemovalLabel().isEmpty());
}

TEST(Desktop, ShortcutsRejectCollisionsAndNotificationsClearOnShield) {
    Rig r;
    const auto defaults = r.desktop->keymap();
    ASSERT_GT(defaults.size(), 1);
    EXPECT_FALSE(r.desktop->rebind(0, "A").isEmpty());
    EXPECT_FALSE(r.desktop->rebind(0, defaults.at(1).toMap().value("keys").toString()).isEmpty());
    EXPECT_TRUE(r.desktop->rebind(0, "Ctrl+Alt+Shift+F8").isEmpty());
    EXPECT_NE(defaults, r.desktop->keymap());
    r.desktop->resetBindings();
    EXPECT_EQ(defaults, r.desktop->keymap());
    for (int i = 0; i < 55; ++i)
        emit r.backend.notification("warn", QString::number(i), "Body");
    ASSERT_EQ(r.desktop->notices().size(), 50);
    EXPECT_EQ(r.desktop->notices().first().toMap().value("title"), "54");
    r.backend.setShield(true);
    emit r.backend.notification("info", "hidden", {});
    EXPECT_TRUE(r.desktop->notices().isEmpty());
}

TEST(Desktop, RowsCarryTheContractAndNewWindowsCascade) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600}, {{"wmClass", "kate"}, {"title", "notes.txt - Kate"}});
    r.backend.addDesktopWindow("b", "mac", 12, {640, 480}, {{"wmClass", "firefox"}});
    r.sync();
    ASSERT_EQ(r.desktop->windows()->count(), 2);
    const QVariantMap a = r.row("a");
    for (const char* field : {"id",
                              "endpointId",
                              "endpointName",
                              "hostColor",
                              "title",
                              "appKey",
                              "iconUrl",
                              "desktop",
                              "minimised",
                              "maximised",
                              "active",
                              "urgent",
                              "focusedByOther",
                              "focusClientName",
                              "focusClientColor",
                              "surfaceId",
                              "x",
                              "y",
                              "w",
                              "h",
                              "z",
                              "sticky",
                              "alwaysOnTop"})
        EXPECT_TRUE(a.contains(field)) << field;
    EXPECT_EQ(a.value("appKey").toString(), "kate");
    EXPECT_EQ(a.value("endpointName").toString(), "forge");
    EXPECT_EQ(a.value("hostColor").toString(), "#4FC3F7");
    EXPECT_EQ(a.value("surfaceId").toString(), "surface:own-a");
    // Frame = remote size plus the local decoration; the two windows do not sit on top of each other.
    EXPECT_EQ(r.frame("a").size(), QSize(800 + 2 * kBorder, 600 + kTitle + 2 * kBorder));
    EXPECT_NE(r.frame("a").topLeft(), r.frame("b").topLeft());
    EXPECT_TRUE(r.desktop->workArea(0).contains(r.frame("a")));
    // The window that appeared last is active, on top, and is the shell's input target (remote focus asked for).
    EXPECT_EQ(r.desktop->activeWindowId(), "b");
    EXPECT_TRUE(r.row("b").value("active").toBool());
    EXPECT_GT(r.row("b").value("z").toInt(), r.row("a").value("z").toInt());
    EXPECT_EQ(r.shell.targetWindowId(), "b");
    EXPECT_TRUE(r.backend.log.contains("window:b:focus"));
    EXPECT_EQ(r.shell.inputOwner(), "RemoteFocused");
    EXPECT_EQ(r.backend.tiers.value("b"), "focused");
    EXPECT_EQ(r.backend.tiers.value("a"), "visible");
    EXPECT_EQ(r.desktop->workArea(0), QRectF(0, 0, 1920, 1080 - kBar));
}

TEST(Desktop, LocalRaisePublishesOneStackBeforeTheNextKey) {
    Rig r;
    for (int i = 0; i < 12; ++i)
        r.backend.addDesktopWindow(QString::number(i), "forge", 11 + i, {400, 300});
    r.sync();
    r.desktop->activate("11");
    r.backend.log.clear();
    int changes = 0;
    auto* rows = r.desktop->windows();
    const auto connection = QObject::connect(rows, &QAbstractItemModel::dataChanged, rows, [&] {
        ++changes;
        EXPECT_TRUE(r.row("0").value("active").toBool());
        EXPECT_FALSE(r.row("11").value("active").toBool());
        EXPECT_GT(r.row("0").value("z").toInt(), r.row("11").value("z").toInt());
    });
    r.desktop->activate("0");
    QObject::disconnect(connection);
    EXPECT_EQ(changes, 1);
    EXPECT_EQ(r.shell.targetWindowId(), "0");
    r.tap(in::key::H);
    EXPECT_EQ(r.keysSent(), (QStringList{"key:forge:down:H:win=11", "key:forge:up:H:win=11"}));
}

TEST(Desktop, FullyCoveredSurfaceResumesForOverview) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {400, 300});
    r.backend.addDesktopWindow("b", "forge", 12, {800, 600});
    r.sync();
    r.desktop->toggleMaximise("b");
    r.sync();
    EXPECT_EQ(r.backend.tiers.value("a"), "hidden");
    EXPECT_EQ(r.backend.tiers.value("b"), "focused");
    r.desktop->showOverview();
    EXPECT_EQ(r.backend.tiers.value("a"), "visible");
}

TEST(Desktop, NearbyHostsRequireOptInAndStopWhenShielded) {
    FakeBackend backend;
    EXPECT_FALSE(backend.listeningForHosts());
    ASSERT_TRUE(backend.nearbyHosts().isEmpty());
    backend.setShield(true);
    EXPECT_FALSE(backend.listenForHosts(true));
    backend.setShield(false);
    if (!backend.listenForHosts(true))
        GTEST_SKIP() << "UDP unavailable";
    EXPECT_TRUE(backend.listeningForHosts());
    // Send only to this machine, never broadcast a test service.
    for (const auto& iface : QNetworkInterface::allInterfaces()) {
        if (!iface.flags().testFlag(QNetworkInterface::IsUp) || iface.flags().testFlag(QNetworkInterface::IsLoopBack))
            continue;
        for (const auto& entry : iface.addressEntries()) {
            auto local = entry.ip();
            if (local.protocol() != QAbstractSocket::IPv4Protocol || entry.prefixLength() <= 0 ||
                local == entry.broadcast() || local.isLoopback())
                continue;
            QUdpSocket sender;
            if (!sender.bind(local))
                continue;
            const auto packet = QByteArray::fromStdString(remotewm::discovery::announcement(17777));
            for (int i = 0; i < 2; ++i)
                ASSERT_EQ(sender.writeDatagram(packet, local, remotewm::discovery::kPort), packet.size());
            spin(100);
            int matches = 0;
            for (const auto& row : backend.nearbyHosts()) {
                auto item = row.toMap();
                if (item.value("address") == local.toString() && item.value("port").toInt() == 17777)
                    ++matches;
            }
            EXPECT_EQ(matches, 1);
            break;
        }
        if (!backend.nearbyHosts().isEmpty())
            break;
    }
    backend.setShield(true);
    EXPECT_FALSE(backend.listeningForHosts());
    EXPECT_TRUE(backend.nearbyHosts().isEmpty());
}

TEST(Desktop, FrameSettingsPersistAcrossModeChanges) {
    Rig r;
    r.desktop->setSetting("titleHeight", 38);
    r.desktop->setSetting("borderWidth", 4);
    r.desktop->setSetting("preferNativeControls", false);
    r.desktop->flushPersistence();
    r.shell.setMode("tiles");
    r.shell.setMode("desktop");
    r.sync();
    EXPECT_EQ(r.desktop->frameMetrics().value("title"), 38);
    EXPECT_EQ(r.desktop->frameMetrics().value("border"), 4);
    EXPECT_EQ(r.desktop->settings().value("preferNativeControls"), false);
}

TEST(Desktop, TilingReflowsLocallyAndRestoresFloatingFrames) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {1300, 600});
    r.backend.addDesktopWindow("b", "mac", 12, {700, 600});
    r.sync();
    const QRect a = r.frame("a"), b = r.frame("b");
    ASSERT_FALSE(r.row("a").value("tiled").toBool());
    r.backend.log.clear();
    r.desktop->setDesktopTiled(0, true);
    const int h = 1080 - kBar;
    EXPECT_EQ(r.frame("a"), QRect(0, 0, 960, h));
    EXPECT_EQ(r.frame("b"), QRect(960, 0, 960, h));
    EXPECT_LT(r.row("a").value("scale").toDouble(), 1);
    r.desktop->activate("a");
    EXPECT_EQ(r.frame("a"), QRect(0, 0, 960, h));
    r.backend.addDesktopWindow("c", "forge", 13, {600, 400});
    r.sync();
    EXPECT_EQ(r.frame("c"), QRect(0, h / 2, 1920, h / 2));
    r.desktop->minimise("c");
    EXPECT_EQ(r.frame("a"), QRect(0, 0, 960, h));
    r.backend.addDesktopWindow("dlg", "forge", 14, {300, 200}, {{"parentId", "a"}, {"modal", true}});
    r.sync();
    EXPECT_FALSE(r.row("dlg").value("tiled").toBool());
    EXPECT_EQ(r.frame("dlg").center().x(), r.frame("a").center().x());
    r.desktop->addDesktop();
    r.desktop->moveWindowToDesktop("b", 1);
    EXPECT_EQ(r.frame("a"), QRect(0, 0, 1920, h));
    EXPECT_EQ(r.frame("b"), b);
    r.desktop->setDesktopTiled(0, false);
    EXPECT_EQ(r.frame("a"), a);
    EXPECT_TRUE(r.sizes().isEmpty());
}

TEST(Desktop, TilingIsPerDisplayAndFollowsTheSavedDesktop) {
    Rig r(topology({kFullHd, QRect(1920, 0, 900, 1600)}));
    r.backend.addDesktopWindow("a", "forge", 11, {600, 400});
    r.backend.addDesktopWindow("b", "forge", 12, {500, 300});
    r.backend.addDesktopWindow("c", "mac", 13, {500, 300});
    r.sync();
    r.desktop->moveWindow("b", 1950, 100);
    r.desktop->moveWindow("c", 1950, 800);
    r.desktop->addDesktop();
    r.desktop->setDesktopTiled(0, true);
    EXPECT_EQ(r.frame("a"), r.desktop->workArea(0).toRect());
    EXPECT_EQ(r.frame("b"), QRect(1920, 0, 900, (1600 - kBar) / 2));
    EXPECT_EQ(r.frame("c").top(), r.frame("b").bottom() + 1);
    r.desktop->renameDesktop(0, "Build");
    r.desktop->moveDesktop(0, 1);
    r.desktop->flushPersistence();
    r.shell.setMode("tiles");
    r.shell.setMode("desktop");
    r.sync();
    ASSERT_EQ(r.desktop->desktops().size(), 2);
    EXPECT_FALSE(r.desktop->desktops()[0].toMap().value("tiled").toBool());
    EXPECT_EQ(r.desktop->desktops()[1].toMap().value("name"), "Build");
    EXPECT_TRUE(r.desktop->desktops()[1].toMap().value("tiled").toBool());
}

TEST(Desktop, MovingAFrameIsLocalOnly) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    r.backend.log.clear();
    r.desktop->moveWindow("a", 400, 300);
    EXPECT_EQ(r.frame("a").topLeft(), QPoint(400, 300));
    // Title-bar drag: the pointer keeps its place on the title bar.
    r.desktop->beginDrag("a", 500, 310);
    r.desktop->dragTo("a", 700, 410);
    r.desktop->endDrag("a", 700, 410);
    EXPECT_EQ(r.frame("a").topLeft(), QPoint(600, 400));
    EXPECT_TRUE(r.sizes().isEmpty());
    EXPECT_TRUE(r.backend.only("window:a:move").isEmpty());
    EXPECT_TRUE(r.backend.only("window:a:resize").isEmpty());
    // A frame can not be dropped where its title bar is unreachable.
    r.desktop->beginDrag("a", 700, 410);
    r.desktop->dragTo("a", 700, 3000);
    r.desktop->endDrag("a", 700, 3000);
    EXPECT_LE(r.frame("a").y() + kTitle, 1080 - kBar);
}

TEST(Desktop, ResizeIsSharedAndShowsThePendingSizeUntilTheEndpointFollows) {
    Rig r;
    r.backend.applySizeCommands = false;  // the endpoint has not answered yet
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600}, {{"minW", 400}, {"minH", 300}});
    r.sync();
    const QRect before = r.frame("a");
    r.desktop->beginResize("a", 2 | 8);  // right + bottom
    r.desktop->resizeBy("a", 100, 50);
    r.desktop->endResize("a");
    EXPECT_EQ(r.sizes().last(), "size:a:resize:900x650");
    EXPECT_EQ(r.frame("a").size(), before.size() + QSize(100, 50));  // the frame follows at once
    EXPECT_TRUE(r.row("a").value("pending").toBool());
    EXPECT_EQ(r.row("a").value("contentW").toInt(), 800);  // remote pixels still at their old size
    r.backend.updateWindow("a", {{"rw", 900}, {"rh", 650}});
    r.sync();
    EXPECT_FALSE(r.row("a").value("pending").toBool());
    EXPECT_EQ(r.row("a").value("contentW").toInt(), 900);
    // Left / top edges keep the opposite corner; the minimum size is honoured.
    const QRect mid = r.frame("a");
    r.desktop->beginResize("a", 1 | 4);
    r.desktop->resizeBy("a", 2000, 2000);
    r.desktop->endResize("a");
    EXPECT_EQ(r.sizes().last(), "size:a:resize:400x300");
    EXPECT_EQ(r.frame("a").bottomRight(), mid.bottomRight());
}

TEST(Desktop, ResizeHonoursIncrementsAndThrottlesRequests) {
    Rig r;
    r.backend.applySizeCommands = false;
    r.backend.addDesktopWindow("t", "forge", 11, {640, 384}, {{"minW", 160}, {"minH", 80}, {"incW", 8}, {"incH", 19}});
    r.sync();
    r.desktop->beginResize("t", 2 | 8);
    for (int i = 1; i <= 40; ++i)
        r.desktop->resizeBy("t", i * 3, i * 2);  // 40 pointer steps in one go
    r.desktop->endResize("t");
    ASSERT_FALSE(r.sizes().isEmpty());
    EXPECT_LE(r.sizes().size(), 3);                        // leading edge + final, not one request per step
    EXPECT_EQ(r.sizes().last(), "size:t:resize:760x460");  // 640 + 15*8, 384 + 4*19
}

TEST(Desktop, MaximiseIsSharedAndAForeignSizeIsScaledToFit) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    const QRect normal = r.frame("a");
    r.desktop->toggleMaximise("a");
    // This client's work area minus its own title bar is what it asks for.
    EXPECT_EQ(r.sizes().last(), QString("size:a:maximise:1920x%1").arg(1080 - kBar - kTitle));
    r.sync();
    EXPECT_TRUE(r.row("a").value("maximised").toBool());
    EXPECT_EQ(r.frame("a"), QRect(0, 0, 1920, 1080 - kBar));
    EXPECT_FALSE(r.row("a").value("letterboxed").toBool());
    // Another client (larger screen) maximises it for its own work area: shown scaled, never cropped.
    r.backend.updateWindow("a", {{"rw", 2560}, {"rh", 1370}});
    r.sync();
    EXPECT_LT(r.row("a").value("scale").toDouble(), 1.0);
    EXPECT_TRUE(r.row("a").value("letterboxed").toBool());
    EXPECT_LE(r.row("a").value("contentW").toInt(), 1920);
    EXPECT_EQ(r.frame("a"), QRect(0, 0, 1920, 1080 - kBar));
    // A smaller one is centred at 1:1, never upscaled.
    r.backend.updateWindow("a", {{"rw", 1280}, {"rh", 700}});
    r.sync();
    EXPECT_DOUBLE_EQ(r.row("a").value("scale").toDouble(), 1.0);
    EXPECT_EQ(r.row("a").value("contentX").toInt(), (1920 - 1280) / 2);
    r.desktop->toggleMaximise("a");
    EXPECT_EQ(r.sizes().last(), "size:a:restore:-1x-1");
    r.sync();
    EXPECT_FALSE(r.row("a").value("maximised").toBool());
    EXPECT_EQ(r.frame("a").topLeft(), normal.topLeft());
}

TEST(Desktop, MinimiseIsLocalAndPausesTheStreamCloseIsShared) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.backend.addDesktopWindow("b", "forge", 12, {800, 600});
    r.sync();
    r.backend.log.clear();
    r.desktop->minimise("b");
    EXPECT_TRUE(r.row("b").value("minimised").toBool());
    EXPECT_FALSE(r.row("b").value("visible").toBool());
    EXPECT_TRUE(r.backend.only("window:b:").isEmpty());  // the endpoint is never told to minimise
    EXPECT_EQ(r.backend.tiers.value("b"), "hidden");     // …but its stream pauses
    EXPECT_EQ(r.desktop->activeWindowId(), "a");         // focus moves on
    EXPECT_TRUE(r.backend.log.contains("window:a:focus"));
    r.desktop->toggleMinimise("b");  // task bar click on a minimised window
    EXPECT_FALSE(r.row("b").value("minimised").toBool());
    EXPECT_EQ(r.backend.tiers.value("b"), "focused");
    r.desktop->toggleMinimise("b");  // …and on the active one
    EXPECT_TRUE(r.row("b").value("minimised").toBool());
    r.desktop->close("a");
    EXPECT_TRUE(r.backend.log.contains("window:a:close"));
    r.sync();
    EXPECT_TRUE(r.row("a").isEmpty());
    EXPECT_EQ(r.desktop->activeWindowId(), "");  // only a minimised window is left
}

TEST(Desktop, AltTabWalksMruOrderAndCommitsWhenAltIsReleased) {
    Rig r;
    for (const char* id : {"a", "b", "c"}) {
        r.backend.addDesktopWindow(id, "forge", 10 + static_cast<quint64>(*id), {640, 480});
        r.sync();
        r.desktop->activate(id);  // establish the local MRU order
    }
    ASSERT_EQ(r.desktop->activeWindowId(), "c");
    r.backend.log.clear();
    r.key(in::key::LeftAlt, true);
    EXPECT_TRUE(r.key(in::key::Tab, true));
    r.key(in::key::Tab, false);
    QVariantMap sw = r.desktop->switcher();
    ASSERT_TRUE(sw.value("open").toBool());
    QStringList order;
    for (const QVariant& v : sw.value("items").toList())
        order << v.toMap().value("id").toString();
    EXPECT_EQ(order, (QStringList{"c", "b", "a"}));  // most recently used first
    EXPECT_EQ(sw.value("index").toInt(), 1);
    EXPECT_EQ(r.desktop->activeWindowId(), "c");  // nothing changes until the modifier is released
    r.tap(in::key::Tab);
    EXPECT_EQ(r.desktop->switcher().value("index").toInt(), 2);
    r.key(in::key::LeftShift, true);
    r.tap(in::key::Tab);
    r.key(in::key::LeftShift, false);
    EXPECT_EQ(r.desktop->switcher().value("index").toInt(), 1);
    r.tap(in::key::Tab);
    r.key(in::key::LeftAlt, false);
    EXPECT_FALSE(r.desktop->switcher().value("open").toBool());
    EXPECT_EQ(r.desktop->activeWindowId(), "a");
    EXPECT_EQ(r.shell.targetWindowId(), "a");
    // Nothing ever reached a remote: no Tab, and not the Alt / Shift either (they were held back until the
    // shortcut used them up), so there is nothing to release there.
    EXPECT_TRUE(r.keysSent().isEmpty()) << r.keysSent().join(' ').toStdString();
    // A quick Alt+Tab toggles between the two most recent windows.
    r.chord({in::key::LeftAlt}, in::key::Tab);
    EXPECT_EQ(r.desktop->activeWindowId(), "c");
    // Esc cancels.
    r.key(in::key::LeftAlt, true);
    r.tap(in::key::Tab);
    r.tap(in::key::Escape);
    EXPECT_FALSE(r.desktop->switcher().value("open").toBool());
    r.key(in::key::LeftAlt, false);
    EXPECT_EQ(r.desktop->activeWindowId(), "c");
}

TEST(Desktop, MetaLeaderOnlyConsumesAnIsolatedTap) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    Spy launcher(r.desktop.get(), &DesktopController::launcherRequested);
    r.desktop->setSetting("remoteMetaTap", true);
    ASSERT_TRUE(r.shell.setLeaderSequence("Meta"));
    EXPECT_EQ(r.shell.leaderSequence(), "Meta");
    r.shell.globalLeaderPressed();
    EXPECT_FALSE(r.shell.leaderPending());
    r.key(in::key::LeftGui, true);
    r.key(in::key::LeftGui, true, true);
    EXPECT_FALSE(r.shell.leaderPending());
    r.key(in::key::LeftGui, false);
    EXPECT_TRUE(r.shell.leaderPending());
    EXPECT_TRUE(r.keysSent().isEmpty());
    EXPECT_EQ(launcher.count(), 0);
    r.tap(in::key::Escape);
    r.chord({in::key::LeftGui}, in::key::F11);
    EXPECT_TRUE(r.shell.fullscreen());
    EXPECT_FALSE(r.shell.leaderPending());
    r.tap(in::key::RightGui);
    EXPECT_TRUE(r.shell.leaderPending());
    QKeyEvent pressP(QEvent::KeyPress, Qt::Key_P, Qt::NoModifier);
    QKeyEvent releaseP(QEvent::KeyRelease, Qt::Key_P, Qt::NoModifier);
    r.shell.handleKey(&pressP);
    r.shell.handleKey(&releaseP);
    EXPECT_TRUE(r.shell.paletteOpen());
    EXPECT_EQ(launcher.count(), 0);
}

TEST(Desktop, MetaLeaderKeepsGuestCombinationsAndGuestPreference) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    const auto bindings = r.desktop->keymap();
    for (int i = 0; i < bindings.size(); ++i)
        if (bindings[i].toMap().value("keys").toString() == "Meta+D")
            r.desktop->setRemoteBinding(i, true);
    r.desktop->setSetting("remoteMetaTap", true);
    ASSERT_TRUE(r.shell.setLeaderSequence("Meta"));
    r.chord({in::key::LeftGui}, in::key::D);
    EXPECT_EQ(r.keysSent().size(), 4);
    EXPECT_FALSE(r.shell.leaderPending());
    r.backend.log.clear();
    r.tap(in::key::LeftGui);
    r.tap(in::key::LeftGui);
    EXPECT_FALSE(r.shell.leaderPending());
    EXPECT_EQ(r.keysSent().size(), 2);
    r.backend.log.clear();
    ASSERT_TRUE(r.shell.setLeaderSequence("Ctrl+Space"));
    r.tap(in::key::LeftGui);
    EXPECT_EQ(r.keysSent().size(), 2);
}

TEST(Desktop, GuestBindingsSendBalancedChordsAndResetToShell) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    Spy launcher(r.desktop.get(), &DesktopController::launcherRequested);
    const auto defaults = r.desktop->keymap();
    for (int i = 0; i < defaults.size(); ++i) {
        const auto key = defaults[i].toMap().value("keys").toString();
        if (key == "Meta+D" || key == "Alt+Tab")
            r.desktop->setRemoteBinding(i, true);
    }
    r.chord({in::key::LeftAlt}, in::key::Tab);
    EXPECT_EQ(r.keysSent().size(), 4);
    EXPECT_TRUE(r.keysSent().join(" ").contains("down:Tab"));
    r.backend.log.clear();
    r.chord({in::key::LeftGui}, in::key::D);
    EXPECT_EQ(r.keysSent().size(), 4);
    EXPECT_TRUE(r.keysSent().join(" ").contains("up:D"));
    EXPECT_EQ(launcher.count(), 0);
    r.backend.log.clear();
    r.desktop->setSetting("remoteMetaTap", true);
    r.tap(in::key::LeftGui);
    EXPECT_EQ(r.keysSent().size(), 2);
    EXPECT_EQ(launcher.count(), 0);
    r.desktop->resetBindings();
    EXPECT_EQ(r.desktop->keymap(), defaults);
    r.backend.log.clear();
    r.tap(in::key::LeftGui);
    EXPECT_TRUE(r.keysSent().isEmpty());
    EXPECT_EQ(launcher.count(), 1);
}

TEST(Desktop, FullscreenDoesNotTapMetaOrStealF11) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    Spy launcher(r.desktop.get(), &DesktopController::launcherRequested);
    r.chord({in::key::LeftGui}, in::key::F11);
    EXPECT_TRUE(r.shell.fullscreen());
    EXPECT_EQ(launcher.count(), 0);
    EXPECT_TRUE(r.keysSent().isEmpty());
    r.tap(in::key::F11);
    EXPECT_EQ(r.keysSent(), (QStringList{"key:forge:down:F11:win=11", "key:forge:up:F11:win=11"}));
    EXPECT_FALSE(r.desktop->rebind(0, "Meta+F11").isEmpty());
}

TEST(Desktop, WindowManagerShortcutsNeverReachARemoteOtherKeysDo) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    Spy launcher(r.desktop.get(), &DesktopController::launcherRequested);
    r.backend.log.clear();
    r.tap(in::key::H);  // an ordinary key: to the active window, addressed by its window number
    EXPECT_EQ(r.keysSent(), (QStringList{"key:forge:down:H:win=11", "key:forge:up:H:win=11"}));
    r.backend.log.clear();
    r.chord({in::key::LeftGui}, in::key::Left);  // Meta+Left: snap left
    EXPECT_EQ(r.row("a").value("snap").toString(), "left");
    EXPECT_EQ(r.frame("a"), QRect(0, 0, 960, 1080 - kBar));
    EXPECT_EQ(r.sizes().last(),
              QString("size:a:resize:%1x%2").arg(960 - 2 * kBorder).arg(1080 - kBar - kTitle - 2 * kBorder));
    EXPECT_TRUE(r.keysSent().isEmpty());  // neither Meta nor the arrow
    EXPECT_EQ(launcher.count(), 0);       // Meta was used in a chord: not a tap
    r.chord({in::key::LeftGui}, in::key::Up);
    EXPECT_EQ(r.row("a").value("snap").toString(), "top-left");
    r.chord({in::key::LeftGui}, in::key::Down);
    r.chord({in::key::LeftGui}, in::key::Right);  // left -> restore
    EXPECT_EQ(r.row("a").value("snap").toString(), "");
    r.chord({in::key::LeftGui}, in::key::Up);  // maximise (shared)
    r.sync();
    EXPECT_TRUE(r.row("a").value("maximised").toBool());
    r.chord({in::key::LeftGui}, in::key::Down);
    r.sync();
    EXPECT_FALSE(r.row("a").value("maximised").toBool());
    // Meta with a key nothing is bound to still goes nowhere (the remote never saw Meta go down).
    r.chord({in::key::LeftGui}, in::key::J);
    EXPECT_TRUE(r.keysSent().isEmpty());
    // Meta on its own opens the launcher.
    r.tap(in::key::LeftGui);
    EXPECT_EQ(launcher.count(), 1);
    EXPECT_TRUE(r.keysSent().isEmpty());
    // Alt+F4 closes the active window instead of reaching it.
    r.chord({in::key::LeftAlt}, in::key::F4);
    EXPECT_TRUE(r.backend.log.contains("window:a:close"));
    for (const QString& k : r.keysSent())
        EXPECT_FALSE(k.contains(":F4")) << k.toStdString();
}

// A modifier that may begin a window-manager shortcut is held back until the next key decides, so the remote
// never sees a bare Alt / Ctrl / Shift tap around a shortcut (which opens menus in many applications).
TEST(Desktop, ModifiersOfAShortcutNeverReachTheRemoteOthersArriveInOrder) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.backend.addDesktopWindow("b", "forge", 12, {800, 600});
    r.sync();
    r.desktop->activate("a");
    r.backend.log.clear();
    const auto names = [&r] {
        QStringList out;
        for (const QString& k : r.keysSent())
            out << k.section(':', 2, 3);
        return out;
    };
    // Alt+Tab: nothing at all is sent, not even Alt, and no release-all is needed.
    r.key(in::key::LeftAlt, true);
    EXPECT_EQ(r.shell.deferredModifierCount(), 1);
    EXPECT_TRUE(r.keysSent().isEmpty());
    r.tap(in::key::Tab);
    EXPECT_TRUE(r.desktop->switcher().value("open").toBool());
    r.key(in::key::LeftAlt, false);  // the held-back Alt still commits the switcher
    EXPECT_FALSE(r.desktop->switcher().value("open").toBool());
    EXPECT_EQ(r.desktop->activeWindowId(), "b");
    EXPECT_TRUE(r.keysSent().isEmpty()) << r.keysSent().join(' ').toStdString();
    EXPECT_EQ(r.shell.deferredModifierCount(), 0);
    // Ctrl before Meta+Ctrl+Right (next desktop): neither Ctrl nor the rest.
    while (r.desktop->desktops().size() < 2)
        r.desktop->addDesktop();
    r.desktop->switchDesktop(0);
    r.key(in::key::LeftCtrl, true);
    r.key(in::key::LeftGui, true);
    r.tap(in::key::Right);
    r.key(in::key::LeftGui, false);
    r.key(in::key::LeftCtrl, false);
    EXPECT_EQ(r.desktop->currentDesktop(), 1);
    EXPECT_TRUE(r.keysSent().isEmpty()) << r.keysSent().join(' ').toStdString();
    r.desktop->switchDesktop(0);
    r.desktop->activate("b");
    r.backend.log.clear();
    // Alt+X is not a shortcut: Alt goes first, then X, then the releases, exactly as typed.
    r.key(in::key::LeftAlt, true);
    r.tap(in::key::X);
    r.key(in::key::LeftAlt, false);
    EXPECT_EQ(names(), (QStringList{"down:LeftAlt", "down:X", "up:X", "up:LeftAlt"}));
    r.backend.log.clear();
    // Shift+A, with auto-repeat of the held modifier in between.
    r.key(in::key::LeftShift, true);
    r.key(in::key::LeftShift, true, true);
    r.tap(in::key::A);
    r.key(in::key::LeftShift, false);
    EXPECT_EQ(names(), (QStringList{"down:LeftShift", "down:A", "up:A", "up:LeftShift"}));
    r.backend.log.clear();
    // A modifier pressed and released on its own is a tap the remote does get (Alt alone focuses a menu bar).
    r.tap(in::key::LeftAlt);
    EXPECT_EQ(names(), (QStringList{"down:LeftAlt", "up:LeftAlt"}));
    r.backend.log.clear();
    // Shift+click: the remote sees Shift before the button.
    r.key(in::key::LeftShift, true);
    EXPECT_TRUE(r.keysSent().isEmpty());
    r.shell.windowPointer("b", 1, 20, 20, 0, Qt::LeftButton, 0, 0);
    r.shell.windowPointer("b", 2, 20, 20, 0, Qt::LeftButton, 0, 0);
    r.key(in::key::LeftShift, false);
    QStringList order;
    for (const QString& l : r.backend.log)
        if (l.startsWith("key:") || l.startsWith("ptr:"))
            order << l.section(':', 0, 0) + ":" + l.section(':', 2, 2);
    ASSERT_GE(order.size(), 3);
    EXPECT_EQ(order.first(), "key:down");
    EXPECT_EQ(order.at(1), "ptr:press");
    EXPECT_EQ(order.last(), "key:up");
    r.backend.log.clear();
    // A modifier already sent when the shortcut completes (Alt+X, then Tab) is released on the remote.
    r.key(in::key::LeftAlt, true);
    r.tap(in::key::X);
    r.tap(in::key::Tab);
    r.key(in::key::LeftAlt, false);
    EXPECT_TRUE(r.backend.log.contains("release_all:forge"));
    for (const QString& k : r.keysSent())
        EXPECT_FALSE(k.contains(":Tab")) << k.toStdString();
}

TEST(Desktop, LeaderStillWorksAndTheKeymapIsData) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    r.key(in::key::LeftCtrl, true);
    r.key(in::key::Space, true);
    r.key(in::key::Space, false);
    r.key(in::key::LeftCtrl, false);
    EXPECT_TRUE(r.shell.leaderPending());
    r.tap(in::key::P);
    EXPECT_TRUE(r.shell.paletteOpen());
    // The palette lists the window manager's commands with their bindings.
    bool found = false;
    for (const QVariant& v : r.shell.commandList())
        if (v.toMap().value("id").toString() == "desktop.show") {
            found = true;
            EXPECT_EQ(v.toMap().value("binding").toString(), "Meta+D");
        }
    EXPECT_TRUE(found);
    r.shell.closeTransient();
    // While the palette is open the window manager's shortcuts are not active.
    EXPECT_TRUE(r.shell.invoke("palette.open"));
    r.chord({in::key::LeftAlt}, in::key::Tab);
    EXPECT_FALSE(r.desktop->switcher().value("open").toBool());
    r.shell.closeTransient();
    // Default keymap: coherent KDE / Windows-like set, exposed as data.
    QHash<QString, QString> map;
    for (const QVariant& v : r.desktop->keymap())
        map.insert(v.toMap().value("keys").toString(), v.toMap().value("command").toString());
    EXPECT_EQ(map.value("Alt+Tab"), "desktop.switcher.next");
    EXPECT_EQ(map.value("Meta+Ctrl+Right"), "desktop.switch.next");
    EXPECT_EQ(map.value("Meta+D"), "desktop.show");
    EXPECT_EQ(map.value("Meta+3"), "desktop.switch");
    EXPECT_EQ(map.value("Alt+F4"), "desktop.window.close");
    // …and replaceable from the stored desktop state.
    r.desktop->flushPersistence();
    QVariantMap doc = r.backend.desktopStates.value(r.desktop->topologyFingerprint());
    doc.insert("keymap", QVariantList{QVariantMap{{"keys", "Ctrl+Alt+Q"}, {"command", "desktop.window.close"}},
                                      QVariantMap{{"keys", "Bogus+Nothing"}, {"command", "desktop.show"}},
                                      QVariantMap{{"keys", "Ctrl+Alt+X"}, {"command", "session.disconnect"}}});
    r.backend.desktopStates.insert(r.desktop->topologyFingerprint(), doc);
    r.shell.setMode("tiles");
    r.shell.setMode("desktop");
    r.sync();
    ASSERT_EQ(r.desktop->keymap().size(), 1);  // invalid chords and non-desktop commands are dropped
    r.backend.log.clear();
    r.chord({in::key::LeftCtrl, in::key::LeftAlt}, in::key::Q);
    EXPECT_TRUE(r.backend.log.contains("window:a:close"));
    r.chord({in::key::LeftAlt}, in::key::F4);  // no longer a shortcut: it goes to the window
    EXPECT_FALSE(r.backend.only("key:forge:down:F4").isEmpty());
}

TEST(Desktop, VirtualDesktops) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.backend.addDesktopWindow("b", "forge", 12, {800, 600});
    r.sync();
    Spy switched(r.desktop.get(), &DesktopController::currentDesktopChanged);
    r.desktop->addDesktop();
    r.desktop->addDesktop();
    r.desktop->renameDesktop(1, "Build");
    ASSERT_EQ(r.desktop->desktops().size(), 3);
    EXPECT_EQ(r.desktop->desktops()[1].toMap().value("name").toString(), "Build");
    EXPECT_EQ(r.desktop->desktops()[0].toMap().value("windowCount").toInt(), 2);
    r.desktop->moveWindowToDesktop("b", 1);
    EXPECT_FALSE(r.row("b").value("visible").toBool());
    EXPECT_EQ(r.row("b").value("desktop").toInt(), 1);
    EXPECT_EQ(r.backend.tiers.value("b"), "hidden");  // not shown here: its stream pauses
    EXPECT_EQ(r.desktop->activeWindowId(), "a");
    EXPECT_EQ(r.desktop->desktops()[1].toMap().value("windowCount").toInt(), 1);
    r.desktop->switchDesktop(1);
    EXPECT_EQ(r.desktop->currentDesktop(), 1);
    EXPECT_EQ(r.desktop->switchDirection(), 1);
    EXPECT_GE(switched.count(), 1);
    EXPECT_TRUE(r.row("b").value("visible").toBool());
    EXPECT_FALSE(r.row("a").value("visible").toBool());
    EXPECT_EQ(r.desktop->activeWindowId(), "b");
    EXPECT_EQ(r.backend.tiers.value("a"), "hidden");
    // Keyboard: Ctrl+Meta+Left / Right, Meta+number, Meta+Shift+number moves the window.
    r.chord({in::key::LeftCtrl, in::key::LeftGui}, in::key::Left);
    EXPECT_EQ(r.desktop->currentDesktop(), 0);
    EXPECT_EQ(r.desktop->switchDirection(), -1);
    r.chord({in::key::LeftGui}, in::key::Digit3);
    EXPECT_EQ(r.desktop->currentDesktop(), 2);
    EXPECT_EQ(r.desktop->activeWindowId(), "");
    r.chord({in::key::LeftGui}, in::key::Digit1);
    r.chord({in::key::LeftGui, in::key::LeftShift}, in::key::Digit3);
    EXPECT_EQ(r.row("a").value("desktop").toInt(), 2);
    EXPECT_EQ(r.desktop->currentDesktop(), 0);
    // On all desktops.
    r.desktop->setSticky("a", true);
    EXPECT_TRUE(r.row("a").value("visible").toBool());
    EXPECT_TRUE(r.row("a").value("sticky").toBool());
    r.desktop->setSticky("a", false);
    // Removing a desktop moves its windows to the neighbour.
    r.desktop->removeDesktop(1);
    EXPECT_EQ(r.desktop->desktops().size(), 2);
    EXPECT_EQ(r.row("b").value("desktop").toInt(), 0);
    // Activating a window on another desktop switches to it.
    r.desktop->moveWindowToDesktop("b", 1);
    r.desktop->activate("b");
    EXPECT_EQ(r.desktop->currentDesktop(), 1);
    // Show desktop toggles.
    r.desktop->showDesktop();
    EXPECT_TRUE(r.desktop->showingDesktop());
    EXPECT_FALSE(r.row("b").value("visible").toBool());
    r.desktop->showDesktop();
    EXPECT_TRUE(r.row("b").value("visible").toBool());
    // Desktop names and the current desktop are part of the stored state of this topology.
    r.desktop->flushPersistence();
    const QVariantMap doc = r.backend.desktopStates.value(r.desktop->topologyFingerprint());
    EXPECT_EQ(doc.value("desktops").toList().size(), 2);
    EXPECT_EQ(doc.value("current").toInt(), 1);
}

TEST(Desktop, OngoingChangesAreSavedBeforeIdle) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {640, 480});
    r.sync();
    r.desktop->flushPersistence();
    r.desktop->setSaveDeadlineMs(60);
    r.backend.desktopStates.clear();
    r.backend.placements.clear();
    for (int i = 0; i < 12; ++i) {
        r.desktop->renameDesktop(0, QString::number(i));
        r.desktop->moveWindow("a", 100 + i, 200);
        spin(10);
    }
    EXPECT_FALSE(r.backend.desktopStates.isEmpty());
    EXPECT_FALSE(r.backend.placements.isEmpty());
    spin(100);
    const auto doc = r.backend.desktopStates.value(r.desktop->topologyFingerprint());
    ASSERT_FALSE(doc.value("desktops").toList().isEmpty());
    EXPECT_EQ(doc.value("desktops").toList().first().toMap().value("name"), "11");
    ASSERT_FALSE(r.backend.placements.isEmpty());
    EXPECT_EQ(r.backend.placements.last().toMap().value("x").toInt(), 111);
}

TEST(Desktop, PlacementIsRestoredFromHistoryAndSavedOnChange) {
    Rig r(topology({kFullHd}), false);
    const QString ep = FakeBackend::endpointId("forge");
    const QString topo = "1920x1080+0+0";
    r.backend.desktopStates.insert(
        topo, {{"desktops", QVariantList{QVariantMap{{"name", "Main"}}, QVariantMap{{"name", "Side"}}}}});
    r.backend.placements = {QVariantMap{{"id", "p0"},
                                        {"endpointId", ep},
                                        {"appKey", "kate"},
                                        {"titleKey", "kate"},
                                        {"ordinal", 0},
                                        {"topology", topo},
                                        {"displayId", 0},
                                        {"x", 700},
                                        {"y", 200},
                                        {"w", 900},
                                        {"h", 500},
                                        {"desktop", 0},
                                        {"snap", ""},
                                        {"minimised", false},
                                        {"maximised", false}},
                            QVariantMap{{"id", "p1"},
                                        {"endpointId", ep},
                                        {"appKey", "kate"},
                                        {"titleKey", "kate"},
                                        {"ordinal", 1},
                                        {"topology", topo},
                                        {"displayId", 0},
                                        {"x", 100},
                                        {"y", 100},
                                        {"w", 640},
                                        {"h", 480},
                                        {"desktop", 1},
                                        {"snap", ""},
                                        {"minimised", true},
                                        {"maximised", false}},
                            QVariantMap{{"id", "p2"},
                                        {"endpointId", ep},
                                        {"appKey", "konsole"},
                                        {"titleKey", ""},
                                        {"ordinal", 0},
                                        {"topology", topo},
                                        {"displayId", 0},
                                        {"x", 50},
                                        {"y", 60},
                                        {"w", 640},
                                        {"h", 380},
                                        {"desktop", 0},
                                        {"snap", "right"},
                                        {"minimised", false},
                                        {"maximised", false}}};
    r.enter();
    EXPECT_EQ(r.desktop->topologyFingerprint(), topo);
    r.backend.addDesktopWindow("k1", "forge", 11, {800, 600}, {{"wmClass", "kate"}, {"title", "a.txt - Kate"}});
    r.backend.addDesktopWindow("k2", "forge", 12, {800, 600}, {{"wmClass", "kate"}, {"title", "b.txt - Kate"}});
    r.backend.addDesktopWindow("t", "forge", 13, {640, 380}, {{"wmClass", "konsole"}});
    r.sync();
    r.sync();
    // First Kate window: position restored, and — being the only client — the stored size is applied (shared).
    EXPECT_EQ(r.frame("k1").topLeft(), QPoint(700, 200));
    EXPECT_TRUE(r.sizes().contains("size:k1:resize:900x500"));
    EXPECT_EQ(r.row("k1").value("remoteW").toInt(), 900);
    // Second Kate window (ordinal 1): its own history — other desktop, minimised.
    EXPECT_EQ(r.frame("k2").topLeft(), QPoint(100, 100));
    EXPECT_EQ(r.row("k2").value("desktop").toInt(), 1);
    EXPECT_TRUE(r.row("k2").value("minimised").toBool());
    EXPECT_TRUE(r.sizes().contains("size:k2:resize:640x480"));
    // The terminal returns to its snap slot.
    EXPECT_EQ(r.row("t").value("snap").toString(), "right");
    EXPECT_EQ(r.frame("t"), QRect(960, 0, 960, 1080 - kBar));
    EXPECT_FALSE(r.desktop->layoutPending());

    // Changes are written back (debounced; flushed here): position, desktop, minimised.
    r.backend.log.clear();
    r.desktop->moveWindow("k1", 300, 150);
    r.desktop->moveWindowToDesktop("k1", 1);
    r.desktop->flushPersistence();
    EXPECT_EQ(r.backend.only("placement:kate#0"), (QStringList{"placement:kate#0:300,150 900x500:d1"}));
    EXPECT_EQ(r.backend.placements.size(), 3);  // updated in place, not duplicated
    r.desktop->switchDesktop(1);
    r.desktop->restore("k2");
    r.desktop->flushPersistence();
    EXPECT_EQ(r.backend.only("placement:kate#1").last(), "placement:kate#1:100,100 640x480:d1");
    // Unsnapping the terminal stores where it returns to, not the slot.
    r.desktop->switchDesktop(0);
    r.desktop->snap("t", "none");
    r.desktop->flushPersistence();
    EXPECT_EQ(r.backend.only("placement:konsole#0").last(), "placement:konsole#0:50,60 640x380:d0");

    // A new session finds everything where it was left.
    r.shell.setMode("tiles");
    EXPECT_EQ(r.desktop->windows()->count(), 0);
    r.shell.setMode("desktop");
    r.sync();
    EXPECT_EQ(r.frame("k1").topLeft(), QPoint(300, 150));
    EXPECT_EQ(r.row("k1").value("desktop").toInt(), 1);
    EXPECT_EQ(r.frame("t").topLeft(), QPoint(50, 60));
}

TEST(Desktop, StoredSizesAreNotAppliedWhileAnotherClientIsAttached) {
    Rig r(topology({kFullHd}), false);
    const QString ep = FakeBackend::endpointId("forge");
    r.backend.placements = {QVariantMap{{"id", "p0"},
                                        {"endpointId", ep},
                                        {"appKey", "kate"},
                                        {"titleKey", ""},
                                        {"ordinal", 0},
                                        {"topology", "1920x1080+0+0"},
                                        {"displayId", 0},
                                        {"x", 700},
                                        {"y", 200},
                                        {"w", 900},
                                        {"h", 500},
                                        {"desktop", 0}}};
    r.backend.setOtherClient("forge", true);
    r.enter();
    Spy pending(r.desktop.get(), &DesktopController::layoutPendingChanged);
    r.backend.addDesktopWindow("k", "forge", 11, {800, 600}, {{"wmClass", "kate"}});
    r.sync();
    EXPECT_EQ(r.frame("k").topLeft(), QPoint(700, 200));  // local state is restored…
    EXPECT_TRUE(r.sizes().isEmpty());                     // …the shared size is left alone
    EXPECT_EQ(r.row("k").value("remoteW").toInt(), 800);
    EXPECT_TRUE(r.row("k").value("sizeWithheld").toBool());
    EXPECT_TRUE(r.desktop->layoutPending());
    // Saving in this state keeps "my" size in the history.
    r.desktop->moveWindow("k", 710, 210);
    r.desktop->flushPersistence();
    EXPECT_EQ(r.backend.only("placement:kate#0").last(), "placement:kate#0:710,210 900x500:d0");
    // "Apply my layout": explicit, so the size goes out and every client follows.
    r.desktop->applyMyLayout();
    EXPECT_EQ(r.sizes(), (QStringList{"size:k:resize:900x500"}));
    r.sync();
    EXPECT_FALSE(r.desktop->layoutPending());
    EXPECT_FALSE(r.row("k").value("sizeWithheld").toBool());
    EXPECT_EQ(r.row("k").value("remoteW").toInt(), 900);
    EXPECT_GE(pending.count(), 2);
    // Resizing by hand is also explicit.
    r.backend.addDesktopWindow("k2", "forge", 12, {800, 600}, {{"wmClass", "konsole"}});
    r.sync();
    r.desktop->beginResize("k2", 2);
    r.desktop->resizeBy("k2", 40, 0);
    r.desktop->endResize("k2");
    EXPECT_EQ(r.sizes().last(), "size:k2:resize:840x600");
}

TEST(Desktop, HistoryFromAnotherTopologyIsScaledAndATopologyChangeReplaces) {
    Rig r(topology({kFullHd}), false);
    const QString ep = FakeBackend::endpointId("forge");
    r.backend.placements = {QVariantMap{{"id", "p0"},
                                        {"endpointId", ep},
                                        {"appKey", "kate"},
                                        {"titleKey", ""},
                                        {"ordinal", 0},
                                        {"topology", "3840x2160+0+0"},
                                        {"displayId", 0},
                                        {"x", 1000},
                                        {"y", 400},
                                        {"w", 1600},
                                        {"h", 1000},
                                        {"desktop", 0}}};
    r.enter();
    r.backend.addDesktopWindow("k", "forge", 11, {800, 600}, {{"wmClass", "kate"}});
    r.sync();
    EXPECT_EQ(r.frame("k").topLeft(), QPoint(500, 200));  // half the display, half the coordinates
    EXPECT_TRUE(r.sizes().contains("size:k:resize:800x500"));
    r.sync();
    // The display is replaced by the 4K one the history was written for: the exact placement applies.
    r.backend.log.clear();
    r.workspace.setDebounce(L::DebounceConfig{std::chrono::milliseconds(0), std::chrono::milliseconds(50)});
    r.workspace.onDisplayChange(topology({QRect(0, 0, 3840, 2160)}));
    spin(120);
    EXPECT_EQ(r.desktop->topologyFingerprint(), "3840x2160+0+0");
    EXPECT_EQ(r.frame("k").topLeft(), QPoint(1000, 400));
    EXPECT_TRUE(r.sizes().isEmpty());  // a display change alone never resizes shared windows
    EXPECT_EQ(r.desktop->workArea(0), QRectF(0, 0, 3840, 2160 - kBar));
}

TEST(Desktop, AnotherClientsFocusIsShownAndTypingIntoItIsAnnouncedOnce) {
    Rig r;
    r.backend.setOtherClient("forge", true);
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.backend.addDesktopWindow("b", "forge", 12, {800, 600});
    r.sync();
    ASSERT_EQ(r.desktop->activeWindowId(), "b");
    EXPECT_FALSE(r.row("b").value("focusedByOther").toBool());
    Spy toast(static_cast<ShellBackend*>(&r.backend), &ShellBackend::notification);
    Spy noticed(r.desktop.get(), &DesktopController::sharedTypingNoticed);
    // The other client clicks into the window this client is working in.
    r.backend.otherClientFocus("b");
    r.sync();
    EXPECT_TRUE(r.row("b").value("focusedByOther").toBool());
    EXPECT_EQ(r.row("b").value("focusClientName").toString(), "home-desktop");
    EXPECT_EQ(r.row("b").value("focusClientColor").toString(), "#FF7AC6");
    EXPECT_TRUE(r.row("b").value("active").toBool());  // local focus is unaffected
    EXPECT_EQ(r.desktop->presence(FakeBackend::endpointId("forge")).size(), 2);
    r.backend.log.clear();
    r.tap(in::key::H);
    r.tap(in::key::I);
    EXPECT_EQ(r.keysSent().size(), 4);  // typing is allowed: last writer wins
    EXPECT_EQ(noticed.count(), 1);      // …and said once
    EXPECT_EQ(noticed.last().value(1).toString(), "home-desktop");
    ASSERT_GE(toast.count(), 1);
    EXPECT_EQ(toast.last().value(1).toString(), "Shared with home-desktop");
    // Coming back to the window later announces it again; a window nobody else focuses never does.
    r.desktop->activate("a");
    r.tap(in::key::H);
    EXPECT_EQ(noticed.count(), 1);
    r.desktop->activate("b");  // this client takes the remote focus back
    r.sync();
    EXPECT_FALSE(r.row("b").value("focusedByOther").toBool());
    // By the first key the endpoint already names this client as the focus owner (that is what activating does
    // on a real agent): the notice still names the client the focus was taken from, once.
    r.tap(in::key::H);
    EXPECT_EQ(noticed.count(), 2);
    EXPECT_EQ(noticed.last().value(1).toString(), "home-desktop");
    r.tap(in::key::I);
    EXPECT_EQ(noticed.count(), 2);
    // At start-up the window another client is working in is not the one that takes this client's focus.
    Rig s;
    s.backend.addDesktopWindow("x", "forge", 21, {800, 600});
    s.backend.addDesktopWindow("y", "forge", 22, {800, 600},
                               {{"focusedByOther", true}, {"focusClientName", "home-desktop"}});
    s.shell.setMode("tiles");
    s.shell.setMode("desktop");
    s.sync();
    EXPECT_EQ(s.desktop->activeWindowId(), "x");
    EXPECT_TRUE(s.backend.only("window:y:focus").isEmpty());
}

// Physical Host users don't appear in the connected-client count.
TEST(Desktop, NewForegroundAppsFollowOnlyTheActiveHost) {
    Rig r;
    r.backend.addDesktopWindow("files", "forge", 11, {800, 600}, {{"audioProcess", 11}});
    r.sync();
    r.backend.addDesktopWindow("picker", "forge", 12, {400, 300}, {{"modal", true}, {"audioProcess", 22}});
    r.sync();
    EXPECT_EQ(r.shell.targetWindowId(), "picker");
    EXPECT_GT(r.row("picker").value("z").toInt(), r.row("files").value("z").toInt());
    r.desktop->activate("files");
    r.backend.addDesktopWindow("viewer", "forge", 13, {800, 600}, {{"remoteFocused", true}, {"audioProcess", 33}});
    r.sync();
    EXPECT_EQ(r.shell.targetWindowId(), "viewer");
    r.backend.addDesktopWindow("foreign", "mac", 14, {400, 300}, {{"remoteFocused", true}, {"modal", true}});
    r.backend.addDesktopWindow("snapshot", "forge", 15, {400, 300}, {{"remoteFocused", true}, {"fromSnapshot", true}});
    r.backend.addDesktopWindow("elsewhere", "forge", 16, {400, 300},
                               {{"remoteFocused", true}, {"focusedByOther", true}});
    r.backend.updateWindow("files", {{"remoteFocused", true}});
    r.sync();
    EXPECT_EQ(r.shell.targetWindowId(), "viewer");
    for (const char* id : {"files", "foreign", "snapshot", "elsewhere"})
        EXPECT_GT(r.row("viewer").value("z").toInt(), r.row(id).value("z").toInt());
}

TEST(Desktop, BackgroundWindowsStayBehindUnlessExplicitlyRequested) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    r.backend.addDesktopWindow("b", "forge", 12, {800, 600});
    r.sync();
    EXPECT_EQ(r.desktop->activeWindowId(), "a");
    EXPECT_GT(r.row("a").value("z").toInt(), r.row("b").value("z").toInt());
    r.desktop->activate("b");
    r.backend.setOtherClient("forge", true);
    r.sync();
    r.backend.addDesktopWindow("c", "forge", 13, {800, 600});
    r.sync();
    EXPECT_EQ(r.desktop->activeWindowId(), "b");  // somebody else's window: shown, not focused
    EXPECT_TRUE(r.row("c").value("visible").toBool());
    r.desktop->launch(FakeBackend::endpointId("forge"), "editor.desktop");
    r.backend.addDesktopWindow("d", "forge", 14, {800, 600}, {{"desktopFile", "editor.desktop"}});
    r.sync();
    EXPECT_EQ(r.desktop->activeWindowId(), "d");  // launched from here
}

TEST(Desktop, LateAndReconnectedHostSnapshotsAreQuietButNewDialogsAlert) {
    Rig r;
    r.backend.addDesktopWindow("work", "forge", 11, {800, 600});
    r.sync();
    const auto urgent = [&] {
        for (const auto& v : r.desktop->taskbarEntries())
            if (v.toMap().value("urgent").toBool())
                return true;
        return false;
    };
    r.backend.addDesktopWindow("doc", "mac", 12, {800, 600}, {{"fromSnapshot", true}, {"urgent", true}});
    r.sync();
    r.backend.addDesktopWindow("old", "mac", 13, {300, 200},
                               {{"parentId", "doc"}, {"modal", true}, {"fromSnapshot", true}});
    r.sync();
    EXPECT_FALSE(urgent());
    EXPECT_EQ(r.shell.targetWindowId(), "work");
    r.backend.updateWindow("doc", {{"urgent", false}});
    r.sync();
    r.backend.updateWindow("doc", {{"urgent", true}});
    r.sync();
    EXPECT_TRUE(urgent());
    r.backend.ep("mac")->reconnecting = true;
    r.backend.publish();
    r.backend.removeWindow("old");
    r.backend.removeWindow("doc");
    r.sync();
    r.backend.ep("mac")->reconnecting = false;
    r.backend.publish();
    r.backend.addDesktopWindow("doc", "mac", 12, {800, 600}, {{"fromSnapshot", true}, {"urgent", true}});
    r.backend.addDesktopWindow("new-id", "mac", 14, {800, 600}, {{"fromSnapshot", true}});
    r.sync();
    EXPECT_FALSE(urgent());
    r.backend.addDesktopWindow("confirm", "mac", 15, {300, 200}, {{"parentId", "doc"}, {"modal", true}});
    r.sync();
    EXPECT_TRUE(urgent());
    EXPECT_EQ(r.shell.targetWindowId(), "work");
}

TEST(Desktop, HostRestackAndNewWindowsCannotRedirectTyping) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.backend.addDesktopWindow("b", "mac", 12, {800, 600});
    r.sync();
    r.desktop->activate("a");
    r.desktop->launch(FakeBackend::endpointId("mac"), "editor.desktop");
    r.tap(in::key::A);
    r.backend.updateWindow("b", {{"z", 999}, {"active", true}, {"focusedByOther", true}});
    r.backend.addDesktopWindow("c", "mac", 13, {800, 600}, {{"desktopFile", "editor.desktop"}});
    r.backend.addDesktopWindow("d", "forge", 14, {800, 600});
    r.sync();
    EXPECT_EQ(r.desktop->activeWindowId(), "a");
    EXPECT_EQ(r.shell.targetWindowId(), "a");
    for (const char* id : {"b", "c", "d"})
        EXPECT_GT(r.row("a").value("z").toInt(), r.row(id).value("z").toInt());
}

TEST(Desktop, TaskbarLabelsFollowHostCatalogueWithoutChangingIdentity) {
    Rig r;
    const auto forge = FakeBackend::endpointId("forge");
    const auto mac = FakeBackend::endpointId("mac");
    const QVariantMap fields{{"app", "org.kde.konsole"},
                             {"wmClass", "org.kde.konsole"},
                             {"desktopFile", "org.kde.konsole.desktop"},
                             {"title", "Document title"}};
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600}, fields);
    r.backend.addDesktopWindow("b", "mac", 12, {800, 600}, fields);
    r.sync();
    auto entries = r.desktop->taskbarEntries();
    ASSERT_EQ(entries.size(), 2);
    const auto original = entries.first().toMap();
    EXPECT_EQ(original.value("name").toString(), "Konsole");
    EXPECT_EQ(r.backend.only("request_apps:").size(), 2);
    r.desktop->pin(forge, "org.kde.konsole.desktop");
    r.backend.catalogue[forge] = {QVariantMap{{"id", "org.kde.konsole.desktop"}, {"name", "Terminal Emulator"}}};
    emit r.backend.appsChanged(forge);
    entries = r.desktop->taskbarEntries();
    ASSERT_EQ(entries.size(), 2);
    const auto updated = entries.first().toMap();
    EXPECT_EQ(updated.value("name").toString(), "Terminal Emulator");
    EXPECT_EQ(updated.value("key"), original.value("key"));
    EXPECT_EQ(updated.value("appId"), original.value("appId"));
    EXPECT_EQ(updated.value("windowIds"), original.value("windowIds"));
    EXPECT_EQ(r.row("a").value("title").toString(), "Document title");
    EXPECT_EQ(entries.last().toMap().value("endpointId").toString(), mac);
    EXPECT_EQ(entries.last().toMap().value("name").toString(), "Konsole");
    r.backend.removeWindow("a");
    r.sync();
    EXPECT_EQ(r.desktop->taskbarEntries().first().toMap().value("name").toString(), "Terminal Emulator");
}

TEST(Desktop, TaskbarUsesLateDisplayNameAndClassWithoutInventingLaunchId) {
    Rig r;
    const auto forge = FakeBackend::endpointId("forge");
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600}, {{"app", "Editor"}, {"wmClass", "org.test.editor"}});
    r.sync();
    const auto entry = [&] { return r.desktop->taskbarEntries().first().toMap(); };
    EXPECT_EQ(entry().value("name").toString(), "Editor");
    r.backend.updateWindow("a", {{"app", "Code Editor"}});
    r.sync();
    EXPECT_EQ(entry().value("name").toString(), "Code Editor");
    r.backend.catalogue[forge] = {QVariantMap{{"id", "org.test.editor.desktop"}, {"name", "Test Studio"}}};
    emit r.backend.appsChanged(forge);
    EXPECT_EQ(entry().value("name").toString(), "Test Studio");
    EXPECT_TRUE(entry().value("appId").toString().isEmpty());
}

TEST(Desktop, TaskbarEntriesPinsLaunchAndTheirPersistence) {
    Rig r;
    const QString forge = FakeBackend::endpointId("forge"), mac = FakeBackend::endpointId("mac");
    r.backend.catalogue.insert(
        forge, {QVariantMap{{"id", "firefox.desktop"}, {"name", "Firefox"}, {"iconUrl", "image://x/ff"}},
                QVariantMap{{"id", "org.kde.konsole.desktop"}, {"name", "Konsole"}, {"iconUrl", ""}}});
    r.backend.stats = {
        QVariantMap{{"endpointId", forge}, {"endpointName", "forge"}, {"cpuPct", 12.5}, {"online", true}}};
    Spy changed(r.desktop.get(), &DesktopController::taskbarEntriesChanged);
    r.backend.addDesktopWindow("f1", "forge", 11, {800, 600},
                               {{"wmClass", "firefox"}, {"app", "Firefox"}, {"desktopFile", "firefox.desktop"}});
    r.backend.addDesktopWindow("f2", "forge", 12, {800, 600}, {{"wmClass", "firefox"}, {"app", "Firefox"}});
    r.backend.addDesktopWindow("m1", "mac", 13, {800, 600},
                               {{"wmClass", "firefox"}, {"app", "Firefox"}, {"urgent", true}});
    r.sync();
    QVariantList e = r.desktop->taskbarEntries();
    ASSERT_EQ(e.size(), 2);  // grouped by (endpoint, application)
    EXPECT_GE(changed.count(), 1);
    const QVariantMap first = e[0].toMap(), second = e[1].toMap();
    for (const char* field : {"key", "endpointId", "endpointName", "hostColor", "appKey", "appId", "name", "iconUrl",
                              "pinned", "running", "active", "urgent", "windowIds"})
        EXPECT_TRUE(first.contains(field)) << field;
    EXPECT_EQ(first.value("windowIds").toStringList(), (QStringList{"f1", "f2"}));
    EXPECT_EQ(first.value("endpointName").toString(), "forge");
    EXPECT_EQ(first.value("appId").toString(), "firefox.desktop");
    EXPECT_EQ(first.value("iconUrl").toString(), "image://x/ff");  // from the host's catalogue
    EXPECT_TRUE(first.value("running").toBool());
    EXPECT_FALSE(first.value("pinned").toBool());
    EXPECT_EQ(second.value("endpointId").toString(), mac);
    EXPECT_TRUE(second.value("urgent").toBool());
    EXPECT_TRUE(second.value("active").toBool());
    // Pin: stays as a launcher when its windows close; unpin removes it.
    r.desktop->pin(forge, "org.kde.konsole.desktop");
    r.desktop->pin(forge, "firefox.desktop");
    e = r.desktop->taskbarEntries();
    ASSERT_EQ(e.size(), 3);
    EXPECT_EQ(e[2].toMap().value("name").toString(), "Konsole");
    EXPECT_TRUE(e[2].toMap().value("pinned").toBool());
    EXPECT_FALSE(e[2].toMap().value("running").toBool());
    EXPECT_TRUE(e[0].toMap().value("pinned").toBool());
    r.desktop->reorderTaskbar(e[2].toMap().value("key").toString(), 0);
    EXPECT_EQ(r.desktop->taskbarEntries()[0].toMap().value("name").toString(), "Konsole");
    // Ungrouped: one entry per window.
    r.desktop->setSetting("groupTaskbar", false);
    EXPECT_EQ(r.desktop->taskbarEntries().size(), 4);
    r.desktop->setSetting("groupTaskbar", true);
    // Launch goes to the backend by catalogue id and is remembered as recent.
    r.desktop->launch(forge, "org.kde.konsole.desktop");
    EXPECT_TRUE(r.backend.log.contains("launch:forge:org.kde.konsole.desktop"));
    ASSERT_EQ(r.desktop->recentApps().size(), 1);
    EXPECT_EQ(r.desktop->recentApps()[0].toMap().value("name").toString(), "Konsole");
    r.desktop->launch(forge, "firefox.desktop");
    r.desktop->launch(forge, "org.kde.konsole.desktop");
    EXPECT_EQ(r.desktop->recentApps().size(), 2);  // most recent first, no duplicates
    EXPECT_EQ(r.desktop->recentApps()[0].toMap().value("appId").toString(), "org.kde.konsole.desktop");
    EXPECT_EQ(r.desktop->apps(forge).size(), 2);
    EXPECT_TRUE(r.desktop->apps(mac).isEmpty());  // unknown yet: asked for once
    r.desktop->apps(mac);
    EXPECT_EQ(r.backend.only("request_apps:").size(), 1);
    emit r.backend.hostStatsChanged();
    EXPECT_EQ(r.desktop->hosts().size(), 1);
    // Pins, order, settings and recents survive leaving and re-entering the mode (stored per topology).
    r.desktop->setSetting("taskbarHeight", 52);
    r.desktop->setSetting("taskbarPosition", "sideways");  // rejected
    r.shell.setMode("tiles");
    EXPECT_FALSE(r.desktop->active());
    r.shell.setMode("desktop");
    r.sync();
    e = r.desktop->taskbarEntries();
    ASSERT_EQ(e.size(), 3);
    EXPECT_EQ(e[0].toMap().value("name").toString(), "Konsole");
    EXPECT_TRUE(e[0].toMap().value("pinned").toBool());
    EXPECT_EQ(r.desktop->settings().value("taskbarHeight").toInt(), 52);
    EXPECT_EQ(r.desktop->settings().value("taskbarPosition").toString(), "bottom");
    EXPECT_EQ(r.desktop->recentApps().size(), 2);
    r.desktop->unpin(forge, "org.kde.konsole.desktop");
    EXPECT_EQ(r.desktop->taskbarEntries().size(), 2);
}

TEST(Desktop, TaskbarStrutFollowsTheSettings) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600}, {{"maximised", true}});
    r.sync();
    EXPECT_EQ(r.frame("a"), QRect(0, 0, 1920, 1080 - 44));
    Spy displays(r.desktop.get(), &DesktopController::displaysChanged);
    r.desktop->setSetting("taskbarPosition", "top");
    r.desktop->setSetting("taskbarHeight", 60);
    EXPECT_EQ(r.desktop->workArea(0), QRectF(0, 60, 1920, 1020));
    EXPECT_EQ(r.frame("a"), QRect(0, 60, 1920, 1020));  // maximised windows follow the work area
    EXPECT_EQ(r.desktop->displayRect(0), QRectF(0, 0, 1920, 1080));
    EXPECT_GE(displays.count(), 2);
    // A windowed desktop surface is smaller than its display: windows live inside what is really there.
    r.desktop->setSurfaceSize(0, 1280, 800);
    EXPECT_EQ(r.desktop->workArea(0), QRectF(0, 60, 1280, 740));
}

TEST(Desktop, BackgroundConfirmationSignalsItsTaskAndActiveProcessModalTakesFocus) {
    Rig r;
    r.backend.addDesktopWindow("work", "forge", 11, {800, 600}, {{"audioProcess", 42}});
    r.backend.addDesktopWindow("other", "mac", 12, {800, 600}, {{"audioProcess", 42}});
    r.sync();
    r.desktop->activate("work");
    r.backend.addDesktopWindow("confirm", "mac", 13, {300, 200},
                               {{"parentId", "other"}, {"modal", true}, {"audioProcess", 42}});
    r.sync();
    auto task = [&] {
        for (const auto& entry : r.desktop->taskbarEntries())
            if (entry.toMap().value("windowIds").toStringList().contains("other"))
                return entry.toMap();
        return QVariantMap{};
    };
    EXPECT_TRUE(task().value("urgent").toBool());
    EXPECT_EQ(r.shell.targetWindowId(), "work");
    EXPECT_LT(r.row("confirm").value("z").toInt(), r.row("work").value("z").toInt());
    r.backend.addDesktopWindow("local-modal", "forge", 14, {300, 200}, {{"modal", true}, {"audioProcess", 42}});
    r.sync();
    EXPECT_EQ(r.shell.targetWindowId(), "local-modal");
    r.desktop->activate("other");
    EXPECT_EQ(r.shell.targetWindowId(), "confirm");
    EXPECT_TRUE(task().value("active").toBool());
    EXPECT_FALSE(task().value("urgent").toBool());
}

TEST(Desktop, DialogsFollowTheirParentAndPopupsArePlacedRelativeToIt) {
    Rig r;
    r.backend.addDesktopWindow("main", "forge", 11, {800, 600}, {{"rx", 100}, {"ry", 100}});
    r.sync();
    r.desktop->moveWindow("main", 200, 100);
    r.backend.addDesktopWindow("dlg", "forge", 12, {300, 200}, {{"transientFor", 11}, {"modal", true}});
    r.backend.addDesktopWindow("menu", "forge", 13, {160, 220},
                               {{"popup", true}, {"parentId", "main"}, {"rx", 140}, {"ry", 130}});
    r.sync();
    EXPECT_EQ(r.row("dlg").value("parentId").toString(), "main");
    EXPECT_EQ(r.frame("dlg").center().x(), r.frame("main").center().x());  // centred over its parent
    EXPECT_GT(r.row("dlg").value("z").toInt(), r.row("main").value("z").toInt());
    EXPECT_EQ(r.desktop->activeWindowId(), "dlg");  // opened by the active window: takes the focus
    // Activating the parent of a modal dialog activates the dialog.
    r.desktop->activate("main");
    EXPECT_EQ(r.desktop->activeWindowId(), "dlg");
    // The popup sits at its remote offset from the parent's content, undecorated, above everything.
    EXPECT_TRUE(r.row("menu").value("popup").toBool());
    EXPECT_FALSE(r.row("menu").value("decorated").toBool());
    EXPECT_EQ(r.frame("menu"), QRect(200 + kBorder + 40, 100 + kBorder + kTitle + 30, 160, 220));
    EXPECT_GT(r.row("menu").value("z").toInt(), r.row("dlg").value("z").toInt());
    // Moving the parent takes both along.
    const QPoint dlgBefore = r.frame("dlg").topLeft();
    r.desktop->moveWindow("main", 300, 150);
    EXPECT_EQ(r.frame("dlg").topLeft(), dlgBefore + QPoint(100, 50));
    EXPECT_EQ(r.frame("menu").topLeft(), QPoint(300 + kBorder + 40, 150 + kBorder + kTitle + 30));
    // Neither has a task bar entry or placement history.
    EXPECT_EQ(r.desktop->taskbarEntries().size(), 1);
    r.desktop->flushPersistence();
    EXPECT_EQ(r.backend.placements.size(), 1);
    // Pointer input over a popup is addressed to the popup's own window id.
    r.backend.log.clear();
    r.desktop->activate("main");
    r.shell.windowPointer("menu", 0, 5, 6, 0, 0, 0, 0);
    ASSERT_FALSE(r.backend.only("ptr:forge:move").isEmpty());
    EXPECT_TRUE(r.backend.only("ptr:forge:move").last().contains("win=13"));
}

TEST(Desktop, EdgeDragSnapsWithAPreviewAndDraggingAwayRestores) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    r.desktop->moveWindow("a", 400, 200);
    Spy preview(r.desktop.get(), &DesktopController::snapPreviewChanged);
    r.desktop->beginDrag("a", 500, 210);
    r.desktop->dragTo("a", 300, 400);
    EXPECT_FALSE(r.desktop->snapPreview().value("visible").toBool());
    r.desktop->dragTo("a", 2, 400);  // against the left edge
    QVariantMap p = r.desktop->snapPreview();
    EXPECT_TRUE(p.value("visible").toBool());
    EXPECT_EQ(p.value("slot").toString(), "left");
    EXPECT_EQ(QRect(p.value("x").toInt(), p.value("y").toInt(), p.value("w").toInt(), p.value("h").toInt()),
              QRect(0, 0, 960, 1080 - kBar));
    r.desktop->dragTo("a", 3, 3);
    EXPECT_EQ(r.desktop->snapPreview().value("slot").toString(), "top-left");
    r.desktop->dragTo("a", 900, 2);
    EXPECT_EQ(r.desktop->snapPreview().value("slot").toString(), "maximised");
    r.desktop->dragTo("a", 1918, 500);
    r.desktop->endDrag("a", 1918, 500);
    EXPECT_FALSE(r.desktop->snapPreview().value("visible").toBool());
    EXPECT_GE(preview.count(), 4);
    EXPECT_EQ(r.row("a").value("snap").toString(), "right");
    EXPECT_EQ(r.frame("a"), QRect(960, 0, 960, 1080 - kBar));
    EXPECT_EQ(r.sizes().last(), "size:a:resize:956x1002");  // slot minus decoration: a shared resize
    r.sync();
    // Pulling it off the slot gives it its free size back, under the pointer.
    r.desktop->beginDrag("a", 1440, 10);
    r.desktop->dragTo("a", 1300, 300);
    EXPECT_EQ(r.row("a").value("snap").toString(), "");
    EXPECT_EQ(r.sizes().last(), "size:a:resize:800x600");
    r.desktop->endDrag("a", 1300, 300);
    r.sync();
    EXPECT_EQ(r.frame("a").size(), QSize(804, 634));
    EXPECT_TRUE(r.frame("a").contains(QPoint(1300, 300)));
    // Dragging to the top edge maximises (shared); dragging a maximised window down restores it.
    r.desktop->beginDrag("a", r.frame("a").x() + 100, r.frame("a").y() + 10);
    r.desktop->dragTo("a", 900, 1);
    r.desktop->endDrag("a", 900, 1);
    r.sync();
    EXPECT_TRUE(r.row("a").value("maximised").toBool());
    r.desktop->beginDrag("a", 960, 10);
    r.desktop->dragTo("a", 960, 300);
    r.desktop->endDrag("a", 960, 300);
    EXPECT_EQ(r.sizes().last(), "size:a:restore:-1x-1");
    r.sync();
    EXPECT_FALSE(r.row("a").value("maximised").toBool());
    EXPECT_TRUE(r.frame("a").contains(QPoint(960, 300)));
}

TEST(Desktop, KeyboardMoveResizeMenuAndStacking) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.backend.addDesktopWindow("b", "forge", 12, {400, 300});
    r.sync();
    r.desktop->moveWindow("b", 500, 300);
    // Alt+F7: arrows move the active window, Enter ends; none of it reaches the remote.
    r.backend.log.clear();
    r.chord({in::key::LeftAlt}, in::key::F7);
    EXPECT_EQ(r.desktop->keyboardMode(), "move");
    r.tap(in::key::Right);
    r.tap(in::key::Down);
    r.key(in::key::LeftShift, true);
    r.tap(in::key::Left);  // fine step
    r.key(in::key::LeftShift, false);
    EXPECT_EQ(r.frame("b").topLeft(), QPoint(500 + 24 - 1, 300 + 24));
    r.tap(in::key::Enter);
    EXPECT_EQ(r.desktop->keyboardMode(), "");
    // Alt+F8: arrows resize (shared).
    r.chord({in::key::LeftAlt}, in::key::F8);
    EXPECT_EQ(r.desktop->keyboardMode(), "resize");
    r.tap(in::key::Right);
    r.tap(in::key::Right);
    r.tap(in::key::Up);
    r.tap(in::key::Escape);
    EXPECT_EQ(r.sizes().last(), "size:b:resize:448x276");
    for (const QString& k : r.keysSent())
        EXPECT_TRUE(k.contains("Alt")) << k.toStdString();  // only the Alt that preceded the chord
    r.sync();
    // Title-bar menu: local and shared actions.
    QStringList actions;
    for (const QVariant& v : r.desktop->windowMenu("b"))
        if (!v.toMap().value("separator").toBool())
            actions << v.toMap().value("action").toString();
    for (const char* a :
         {"maximise", "minimise", "alwaysOnTop", "sticky", "toDesktop", "close", "move", "resize", "snap"})
        EXPECT_TRUE(actions.contains(a)) << a;
    r.desktop->windowAction("b", "alwaysOnTop");
    EXPECT_TRUE(r.row("b").value("alwaysOnTop").toBool());
    r.desktop->activate("a");
    EXPECT_GT(r.row("b").value("z").toInt(), r.row("a").value("z").toInt());  // stays above the active window
    r.desktop->windowAction("b", "alwaysOnTop");
    r.desktop->activate("b");
    r.desktop->activate("a");
    EXPECT_GT(r.row("a").value("z").toInt(), r.row("b").value("z").toInt());
    r.desktop->addDesktop();
    r.desktop->windowAction("b", "toDesktop", 1);
    EXPECT_EQ(r.row("b").value("desktop").toInt(), 1);
    r.desktop->windowAction("a", "sticky");
    EXPECT_TRUE(r.row("a").value("sticky").toBool());
    // Overview: opens, arrows select, Enter activates, Esc closes; keys stay local.
    r.desktop->windowAction("b", "toDesktop", 0);
    r.backend.log.clear();
    r.chord({in::key::LeftGui}, in::key::W);
    EXPECT_TRUE(r.desktop->overviewOpen());
    EXPECT_EQ(r.desktop->overviewSelection(), "a");
    r.tap(in::key::Right);
    EXPECT_EQ(r.desktop->overviewSelection(), "b");
    r.tap(in::key::Enter);
    EXPECT_FALSE(r.desktop->overviewOpen());
    EXPECT_EQ(r.desktop->activeWindowId(), "b");
    r.desktop->showOverview();
    r.tap(in::key::Escape);
    EXPECT_FALSE(r.desktop->overviewOpen());
    EXPECT_TRUE(r.keysSent().isEmpty());
}

TEST(Desktop, SecondDisplayMoveBetweenDisplaysAndUltrawideThirds) {
    Rig r(topology({QRect(0, 0, 3440, 1440), QRect(3440, 0, 1920, 1080)}));
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    EXPECT_EQ(r.row("a").value("displayId").toInt(), 0);
    // Ultrawide: Meta+Left again walks half -> third -> two thirds.
    r.chord({in::key::LeftGui}, in::key::Left);
    EXPECT_EQ(r.frame("a").width(), 1720);
    r.chord({in::key::LeftGui}, in::key::Left);
    EXPECT_EQ(r.row("a").value("snap").toString(), "third-left");
    EXPECT_EQ(r.frame("a").width(), 1146);
    r.chord({in::key::LeftGui}, in::key::Left);
    EXPECT_EQ(r.row("a").value("snap").toString(), "two-thirds-left");
    // Meta+Shift+Right: the same slot on the next display.
    r.chord({in::key::LeftGui, in::key::LeftShift}, in::key::Right);
    EXPECT_EQ(r.row("a").value("displayId").toInt(), 1);
    EXPECT_EQ(r.frame("a").x(), 3440);
    r.desktop->snap("a", "none");
    r.sync();
    r.desktop->moveWindow("a", 3600, 200);
    r.chord({in::key::LeftGui, in::key::LeftShift}, in::key::Right);  // wraps to the first display
    EXPECT_EQ(r.row("a").value("displayId").toInt(), 0);
    EXPECT_TRUE(QRect(0, 0, 3440, 1440).intersects(r.frame("a")));
    // The inner edge between the displays is not a snap edge.
    r.desktop->beginDrag("a", r.frame("a").x() + 50, r.frame("a").y() + 10);
    r.desktop->dragTo("a", 3438, 500);
    EXPECT_FALSE(r.desktop->snapPreview().value("visible").toBool());
    r.desktop->dragTo("a", 5358, 500);
    EXPECT_EQ(r.desktop->snapPreview().value("displayId").toInt(), 1);
    r.desktop->endDrag("a", 5358, 500);
    EXPECT_EQ(r.frame("a"), QRect(3440 + 960, 0, 960, 1080 - kBar));
}

TEST(Desktop, TilesModeIsUntouchedAndSwitchingBackDropsWindowInput) {
    Rig r;
    r.backend.addDesktopWindow("a", "forge", 11, {800, 600});
    r.sync();
    EXPECT_EQ(r.shell.mode(), "desktop");
    EXPECT_TRUE(r.shell.invoke("view.mode.tiles"));
    EXPECT_EQ(r.shell.mode(), "tiles");
    EXPECT_FALSE(r.desktop->active());
    EXPECT_EQ(r.shell.targetWindowId(), "");
    EXPECT_EQ(r.desktop->windows()->count(), 0);
    EXPECT_FALSE(r.shell.invoke("desktop.show"));  // window-manager commands only exist in desktop mode
    // Keys follow the tile focus again; Meta is an ordinary key for the remote.
    r.backend.log.clear();
    r.tap(in::key::LeftGui);
    EXPECT_FALSE(r.keysSent().isEmpty());
    EXPECT_TRUE(r.shell.invoke("view.mode.toggle"));
    EXPECT_TRUE(r.desktop->active());
    r.sync();
    EXPECT_EQ(r.desktop->windows()->count(), 1);
    EXPECT_FALSE(r.shell.setMode("nonsense"));
}

// ---------------------------------------------------------------- QML surface ----

namespace {
template <class Backend>
struct DesktopTestUi {
    Backend backend;
    ShellSettings settings;
    WorkspaceController workspace{&backend, &settings};
    ShellController shell{&backend, &workspace, &settings};
    std::unique_ptr<DesktopController> desktop;
    DesktopIntegration integration;
    OnboardingController onboarding{&backend};
    ProblemReporter reporter{ProblemReporter::Sources{}};
    QQmlApplicationEngine engine;
    std::unique_ptr<WindowManager> windows;

    explicit DesktopTestUi(const L::Topology& desk, const QString& mode = "desktop") : backend(desk) {
        backend.setAutonomous(false);
        backend.setResponseDelayMs(0);
        QObject::connect(&shell, &ShellController::modeChanged, &backend,
                         [this] { backend.setDesktopDemo(shell.desktopMode()); });
        desktop = std::make_unique<DesktopController>(&backend, &workspace, &shell);
        workspace.setDebounce(L::DebounceConfig{std::chrono::milliseconds(20), std::chrono::milliseconds(200)});
        shell.setMode(mode);
        shell.setFollowWindowActivation(false);
        QCoreApplication::instance()->installEventFilter(&shell);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("workspace", &workspace);
        engine.rootContext()->setContextProperty("shell", &shell);
        engine.rootContext()->setContextProperty("desktop", desktop.get());
        engine.rootContext()->setContextProperty("settings", &settings);
        engine.rootContext()->setContextProperty("headless", true);
        engine.rootContext()->setContextProperty("desktopIntegration", &integration);
        engine.rootContext()->setContextProperty("onboarding", &onboarding);
        engine.rootContext()->setContextProperty("reporter", &reporter);
        DesktopController::installImageProvider(&engine);
        windows = std::make_unique<WindowManager>(&engine, &workspace, &shell, WindowManager::Options{});
    }
    ~DesktopTestUi() { QCoreApplication::instance()->removeEventFilter(&shell); }

    static bool isType(QQuickItem* item, const char* type) {
        return QString::fromLatin1(item->metaObject()->className()).startsWith(QLatin1String(type));
    }
    static void collect(QQuickItem* root, const char* type, QList<QQuickItem*>& out) {
        if (isType(root, type))
            out.push_back(root);
        for (QQuickItem* child : root->childItems())
            collect(child, type, out);
    }
    static QQuickItem* named(QQuickItem* root, const QString& name) {
        if (root->objectName() == name)
            return root;
        for (QQuickItem* child : root->childItems())
            if (QQuickItem* found = named(child, name))
                return found;
        return nullptr;
    }
    static int visibleCount(QQuickItem* root, const char* type) {
        QList<QQuickItem*> all;
        collect(root, type, all);
        int n = 0;
        for (QQuickItem* i : all)
            n += i->isVisible() ? 1 : 0;
        return n;
    }
    QQuickItem* frame(QQuickWindow* w, const QString& id) {
        QList<QQuickItem*> all;
        collect(w->contentItem(), "WindowFrame_QMLTYPE", all);
        for (QQuickItem* i : all)
            if (i->property("item").toMap().value("id").toString() == id)
                return i;
        return nullptr;
    }
    QVariantMap row(const QString& id) const { return desktop->windows()->byId(id); }
    static void mouse(QQuickWindow* w, QEvent::Type type, QPointF pos, Qt::MouseButton button = Qt::LeftButton) {
        const Qt::MouseButtons held = type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::MouseButtons(button);
        QMouseEvent ev(type, pos, w->mapToGlobal(pos), type == QEvent::MouseMove ? Qt::NoButton : button,
                       type == QEvent::MouseMove ? Qt::MouseButtons(Qt::LeftButton) : held, Qt::NoModifier);
        QCoreApplication::sendEvent(w, &ev);
    }
    static void drag(QQuickWindow* w, QPointF from, QPointF to) {
        mouse(w, QEvent::MouseButtonPress, from);
        for (int i = 1; i <= 4; ++i)
            mouse(w, QEvent::MouseMove, from + (to - from) * (i / 4.0));
        mouse(w, QEvent::MouseButtonRelease, to);
    }
    static void key(QQuickWindow* w, bool press, int qtKey, Qt::KeyboardModifiers mods, const QString& text = {}) {
        const in::Usage usage = remotewm::shell::qtKeyToUsage(qtKey);
        QKeyEvent ev(press ? QEvent::KeyPress : QEvent::KeyRelease, qtKey, mods,
                     remotewm::shell::nativeScancodeForUsage(usage), 0, 0, press ? text : QString());
        QCoreApplication::sendEvent(w, &ev);
    }
};
}  // namespace

using Ui = DesktopTestUi<DemoBackend>;

#ifdef _WIN32
#include "local_loopback_test_win.h"
#endif

TEST(DesktopUi, ColourSchemesKeepTextAndAccentLegible) {
    Ui ui(topology({QRect(0, 0, 900, 600)}));
    auto* theme = ui.engine.singletonInstance<QObject*>("RemoteWM.Shell", "Theme");
    ASSERT_TRUE(theme);
    const auto luminance = [theme](const char* name) {
        const QColor colour = theme->property(name).value<QColor>();
        EXPECT_TRUE(colour.isValid());
        const auto linear = [](double x) { return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4); };
        return 0.2126 * linear(colour.redF()) + 0.7152 * linear(colour.greenF()) + 0.0722 * linear(colour.blueF());
    };
    const auto contrast = [&](const char* fg, const char* bg) {
        const double a = luminance(fg), b = luminance(bg);
        return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
    };
    for (const bool light : {false, true}) {
        theme->setProperty("light", light);
        EXPECT_GE(contrast("text", "surface1"), 7.0);
        for (const auto* name : {"amber", "teal", "blue", "violet", "system"}) {
            theme->setProperty("accent", QString::fromLatin1(name));
            EXPECT_GE(contrast("local", "surface2"), 4.5) << name;
            EXPECT_GE(contrast("textOnAccent", "local"), 4.5) << name;
        }
    }
}

TEST(DesktopUi, AppOnlyAudioCanBeSelectedWithoutHostMixerControls) {
    struct AudioDemo : DemoBackend {
        using DemoBackend::DemoBackend;
        using DemoBackend::syncEndpoints;
        QVariantMap selected;
        bool invokeCommand(const QString& id, const QVariantMap& args) override {
            if (id != "audio.source")
                return DemoBackend::invokeCommand(id, args);
            selected = args;
            return true;
        }
    };
    const auto desk = topology({kFullHd});
    DesktopTestUi<AudioDemo> ui(desk);
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    auto* window = ui.windows->windowForDisplay(ui.shell.uiDisplay());
    ASSERT_TRUE(window);
    const auto host = ui.row("dw-forge-term").value("endpointId").toString();
    ASSERT_FALSE(host.isEmpty());
    auto rows = ui.backend.endpoints()->toList();
    for (auto& row : rows) {
        auto ep = row.toMap();
        if (ep.value("id") != host)
            continue;
        ep.insert("state", "Live");
        ep.insert("audioAction", "play");
        ep.insert("processPlaybackOnly", true);
        ep.insert("hostSoundReady", true);
        row = ep;
    }
    ui.backend.syncEndpoints(rows);
    ASSERT_TRUE(ui.shell.invoke("desktop.settings"));
    spin(50);
    auto* panel = Ui::named(window->contentItem(), "desktopSettings");
    ASSERT_TRUE(panel);
    panel->setProperty("page", "audio");
    spin(40);
    QList<QQuickItem*> buttons;
    Ui::collect(panel, "PillButton", buttons);
    ASSERT_TRUE(ui.backend.selected.isEmpty());
    for (auto* button : buttons) {
        if (!button->isVisible() || button->property("text").toString() != "Listen")
            continue;
        ASSERT_TRUE(QMetaObject::invokeMethod(button, "activated"));
        EXPECT_EQ(ui.backend.selected.value("endpointId").toString(), host);
        EXPECT_EQ(ui.row(ui.backend.selected.value("window").toString()).value("endpointId").toString(), host);
        return;
    }
    FAIL() << "Missing app-only source picker";
}

TEST(DesktopUi, SettingsFiltersAndKeepsKeyboardFocusInside) {
    const auto desk = topology({QRect(0, 0, 900, 600)});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    auto* window = ui.windows->windowForDisplay(ui.shell.uiDisplay());
    ASSERT_TRUE(window);
    ASSERT_TRUE(ui.shell.invoke("desktop.settings"));
    spin(60);
    auto* panel = Ui::named(window->contentItem(), "desktopSettings");
    ASSERT_TRUE(panel && panel->isVisible());
    auto* search = Ui::named(panel, "settingsSearch");
    ASSERT_TRUE(search && search->hasActiveFocus());
    const auto press = [&](int key, Qt::KeyboardModifiers mods = Qt::NoModifier) {
        Ui::key(window, true, key, mods);
        Ui::key(window, false, key, mods);
        spin(5);
    };
    search->setProperty("text", "microphone");
    spin(10);
    EXPECT_EQ(panel->property("page"), "audio");
    search->setProperty("text", "size text");
    spin(10);
    EXPECT_EQ(panel->property("page"), "appearance");
    search->setProperty("text", "");
    press(Qt::Key_Tab);
    ASSERT_TRUE(window->activeFocusItem());
    EXPECT_NE(window->activeFocusItem(), search);
    press(Qt::Key_Return);
    EXPECT_EQ(panel->property("page"), "settings");
    for (int i = 0; i < 56; ++i) {
        if (i < 28)
            press(Qt::Key_Backtab, Qt::ShiftModifier);
        else
            press(Qt::Key_Tab);
        auto* focused = window->activeFocusItem();
        while (focused && focused != panel)
            focused = focused->parentItem();
        ASSERT_EQ(focused, panel) << i;
    }
    press(Qt::Key_Escape);
    EXPECT_FALSE(panel->isVisible());
}

TEST(DesktopUi, SettingsCanStopAReconnectWithoutChangingTheActiveMachine) {
    const auto desk = topology({QRect(0, 0, 1200, 760)});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    auto* window = ui.windows->windowForDisplay(ui.shell.uiDisplay());
    ASSERT_TRUE(window);
    ASSERT_TRUE(ui.shell.invoke("desktop.machines"));
    spin(60);
    auto* cancel = Ui::named(window->contentItem(), "disconnect-xps");
    ASSERT_TRUE(cancel && cancel->isVisible());
    EXPECT_EQ(cancel->property("text").toString(), "Cancel connection");
    ASSERT_TRUE(QMetaObject::invokeMethod(cancel, "activated"));
    spin(50);
    bool offline = false, live = false;
    for (const auto& ep : ui.backend.endpoints()->rows()) {
        if (ep.value("alias") == "xps")
            offline = ep.value("state") == "Offline";
        if (ep.value("alias") == "forge")
            live = ep.value("state") == "Live";
    }
    EXPECT_TRUE(offline);
    EXPECT_TRUE(live);
}

TEST(DesktopUi, SettingsEscapeCancelsResetBeforeClosingDialog) {
    const auto desk = topology({QRect(0, 0, 960, 640)});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    auto* window = ui.windows->windowForDisplay(ui.shell.uiDisplay());
    ASSERT_TRUE(window);
    ASSERT_TRUE(ui.shell.invoke("desktop.shortcuts"));
    spin(60);
    auto* panel = Ui::named(window->contentItem(), "desktopSettings");
    ASSERT_TRUE(panel);
    auto* reset = Ui::named(panel, "Restore defaults");
    auto* confirm = Ui::named(panel, "Reset shortcuts");
    ASSERT_TRUE(reset && confirm);
    ASSERT_TRUE(reset->isVisible());
    EXPECT_FALSE(confirm->isVisible());
    const auto click = [&](QQuickItem* item) {
        const auto pos = item->mapToScene(item->boundingRect().center());
        Ui::mouse(window, QEvent::MouseButtonPress, pos);
        Ui::mouse(window, QEvent::MouseButtonRelease, pos);
        spin(10);
    };
    click(reset);
    EXPECT_TRUE(confirm->isVisible());
    EXPECT_EQ(reset->property("text").toString(), "Cancel");
    Ui::key(window, true, Qt::Key_Escape, Qt::NoModifier);
    Ui::key(window, false, Qt::Key_Escape, Qt::NoModifier);
    spin(15);
    EXPECT_TRUE(panel->isVisible());
    EXPECT_FALSE(confirm->isVisible());
    click(reset);
    click(confirm);
    EXPECT_EQ(panel->property("message").toString(), "Default shortcuts restored.");
    EXPECT_FALSE(confirm->isVisible());
}

TEST(DesktopUi, SettingsRowsFitLargeTextAtSmallWindowSizes) {
    const auto desk = topology({QRect(0, 0, 720, 480)});
    Ui ui(desk);
    ui.settings.setTextScale(1.8);
    auto* theme = ui.engine.singletonInstance<QObject*>("RemoteWM.Shell", "Theme");
    ASSERT_TRUE(theme);
    theme->setProperty("textScale", ui.settings.textScale());
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    auto* window = ui.windows->windowForDisplay(ui.shell.uiDisplay());
    ASSERT_TRUE(window);
    ASSERT_TRUE(ui.shell.invoke("desktop.settings"));
    spin(60);
    auto* panel = Ui::named(window->contentItem(), "desktopSettings");
    ASSERT_TRUE(panel);
    auto* toggle = Ui::named(panel, "settingsToggle");
    ASSERT_TRUE(toggle);
    int checked = 0;
    bool wrapped = false;
    for (auto* item : toggle->parentItem()->childItems()) {
        if (item->objectName() != "settingsToggle" || !item->isVisible())
            continue;
        ++checked;
        wrapped |= item->height() > 48;
        for (auto* child : item->childItems()) {
            EXPECT_GE(child->y(), -1);
            EXPECT_LE(child->y() + child->height(), item->height() + 1);
        }
    }
    EXPECT_GE(checked, 5);
    EXPECT_TRUE(wrapped);
}

TEST(DesktopUi, OverviewDropMovesWindowToAnotherDisplay) {
    auto desk = topology({QRect(0, 0, 1600, 900), QRect(1600, 0, 1280, 800)});
    desk.displays[1].scale = 1.5;
    desk.displays[1].pixels = {1920, 1200};
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    ui.desktop->showOverview();
    spin(50);
    auto* window = ui.windows->windowForDisplay(ui.shell.uiDisplay());
    auto* cell = Ui::named(window->contentItem(), "overviewCell");
    auto* display = Ui::named(window->contentItem(), "overviewDisplay1");
    ASSERT_TRUE(cell && cell->isVisible());
    ASSERT_TRUE(display && display->isVisible());
    Ui::drag(window, cell->mapToScene(cell->boundingRect().center()),
             display->mapToScene(display->boundingRect().center()));
    spin(50);
    int moved = 0;
    for (const auto& row : ui.desktop->windows()->rows())
        if (!row.value("popup").toBool() && row.value("x").toInt() >= 1600)
            ++moved;
    EXPECT_GT(moved, 0);
}

TEST(DesktopUi, CompositionSendsOnlyCommittedScalars) {
    const auto desk = topology({kFullHd});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    ui.desktop->activate("dw-forge-term");
    auto* window = ui.windows->windowForDisplay(0);
    window->requestActivate();
    spin(50);
    auto* input = Ui::named(window->contentItem(), "inputComposition");
    ASSERT_TRUE(input && input->hasActiveFocus());
    const auto before = ui.backend.forwardedKeyEvents();
    QInputMethodEvent preedit(QStringLiteral("ni"), {});
    QCoreApplication::sendEvent(input, &preedit);
    EXPECT_EQ(ui.backend.forwardedKeyEvents(), before);
    QInputMethodEvent commit;
    commit.setCommitString(QStringLiteral("你🙂"));
    QCoreApplication::sendEvent(input, &commit);
    EXPECT_EQ(ui.backend.forwardedKeyEvents(), before + 2);
    ui.desktop->showOverview();
    ui.shell.commitInputMethod(QStringLiteral("local"));
    EXPECT_EQ(ui.backend.forwardedKeyEvents(), before + 2);
}

TEST(DesktopUi, OneDesktopSurfacePerDisplayWithTheWindowsAndATaskbar) {
    const L::Topology desk = topology({QRect(0, 0, 1920, 1080), QRect(1920, 0, 1280, 1024)});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk)) << ui.windows->lastError().toStdString();
    spin(150);
    ASSERT_EQ(ui.windows->displayWindows().size(), 2);
    QQuickWindow* first = ui.windows->windowForDisplay(0);
    QQuickWindow* second = ui.windows->windowForDisplay(1);
    EXPECT_TRUE(first->title().contains("desktop"));
    EXPECT_EQ(first->geometry(), QRect(0, 0, 1920, 1080));
    EXPECT_EQ(second->geometry(), QRect(1920, 0, 1280, 1024));
    // The demo's application windows, from three hosts (plus the agentless demo endpoints' remote desktops, each on
    // a virtual desktop of its own: ADR 0011).
    int appWindows = 0;
    for (const QVariantMap& r : ui.desktop->windows()->rows())
        appWindows += r.value("remoteDesktop").toBool() ? 0 : 1;
    ASSERT_EQ(appWindows, 6);
    // Every window starts on the primary display: drawn there, not on the other surface.
    EXPECT_EQ(Ui::visibleCount(first->contentItem(), "WindowFrame_QMLTYPE"), 6);
    EXPECT_EQ(Ui::visibleCount(second->contentItem(), "WindowFrame_QMLTYPE"), 0);
    // A frame is where its row says, in the surface's own coordinates; the title bar shows the host.
    QQuickItem* editor = ui.frame(first, "dw-forge-editor");
    ASSERT_TRUE(editor);
    EXPECT_EQ(editor->x(), ui.row("dw-forge-editor").value("x").toDouble());
    EXPECT_EQ(editor->width(), 1040 + 2 * kBorder);
    QQuickItem* chip = Ui::named(editor, "hostChip");
    ASSERT_TRUE(chip);
    EXPECT_TRUE(chip->isVisible());
    // Moving a window onto the second display moves its frame to that surface (in that surface's coordinates).
    ui.desktop->moveWindow("dw-forge-term", 2000, 100);
    spin(30);
    EXPECT_FALSE(ui.frame(first, "dw-forge-term")->isVisible());
    QQuickItem* onSecond = ui.frame(second, "dw-forge-term");
    ASSERT_TRUE(onSecond && onSecond->isVisible());
    EXPECT_EQ(onSecond->x(), 80);
    // A window across the boundary is drawn by both.
    ui.desktop->moveWindow("dw-forge-term", 1700, 100);
    spin(30);
    EXPECT_TRUE(ui.frame(first, "dw-forge-term")->isVisible());
    EXPECT_TRUE(ui.frame(second, "dw-forge-term")->isVisible());
    // Each surface has a task bar in the strut the settings reserve (the panel's, or the built-in fallback).
    for (QQuickWindow* w : {first, second}) {
        QQuickItem* slot = Ui::named(w->contentItem(), "taskbarSlot");
        ASSERT_TRUE(slot);
        EXPECT_EQ(slot->height(), 44);
        EXPECT_EQ(slot->y(), w->height() - 44);
        EXPECT_TRUE(Ui::named(slot, "startButton")) << "no task bar loaded";
    }
    EXPECT_EQ(ui.desktop->workArea(1), QRectF(1920, 0, 1280, 1024 - 44));
    const QImage shot = ui.windows->grabAll();
    EXPECT_EQ(shot.size(), QSize(1920 + 1280, 1080));
}

TEST(DesktopUi, TitleTintPreservesHostIdentityAndHighContrast) {
    const auto desk = topology({kFullHd});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    ui.desktop->activate("dw-forge-editor");
    auto* frame = ui.frame(ui.windows->windowForDisplay(0), "dw-forge-editor");
    auto* theme = ui.engine.singletonInstance<QObject*>("RemoteWM.Shell", "Theme");
    ASSERT_TRUE(frame && theme);
    const auto original = frame->property("titleBg").value<QColor>();
    const auto host = frame->property("host");
    theme->setProperty("chromeColours", QVariantMap{{"activeTitle", "#ff0000"}});
    const auto tint = frame->property("titleBg").value<QColor>();
    EXPECT_NE(tint, original);
    EXPECT_GT(tint.red(), tint.blue());
    EXPECT_EQ(frame->property("host"), host);
    theme->setProperty("highContrast", true);
    EXPECT_EQ(frame->property("titleBg").value<QColor>(), original);
}

TEST(DesktopUi, WallpaperClearsUnderShieldAndTiledInputMapsToSourcePixels) {
    QTemporaryDir dir;
    QImage image(16, 16, QImage::Format_RGB32);
    image.fill(Qt::blue);
    const QString path = dir.filePath("test.png");
    ASSERT_TRUE(image.save(path));
    const auto desk = topology({kFullHd});
    Ui ui(desk);
    ASSERT_TRUE(ui.settings.setWallpaper(path));
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    auto* w = ui.windows->windowForDisplay(0);
    auto* wallpaper = Ui::named(w->contentItem(), "desktopWallpaper");
    ASSERT_TRUE(wallpaper);
    EXPECT_EQ(wallpaper->property("source").toUrl(), QUrl::fromLocalFile(path));
    ui.desktop->setDesktopTiled(0, true);
    spin(80);
    const auto row = ui.row("dw-forge-editor");
    ASSERT_LT(row.value("scale").toDouble(), 1);
    const QPointF mid(row.value("contentX").toInt() + row.value("contentW").toInt() * 0.5,
                      row.value("contentY").toInt() + row.value("contentH").toInt() * 0.5);
    Ui::mouse(w, QEvent::MouseButtonPress, mid);
    Ui::mouse(w, QEvent::MouseButtonRelease, mid);
    EXPECT_EQ(ui.shell.targetWindowId(), "dw-forge-editor");
    EXPECT_NEAR(ui.backend.lastPointer().x(), 520, 2);
    EXPECT_NEAR(ui.backend.lastPointer().y(), 330, 2);
    ASSERT_TRUE(ui.backend.invokeCommand("security.shield", {{"enabled", true}}));
    spin(20);
    EXPECT_TRUE(wallpaper->property("source").toUrl().isEmpty());
}

TEST(DesktopUi, PeekTemporarilyShowsMinimisedWindowWithoutActivation) {
    const auto desk = topology({kFullHd});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    auto* w = ui.windows->windowForDisplay(0);
    const QString id = "dw-win-files";
    ui.desktop->minimise(id);
    ui.desktop->activate("dw-forge-term");
    auto* target = ui.frame(w, id);
    auto* active = ui.frame(w, "dw-forge-term");
    ASSERT_TRUE(target && active);
    const auto z = target->z();
    EXPECT_FALSE(target->isVisible());
    ui.desktop->setPeekId(id);
    EXPECT_TRUE(target->isVisible());
    EXPECT_GT(target->z(), active->z());
    EXPECT_EQ(target->scale(), 1);
    EXPECT_EQ(ui.backend.windowTier(id), "visible");
    EXPECT_EQ(ui.shell.targetWindowId(), "dw-forge-term");
    ui.desktop->setPeekId({});
    EXPECT_FALSE(target->isVisible());
    EXPECT_EQ(target->z(), z);
    EXPECT_EQ(ui.backend.windowTier(id), "hidden");
    EXPECT_EQ(ui.shell.targetWindowId(), "dw-forge-term");
}

TEST(DesktopUi, FallbackTaskbarWorksWithoutThePanel) {
    const L::Topology desk = topology({kFullHd});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk)) << ui.windows->lastError().toStdString();
    QQuickWindow* w = ui.windows->windowForDisplay(0);
    w->setProperty("usePanel", false);
    spin(150);
    EXPECT_EQ(Ui::visibleCount(w->contentItem(), "FallbackTaskbar_QMLTYPE"), 1);
    QQuickItem* slot = Ui::named(w->contentItem(), "taskbarSlot");
    QList<QQuickItem*> entries;
    Ui::collect(slot, "QQuickRectangle", entries);
    int tasks = 0;
    for (QQuickItem* i : entries)
        tasks += i->objectName() == "taskEntry" ? 1 : 0;
    EXPECT_EQ(tasks, static_cast<int>(ui.desktop->taskbarEntries().size()));
    EXPECT_GE(tasks, 5);
    // Its launcher button asks for the launcher; without the panel the built-in one opens.
    Spy launcher(ui.desktop.get(), &DesktopController::launcherRequested);
    QQuickItem* start = Ui::named(slot, "startButton");
    ASSERT_TRUE(start);
    const QPointF at = start->mapToScene(QPointF(start->width() / 2, start->height() / 2));
    Ui::mouse(w, QEvent::MouseButtonPress, at);
    Ui::mouse(w, QEvent::MouseButtonRelease, at);
    spin(30);
    EXPECT_EQ(launcher.count(), 1);
    QQuickItem* fallback = Ui::named(w->contentItem(), "fallbackLauncher");
    ASSERT_TRUE(fallback);
    EXPECT_TRUE(fallback->isVisible());
    EXPECT_TRUE(ui.desktop->panelActive());  // the launcher holds the keyboard: nothing goes to a remote
    Ui::key(w, true, Qt::Key_Escape, Qt::NoModifier);
    Ui::key(w, false, Qt::Key_Escape, Qt::NoModifier);
    spin(30);
    EXPECT_FALSE(fallback->isVisible());
    EXPECT_FALSE(ui.desktop->panelActive());
}

TEST(DesktopUi, TitleBarDragMovesLocallyAndTheResizeGripSendsASharedCommand) {
    const L::Topology desk = topology({kFullHd});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk)) << ui.windows->lastError().toStdString();
    spin(150);
    QQuickWindow* w = ui.windows->windowForDisplay(0);
    ui.desktop->moveWindow("dw-win-files", 1000, 200);  // 764x514 frame, clear of the others' title bars
    ui.desktop->activate("dw-win-files");
    spin(30);
    const QVariantMap before = ui.row("dw-win-files");
    // Drag by the title bar (right of the host chip, left of the buttons).
    Ui::mouse(w, QEvent::MouseButtonPress, {1400, 216});
    Ui::mouse(w, QEvent::MouseMove, {1300, 256});
    auto* frame = ui.frame(w, "dw-win-files");
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->position(), QPointF(900, 240));  // synchronous, before pumping events
    EXPECT_EQ(frame->property("item").toMap().value("x").toInt(), 1000);
    ui.desktop->syncNow();  // a backend refresh must not pull the window back
    EXPECT_EQ(frame->position(), QPointF(900, 240));
    Ui::mouse(w, QEvent::MouseMove, {1200, 316});
    EXPECT_EQ(frame->position(), QPointF(800, 300));
    Ui::mouse(w, QEvent::MouseButtonRelease, {1150, 336});  // last move was coalesced
    spin(30);
    EXPECT_EQ(ui.row("dw-win-files").value("x").toInt(), 750);
    EXPECT_EQ(ui.row("dw-win-files").value("y").toInt(), 320);
    EXPECT_EQ(ui.frame(w, "dw-win-files")->x(), 750);
    EXPECT_EQ(ui.row("dw-win-files").value("w"), before.value("w"));
    EXPECT_TRUE(ui.backend.sizeCommandLog().isEmpty());  // moving never talks to the endpoint
    // Drag the right edge: the endpoint is asked for the new size (and follows at once in this demo).
    const QRect f(750, 320, before.value("w").toInt(), before.value("h").toInt());
    Ui::drag(w, QPointF(f.right() + 3, f.center().y()), QPointF(f.right() + 3 + 120, f.center().y()));
    spin(120);
    ASSERT_FALSE(ui.backend.sizeCommandLog().isEmpty());
    EXPECT_EQ(ui.backend.sizeCommandLog().last(), "dw-win-files:resize:880x480");
    EXPECT_EQ(ui.row("dw-win-files").value("w").toInt(), 884);
    EXPECT_EQ(ui.row("dw-win-files").value("remoteW").toInt(), 880);
    EXPECT_FALSE(ui.row("dw-win-files").value("pending").toBool());
    EXPECT_EQ(ui.frame(w, "dw-win-files")->width(), 884);
    // Double-click on the title bar maximises (shared).
    const QPointF title(750 + 400, 320 + 16);
    Ui::mouse(w, QEvent::MouseButtonPress, title);
    Ui::mouse(w, QEvent::MouseButtonRelease, title);
    Ui::mouse(w, QEvent::MouseButtonPress, title);  // the platform delivers the second press, then the double click
    Ui::mouse(w, QEvent::MouseButtonDblClick, title);
    Ui::mouse(w, QEvent::MouseButtonRelease, title);
    spin(60);
    EXPECT_TRUE(ui.row("dw-win-files").value("maximised").toBool());
    EXPECT_EQ(ui.frame(w, "dw-win-files")->width(), 1920);
    EXPECT_EQ(ui.frame(w, "dw-win-files")->height(), 1080 - 44);
    EXPECT_TRUE(ui.backend.sizeCommandLog().last().startsWith("dw-win-files:maximise:"));
}

TEST(DesktopUi, ClickFocusesAndRoutesInputToThatWindow) {
    const L::Topology desk = topology({kFullHd});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk)) << ui.windows->lastError().toStdString();
    spin(150);
    QQuickWindow* w = ui.windows->windowForDisplay(0);
    ui.desktop->moveWindow("dw-forge-term", 1100, 500);
    spin(30);
    ASSERT_NE(ui.desktop->activeWindowId(), "dw-forge-term");
    const int pointerBefore = ui.backend.forwardedPointerEvents();
    // Click into the terminal's content.
    const QPointF inside(1100 + 300, 500 + kTitle + 150);
    Ui::mouse(w, QEvent::MouseButtonPress, inside);
    Ui::mouse(w, QEvent::MouseButtonRelease, inside);
    spin(30);
    EXPECT_EQ(ui.desktop->activeWindowId(), "dw-forge-term");
    EXPECT_EQ(ui.shell.targetWindowId(), "dw-forge-term");
    EXPECT_TRUE(ui.row("dw-forge-term").value("active").toBool());
    EXPECT_GT(ui.backend.forwardedPointerEvents(), pointerBefore);               // the click itself is passed on
    EXPECT_EQ(ui.backend.lastPointer(), QPointF(300 - kBorder, 150 - kBorder));  // in the window's own pixels
    EXPECT_EQ(ui.backend.windowTier("dw-forge-term"), "focused");
    // Keys go to it…
    const int keysBefore = ui.backend.forwardedKeyEvents();
    Ui::key(w, true, Qt::Key_L, Qt::NoModifier, "l");
    Ui::key(w, false, Qt::Key_L, Qt::NoModifier);
    EXPECT_EQ(ui.backend.forwardedKeyEvents(), keysBefore + 2);
    EXPECT_EQ(ui.backend.lastKeyWindow(), "dw-forge-term");
    // …but not the window manager's: Alt+Tab opens the switcher with live thumbnails instead.
    Ui::key(w, true, Qt::Key_Alt, Qt::NoModifier);
    Ui::key(w, true, Qt::Key_Tab, Qt::AltModifier);
    Ui::key(w, false, Qt::Key_Tab, Qt::AltModifier);
    spin(60);
    EXPECT_TRUE(ui.desktop->switcher().value("open").toBool());
    QQuickItem* card = Ui::named(w->contentItem(), "switcherCard");
    ASSERT_TRUE(card);
    EXPECT_TRUE(card->isVisible());
    QList<QQuickItem*> thumbs;
    Ui::collect(card, "WindowThumbnail_QMLTYPE", thumbs);
    EXPECT_EQ(thumbs.size(), 6);
    int withPixels = 0;
    for (QQuickItem* t : thumbs)
        withPixels += t->property("hasFrame").toBool() ? 1 : 0;
    EXPECT_EQ(withPixels, 6);  // live: each shows its window's surface
    const QString expected = ui.desktop->switcher().value("items").toList()[1].toMap().value("id").toString();
    Ui::key(w, false, Qt::Key_Alt, Qt::NoModifier);
    spin(30);
    EXPECT_FALSE(ui.desktop->switcher().value("open").toBool());
    EXPECT_EQ(ui.desktop->activeWindowId(), expected);
    // Minimise from the title bar button: local, the stream pauses.
    ui.desktop->minimise("dw-forge-term");
    spin(30);
    EXPECT_FALSE(ui.frame(w, "dw-forge-term")->isVisible());
    EXPECT_EQ(ui.backend.windowTier("dw-forge-term"), "hidden");
}

TEST(DesktopUi, AnotherClientsFocusShowsTheSecondBorderWithItsName) {
    const L::Topology desk = topology({kFullHd});
    Ui ui(desk);
    ASSERT_TRUE(ui.windows->start(desk)) << ui.windows->lastError().toStdString();
    spin(150);
    QQuickWindow* w = ui.windows->windowForDisplay(0);
    // The demo's second client starts out in the browser on the Mac.
    QQuickItem* browser = ui.frame(w, "dw-mac-browser");
    ASSERT_TRUE(browser);
    QQuickItem* border = Ui::named(browser, "otherFocusBorder");
    ASSERT_TRUE(border);
    EXPECT_TRUE(border->isVisible());
    EXPECT_EQ(border->property("border").value<QObject*>()->property("color").value<QColor>(), QColor("#FF7AC6"));
    EXPECT_TRUE(Ui::named(browser, "otherFocusTag")->isVisible());
    EXPECT_EQ(ui.row("dw-mac-browser").value("focusClientName").toString(), "Studio desktop");
    // Other windows have none.
    EXPECT_FALSE(Ui::named(ui.frame(w, "dw-forge-editor"), "otherFocusBorder")->isVisible());
    // It moves when the other client does (one remote focus per endpoint and client).
    ui.backend.simulateOtherClientFocus("dw-mac-mail");
    spin(30);
    EXPECT_FALSE(border->isVisible());
    EXPECT_TRUE(Ui::named(ui.frame(w, "dw-mac-mail"), "otherFocusBorder")->isVisible());
    // Typing into that window is allowed and announced once.
    Spy noticed(ui.desktop.get(), &DesktopController::sharedTypingNoticed);
    ui.desktop->activate("dw-forge-editor");
    spin(30);
    ui.backend.simulateOtherClientFocus("dw-forge-editor");  // they click into it again
    spin(30);
    Ui::key(w, true, Qt::Key_A, Qt::NoModifier, "a");
    Ui::key(w, false, Qt::Key_A, Qt::NoModifier);
    Ui::key(w, true, Qt::Key_B, Qt::NoModifier, "b");
    Ui::key(w, false, Qt::Key_B, Qt::NoModifier);
    EXPECT_EQ(noticed.count(), 1);
    EXPECT_EQ(ui.backend.lastKeyWindow(), "dw-forge-editor");
}

TEST(DesktopUi, DesktopsOverviewAndRunTimeModeSwitch) {
    const L::Topology desk = topology({kFullHd});
    Ui ui(desk, "tiles");
    ASSERT_TRUE(ui.windows->start(desk)) << ui.windows->lastError().toStdString();
    spin(100);
    QPointer<QQuickWindow> tiles = ui.windows->windowForDisplay(0);
    EXPECT_GE(Ui::visibleCount(tiles->contentItem(), "Tile_QMLTYPE"), 1);  // the tile workspace, as before
    EXPECT_FALSE(ui.desktop->active());
    // <Leader> command / palette entry: desktop mode. The display's window is rebuilt as a desktop surface.
    ASSERT_TRUE(ui.shell.invoke("view.mode.desktop"));
    spin(200);
    ASSERT_EQ(ui.windows->displayWindows().size(), 1);
    QQuickWindow* w = ui.windows->windowForDisplay(0);
    EXPECT_NE(w, tiles.data());
    EXPECT_TRUE(w->isVisible());
    EXPECT_EQ(Ui::visibleCount(w->contentItem(), "Tile_QMLTYPE"), 0);
    EXPECT_EQ(Ui::visibleCount(w->contentItem(), "WindowFrame_QMLTYPE"), 6);
    // Virtual desktops: windows of other desktops are not drawn.
    ui.desktop->addDesktop();
    const int added = static_cast<int>(ui.desktop->desktops().size()) - 1;  // after the remote desktops
    ui.desktop->moveWindowToDesktop("dw-mac-mail", added);
    ui.desktop->moveWindowToDesktop("dw-mac-browser", added);
    spin(30);
    EXPECT_EQ(Ui::visibleCount(w->contentItem(), "WindowFrame_QMLTYPE"), 4);
    ui.desktop->switchDesktop(added);
    spin(30);
    EXPECT_EQ(Ui::visibleCount(w->contentItem(), "WindowFrame_QMLTYPE"), 2);
    EXPECT_EQ(ui.backend.windowTier("dw-forge-editor"), "hidden");
    // Overview: a cell per window of this desktop, and the pager strip with every desktop.
    ui.desktop->showOverview();
    spin(60);
    QList<QQuickItem*> all;
    Ui::collect(w->contentItem(), "QQuickItem", all);
    int cells = 0;
    for (QQuickItem* i : all)
        cells += i->objectName() == "overviewCell" && i->isVisible() ? 1 : 0;
    EXPECT_EQ(cells, 2);
    QQuickItem* pager = Ui::named(w->contentItem(), "overviewPager");
    ASSERT_TRUE(pager && pager->isVisible());
    Ui::key(w, true, Qt::Key_Escape, Qt::NoModifier);
    Ui::key(w, false, Qt::Key_Escape, Qt::NoModifier);
    EXPECT_FALSE(ui.desktop->overviewOpen());
    // Back to tiles: the tile workspace returns untouched.
    ASSERT_TRUE(ui.shell.invoke("view.mode.tiles"));
    spin(200);
    QQuickWindow* again = ui.windows->windowForDisplay(0);
    EXPECT_GE(Ui::visibleCount(again->contentItem(), "Tile_QMLTYPE"), 1);
    EXPECT_EQ(Ui::visibleCount(again->contentItem(), "WindowFrame_QMLTYPE"), 0);
}

// ---------------- ADR 0011: agentless endpoints as RemoteWM virtual desktops ----------------

TEST(DesktopAgentless, AnAgentlessEndpointIsItsOwnVirtualDesktopFillingTheWorkArea) {
    Rig r(topology({kFullHd}), false);
    r.backend.add("win11", 3, "windows");
    r.backend.eps.back().seamlessSource = "";
    r.backend.eps.back().protocol = "RDP";
    r.backend.eps.back().remote = QSize(2560, 1440);
    r.backend.publish();
    r.enter();
    const QString ep = FakeBackend::endpointId("win11");
    const QVariantList ds = r.desktop->desktops();
    ASSERT_EQ(ds.size(), 2);  // "Desktop 1" + the endpoint's desktop
    const QVariantMap rd = ds[1].toMap();
    EXPECT_TRUE(rd.value("remote").toBool());
    EXPECT_EQ(rd.value("name").toString(), "win11");
    EXPECT_EQ(rd.value("endpointId").toString(), ep);
    EXPECT_EQ(rd.value("windowId").toString(), "rd:" + ep);
    EXPECT_TRUE(rd.value("online").toBool());
    EXPECT_FALSE(ds[0].toMap().value("remote").toBool());
    // Its window: the whole session surface, undecorated, filling the work area on that desktop.
    const QVariantMap w = r.row("rd:" + ep);
    ASSERT_FALSE(w.isEmpty());
    EXPECT_TRUE(w.value("fill").toBool());
    EXPECT_TRUE(w.value("remoteDesktop").toBool());
    EXPECT_FALSE(w.value("decorated").toBool());
    EXPECT_EQ(w.value("desktop").toInt(), 1);
    EXPECT_EQ(r.frame("rd:" + ep), QRect(0, 0, 1920, 1080 - kBar));
    EXPECT_EQ(w.value("sourceW").toInt(), 2560);
    EXPECT_FALSE(w.value("ownSurface").toBool());
    // The backend's model carries the row too (input and focus take the one window path), as desktop input.
    const QVariantMap backendRow = r.backend.remoteWindows()->byId("rd:" + ep);
    EXPECT_EQ(backendRow.value("windowId").toULongLong(), 0u);
    EXPECT_EQ(backendRow.value("sessionId").toString(), FakeBackend::sessionIdFor("win11"));
    // Going to the machine switches to its desktop and focuses its screen.
    EXPECT_TRUE(r.desktop->goToEndpoint(ep));
    EXPECT_EQ(r.desktop->currentDesktop(), 1);
    EXPECT_EQ(r.desktop->activeWindowId(), "rd:" + ep);
    // Dynamic resolution follows the work area (here: the task bar grows).
    r.backend.log.clear();
    r.desktop->setSetting("taskbarHeight", 60);
    EXPECT_EQ(r.backend.only("resize:"), QStringList{"resize:win11:1920x1020"});
    // The machine list knows it as a remote desktop.
    bool listed = false;
    for (const QVariant& h : r.desktop->hosts())
        if (h.toMap().value("endpointId").toString() == ep) {
            listed = true;
            EXPECT_TRUE(h.toMap().value("remoteDesktop").toBool());
            EXPECT_EQ(h.toMap().value("desktopIndex").toInt(), 1);
        }
    EXPECT_TRUE(listed);
    // Seamless hosts (forge, mac) get no desktop by default.
    EXPECT_TRUE(r.row("rd:" + FakeBackend::endpointId("forge")).isEmpty());
}

TEST(DesktopAgentless, OfflineKeepsTheSlotWindowsAreRefusedAndTheViewIsPersisted) {
    Rig r(topology({kFullHd}), false);
    r.backend.add("win11", 3, "windows");
    r.backend.eps.back().seamlessSource = "";
    r.backend.publish();
    r.enter();
    const QString ep = FakeBackend::endpointId("win11");
    r.desktop->addDesktop();  // a local desktop after the remote one
    ASSERT_EQ(r.desktop->desktops().size(), 3);
    // Offline: same slot, shown offline.
    r.backend.eps.back().hasSession = false;
    r.backend.eps.back().live = false;
    r.backend.publish();
    r.sync();
    ASSERT_EQ(r.desktop->desktops().size(), 3);
    EXPECT_TRUE(r.desktop->desktops()[1].toMap().value("remote").toBool());
    EXPECT_FALSE(r.desktop->desktops()[1].toMap().value("online").toBool());
    EXPECT_FALSE(r.row("rd:" + ep).value("online").toBool());
    // A local window cannot be moved onto it; the user is told why.
    r.backend.addWindow("konsole", "forge", 11, QRect(0, 0, 640, 400));
    r.sync();
    const QString konsole = "konsole";
    Spy toast(static_cast<ShellBackend*>(&r.backend), &ShellBackend::notification);
    r.desktop->moveWindowToDesktop(konsole, 1);
    EXPECT_NE(r.row(konsole).value("desktop").toInt(), 1);
    ASSERT_EQ(toast.count(), 1);
    // Show as window: the endpoint desktop goes away, the screen becomes a framed window on a local desktop.
    r.desktop->windowAction("rd:" + ep, "endpointView", "window");
    EXPECT_EQ(r.desktop->desktops().size(), 2);
    EXPECT_FALSE(r.row("rd:" + ep).value("fill").toBool());
    EXPECT_TRUE(r.row("rd:" + ep).value("decorated").toBool());
    r.desktop->flushPersistence();
    const QVariantMap doc = r.backend.desktopStates.value(r.desktop->topologyFingerprint());
    EXPECT_EQ(doc.value("endpointViews").toMap().value(ep).toString(), "window");
    // Back to a desktop (appended at the end), and the choice survives leaving / re-entering the mode.
    r.desktop->windowAction("rd:" + ep, "endpointView", "desktop");
    r.desktop->flushPersistence();
    r.shell.setMode("tiles");
    r.shell.setMode("desktop");
    r.sync();
    bool found = false;
    for (const QVariant& d : r.desktop->desktops())
        found = found || d.toMap().value("endpointId").toString() == ep;
    EXPECT_TRUE(found);
    EXPECT_TRUE(r.row("rd:" + ep).value("fill").toBool());
}

// ADR 0014: a tier-1 host whose stream shows its lock / sign-in screen brings its desktop up even when the user hid it;
// back at the user's desktop the hidden view applies again.
TEST(DesktopAgentless, LockedHostShowsItsDesktopUntilUnlocked) {
    Rig r;
    const QString forge = FakeBackend::endpointId("forge");
    r.backend.addWindow("konsole", "forge", 11, QRect(0, 0, 640, 400));
    r.backend.ep("forge")->displayTransport = "remotewm_stream";
    r.backend.ep("forge")->consoleState = "user";
    r.backend.publish();
    r.sync();
    EXPECT_EQ(r.desktop->endpointView(forge), "off");
    EXPECT_EQ(r.desktop->desktops().size(), 1);
    for (const char* state : {"logon", "locked", "secure_desktop", "withheld"}) {
        r.backend.ep("forge")->consoleState = state;
        r.backend.publish();
        r.sync();
        EXPECT_EQ(r.desktop->endpointView(forge), "desktop") << state;
        EXPECT_EQ(r.desktop->desktops().size(), 2) << state;
    }
    r.backend.ep("forge")->consoleState = "user";
    r.backend.publish();
    r.sync();
    EXPECT_EQ(r.desktop->endpointView(forge), "off");
    EXPECT_EQ(r.desktop->desktops().size(), 1);
    // Not through the stream (RDP / VNC / agent only): the remote lock is that transport's business.
    r.backend.ep("forge")->displayTransport = "agent_only";
    r.backend.ep("forge")->consoleState = "locked";
    r.backend.publish();
    r.sync();
    EXPECT_EQ(r.desktop->endpointView(forge), "off");
}

TEST(DesktopAgentless, ASeamlessHostsFullDesktopIsOptIn) {
    Rig r;
    const QString forge = FakeBackend::endpointId("forge");
    r.backend.addWindow("konsole", "forge", 11, QRect(0, 0, 640, 400));
    r.sync();
    const QString konsole = "konsole";
    EXPECT_EQ(r.desktop->desktops().size(), 1);
    EXPECT_EQ(r.desktop->endpointView(forge), "off");
    bool offered = false;
    for (const QVariant& m : r.desktop->windowMenu(konsole))
        offered = offered || m.toMap().value("action").toString() == "endpointDesktop";
    EXPECT_TRUE(offered);
    r.desktop->windowAction(konsole, "endpointDesktop", forge);
    EXPECT_EQ(r.desktop->endpointView(forge), "desktop");
    ASSERT_EQ(r.desktop->desktops().size(), 2);
    EXPECT_EQ(r.desktop->desktops()[1].toMap().value("endpointId").toString(), forge);
    // Closing the remote desktop hides it (the session stays).
    r.desktop->close("rd:" + forge);
    EXPECT_EQ(r.desktop->endpointView(forge), "off");
    EXPECT_EQ(r.desktop->desktops().size(), 1);
    EXPECT_TRUE(r.backend.only("window:rd:" + forge + ":close").isEmpty());  // never sent to the endpoint
}
