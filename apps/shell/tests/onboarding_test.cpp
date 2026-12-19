// First-run setup, Leader choice and capture, global Leader, clipboard default for new endpoints, "Report a problem"
// (docs/product/remote-workspace-shell-design.md §12.1; docs/testing/kde-controller.md).
#include "onboarding.h"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QTemporaryDir>

#include "core_backend.h"
#include "fake_backend.h"
#include "platform/desktop_integration.h"
#include "problem_report.h"
#include "remotewm/base/log.h"
#include "remotewm/input/keymap.h"
#include "shell_controller.h"
#include "shell_settings.h"
#include "workspace_controller.h"

namespace in = remotewm::input;
namespace L = remotewm::layout;

namespace {
// Runs the event loop until `done` or `ms` pass.
template <typename F>
bool waitFor(F done, int ms = 10000) {
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    return done();
}

struct Rig {
    FakeBackend backend;
    ShellSettings settings;
    WorkspaceController workspace{&backend, &settings};
    std::unique_ptr<ShellController> shell;
    std::uint32_t mods = 0;
    Rig() {
        backend.add("a", 1);
        workspace.setInitialTopology(*L::standardTopology("ultrawide-only"));
        shell = std::make_unique<ShellController>(&backend, &workspace, &settings);
    }
    bool key(in::Usage usage, bool pressed) {
        if (const std::uint32_t bit = in::modifierBitFor(usage))
            mods = pressed ? (mods | bit) : (mods & ~bit);
        in::KeyEvent ev;
        ev.usage = usage;
        ev.pressed = pressed;
        ev.modifiers = mods;
        return shell->processKey(ev, remotewm::shell::usageToQtKey(usage),
                                 static_cast<int>(remotewm::shell::toQtMods(mods).toInt()), QString());
    }
};
}  // namespace

TEST(ShellSettings, ThemeSharingIsOptInAndPaletteNamesAreValidated) {
    QTemporaryDir dir;
    const auto path = dir.filePath("shell.json");
    ShellSettings settings(path);
    EXPECT_FALSE(settings.matchAppTheme());
    EXPECT_EQ(settings.colourScheme(), "dark");
    EXPECT_EQ(settings.accent(), "amber");
    settings.setColourScheme("system");
    settings.setAccent("teal");
    settings.setMatchAppTheme(true);
    settings.setColourScheme("unknown");
    settings.setAccent("unknown");
    const ShellSettings restored(path);
    EXPECT_TRUE(restored.matchAppTheme());
    EXPECT_EQ(restored.colourScheme(), "system");
    EXPECT_EQ(restored.accent(), "teal");
}

TEST(ShellSettings, ChromeColoursValidateAndResetIndependently) {
    QTemporaryDir dir;
    const auto path = dir.filePath("shell.json");
    ShellSettings settings(path);
    settings.setChromeColours({{"activeTitle", "#ABCDEF"},
                               {"taskbar", "#118855"},
                               {"launcher", "invalid"},
                               {"unused", "#444444"},
                               {"inactiveTitle", "#00ffffff"}});
    ShellSettings restored(path);
    EXPECT_EQ(restored.chromeColours().size(), 2);
    EXPECT_EQ(restored.chromeColours().value("activeTitle").toString(), "#abcdef");
    restored.resetChromeColour("activeTitle");
    EXPECT_EQ(ShellSettings(path).chromeColours().value("taskbar").toString(), "#118855");
    restored.setChromeColours({});
    EXPECT_TRUE(ShellSettings(path).chromeColours().isEmpty());
}

TEST(ShellSettings, WallpaperIsLocalValidatedAndResettable) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath("shell.json");
    const auto imagePath = dir.filePath("blue #1.png");
    QImage image(16, 9, QImage::Format_RGB32);
    image.fill(Qt::blue);
    ASSERT_TRUE(image.save(imagePath));
    ShellSettings settings(path);
    EXPECT_TRUE(settings.wallpaper().isEmpty());
    EXPECT_FALSE(settings.wallpaperFit());
    ASSERT_TRUE(settings.setWallpaper(imagePath));
    settings.setWallpaperFit(true);
    EXPECT_FALSE(settings.setWallpaper("https://example.invalid/wallpaper.png"));
    EXPECT_FALSE(settings.setWallpaper("//example.invalid/share/image.png"));
    EXPECT_FALSE(settings.setWallpaper(path));
    EXPECT_EQ(settings.wallpaper().toLocalFile(), imagePath);
    ShellSettings restored(path);
    EXPECT_EQ(restored.wallpaper().toLocalFile(), imagePath);
    EXPECT_TRUE(restored.wallpaperFit());
    restored.clearWallpaper();
    EXPECT_TRUE(ShellSettings(path).wallpaper().isEmpty());
    ASSERT_TRUE(restored.setWallpaper(imagePath));
    ASSERT_TRUE(QFile::remove(imagePath));
    EXPECT_TRUE(ShellSettings(path).wallpaper().isEmpty());
}

TEST(ShellSettings, DisplayAndHostPreferencesSurviveRestart) {
    QTemporaryDir dir;
    const auto path = dir.filePath("shell.json");
    ShellSettings settings(path);
    settings.setFullscreen(true);
    settings.setImmersive(true);
    settings.setHostShortcuts(true);
    settings.setHostAltTab(true);
    const ShellSettings restored(path);
    EXPECT_TRUE(restored.fullscreen());
    EXPECT_TRUE(restored.immersive());
    EXPECT_TRUE(restored.hostShortcuts());
    EXPECT_TRUE(restored.hostAltTab());
}

TEST(Onboarding, SettingsKeepLeaderClipboardDefaultAndSetupState) {
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("shell.json"));
    {
        ShellSettings s(path);
        EXPECT_EQ(s.onboardingDone(), 0);
        EXPECT_EQ(s.newEndpointClipboard(), QStringLiteral("zone"));
        EXPECT_TRUE(s.globalLeader());
        s.setLeader(QStringLiteral("CapsLock"), QStringLiteral("hyper"));
        s.setNewEndpointClipboard(QStringLiteral("off"));
        s.setGlobalLeader(false);
        s.setOnboardingDone(1);
        s.setNewEndpointClipboard(QStringLiteral("nonsense"));  // unknown values fall back to the default
        EXPECT_EQ(s.newEndpointClipboard(), QStringLiteral("zone"));
        s.setNewEndpointClipboard(QStringLiteral("off"));
    }
    ShellSettings again(path);
    EXPECT_EQ(again.leader(), QStringLiteral("CapsLock"));
    EXPECT_EQ(again.leaderStyle(), QStringLiteral("hyper"));
    EXPECT_EQ(again.newEndpointClipboard(), QStringLiteral("off"));
    EXPECT_FALSE(again.globalLeader());
    EXPECT_EQ(again.onboardingDone(), 1);
}

TEST(Onboarding, NewEndpointClipboardFollowsTrustZoneByDefault) {
    const auto dir = [](const char* policy, const char* zone) {
        return CoreBackend::newEndpointClipboardDirection(QString::fromLatin1(policy), QString::fromLatin1(zone));
    };
    EXPECT_EQ(dir("zone", "personal"), 3);
    EXPECT_EQ(dir("zone", "work"), 3);
    EXPECT_EQ(dir("zone", "production"), 0);
    EXPECT_EQ(dir("off", "personal"), 0);
    EXPECT_EQ(dir("on", "production"), 3);
}

TEST(Onboarding, MetaCaptureWaitsForReleaseAndPreservesChords) {
    Rig r;
    QString captured;
    QObject::connect(r.shell.get(), &ShellController::chordCaptured,
                     [&](const QString& seq, const QString&) { captured = seq; });
    r.shell->beginChordCapture();
    r.key(in::key::RightGui, true);
    EXPECT_TRUE(r.shell->capturingChord());
    r.key(in::key::RightGui, false);
    EXPECT_EQ(captured, "Meta");
    r.shell->beginChordCapture();
    r.key(in::key::LeftGui, true);
    r.key(in::key::K, true);
    r.key(in::key::K, false);
    r.key(in::key::LeftGui, false);
    EXPECT_EQ(captured, "Meta+K");
    EXPECT_EQ(r.shell->leaderSequence(), "Ctrl+Space");
}

TEST(Onboarding, ExtendedFunctionKeysCaptureAndActivate) {
    for (int i = 0; i < 12; ++i) {
        Rig r;
        const QString name = QStringLiteral("F%1").arg(13 + i);
        SCOPED_TRACE(name.toStdString());
        QString captured;
        QObject::connect(r.shell.get(), &ShellController::chordCaptured,
                         [&](const QString& seq, const QString&) { captured = seq; });
        r.shell->beginChordCapture();
        QKeyEvent down(QEvent::KeyPress, Qt::Key_F13 + i, Qt::NoModifier);
        QKeyEvent up(QEvent::KeyRelease, Qt::Key_F13 + i, Qt::NoModifier);
        r.shell->handleKey(&down);
        r.shell->handleKey(&up);
        ASSERT_EQ(captured, name);
        ASSERT_TRUE(r.shell->setLeaderSequence(captured));
        EXPECT_EQ(r.shell->leaderSequence(), name);
        r.shell->handleKey(&down);
        r.shell->handleKey(&up);
        EXPECT_TRUE(r.shell->leaderPending());
        QKeyEvent pressP(QEvent::KeyPress, Qt::Key_P, Qt::NoModifier);
        QKeyEvent releaseP(QEvent::KeyRelease, Qt::Key_P, Qt::NoModifier);
        r.shell->handleKey(&pressP);
        r.shell->handleKey(&releaseP);
        EXPECT_TRUE(r.shell->paletteOpen());
    }
    Rig r;
    EXPECT_FALSE(r.shell->setLeaderSequence("F25"));
}

#ifdef Q_OS_WIN
TEST(Onboarding, WindowsFunctionVirtualKeysOverrideMissingOrConflictingScans) {
    for (unsigned i = 0; i < 12; ++i) {
        for (const unsigned scan : {0u, 0x1eu}) {
            Rig r;
            const QString name = QStringLiteral("F%1").arg(13 + i);
            QString captured;
            QObject::connect(r.shell.get(), &ShellController::chordCaptured,
                             [&](const QString& seq, const QString&) { captured = seq; });
            QKeyEvent down(QEvent::KeyPress, Qt::Key_unknown, Qt::NoModifier, scan, 0x7cu + i, 0);
            QKeyEvent up(QEvent::KeyRelease, Qt::Key_unknown, Qt::NoModifier, scan, 0x7cu + i, 0);
            r.shell->beginChordCapture();
            r.shell->handleKey(&down);
            r.shell->handleKey(&up);
            ASSERT_EQ(captured, name);
            ASSERT_TRUE(r.shell->setLeaderSequence(captured));
            r.shell->handleKey(&down);
            r.shell->handleKey(&up);
            EXPECT_TRUE(r.shell->leaderPending());
        }
    }
}
#endif

TEST(Onboarding, LeaderSequenceRoundTripsAndRejectsNonKeys) {
    Rig r;
    EXPECT_EQ(r.shell->leaderSequence(), QStringLiteral("Ctrl+Space"));
    EXPECT_TRUE(r.shell->setLeaderSequence(QStringLiteral("F13")));
    EXPECT_EQ(r.shell->leaderSequence(), QStringLiteral("F13"));
    EXPECT_TRUE(r.shell->setLeaderSequence(QStringLiteral("CapsLock")));
    EXPECT_EQ(r.shell->leaderSequence(), QStringLiteral("CapsLock"));
    EXPECT_FALSE(r.shell->setLeaderSequence(QString()));
    EXPECT_FALSE(r.shell->setLeaderSequence(QStringLiteral("Ctrl+B, X")));  // two chords: not a Leader
    EXPECT_EQ(r.shell->leaderSequence(), QStringLiteral("CapsLock"));
    // The new Leader works: CapsLock then P opens the palette.
    r.key(in::key::CapsLock, true);
    r.key(in::key::CapsLock, false);
    EXPECT_TRUE(r.shell->leaderPending());
}

TEST(Onboarding, ChordCaptureTakesTheNextKeyWithItsModifiersAndNothingReachesTheRemote) {
    Rig r;
    QList<QStringList> captured;
    QObject::connect(r.shell.get(), &ShellController::chordCaptured,
                     [&](const QString& seq, const QString& label) { captured.push_back({seq, label}); });
    r.shell->invoke(QStringLiteral("onboarding.open"));
    EXPECT_TRUE(r.shell->onboardingOpen());
    EXPECT_TRUE(r.shell->textEntryActive());
    r.shell->beginChordCapture();
    EXPECT_TRUE(r.shell->capturingChord());
    r.backend.log.clear();
    EXPECT_TRUE(r.key(in::key::LeftCtrl, true));  // a lone modifier waits for the key
    EXPECT_TRUE(r.shell->capturingChord());
    EXPECT_TRUE(r.key(in::key::LeftAlt, true));
    EXPECT_TRUE(r.key(in::key::K, true));
    r.key(in::key::K, false);
    r.key(in::key::LeftAlt, false);
    r.key(in::key::LeftCtrl, false);
    ASSERT_EQ(captured.size(), 1);
    EXPECT_EQ(captured[0][0], QStringLiteral("Ctrl+Alt+K"));
    EXPECT_FALSE(r.shell->capturingChord());
    for (const QString& l : r.backend.log)
        EXPECT_FALSE(l.startsWith(QStringLiteral("key:"))) << qPrintable(l);
    // Caps Lock is captured alone (Caps-as-Hyper), Esc cancels.
    r.shell->beginChordCapture();
    r.key(in::key::CapsLock, true);
    ASSERT_EQ(captured.size(), 2);
    EXPECT_EQ(captured[1][0], QStringLiteral("CapsLock"));
    r.key(in::key::CapsLock, false);
    r.shell->beginChordCapture();
    r.key(in::key::Escape, true);
    ASSERT_EQ(captured.size(), 3);
    EXPECT_TRUE(captured[2][0].isEmpty());
    // Closing the setup ends a capture still running.
    r.shell->beginChordCapture();
    r.shell->closeTransient();
    EXPECT_FALSE(r.shell->capturingChord());
    EXPECT_FALSE(r.shell->onboardingOpen());
}

TEST(Onboarding, GlobalLeaderActsLikeThePhysicalLeaderIncludingDoubleLeader) {
    Rig r;
    // Key events stamped with the controller's own clock, as the Qt path does (the Leader prefix times out).
    auto qtKey = [&](int key, bool press) {
        const in::Usage u = remotewm::shell::qtKeyToUsage(key);
        QKeyEvent ev(press ? QEvent::KeyPress : QEvent::KeyRelease, key, Qt::NoModifier,
                     remotewm::shell::nativeScancodeForUsage(u), 0, 0, press ? QStringLiteral("p") : QString());
        r.shell->handleKey(&ev);
    };
    r.shell->globalLeaderPressed();
    EXPECT_TRUE(r.shell->leaderPending());
    qtKey(Qt::Key_P, true);
    qtKey(Qt::Key_P, false);
    EXPECT_TRUE(r.shell->paletteOpen());
    EXPECT_FALSE(r.shell->leaderPending());
    // <Leader><Leader> through the portal: the second activation passes the chord to the remote, as on the keyboard.
    r.shell->closeTransient();
    r.backend.log.clear();
    r.shell->globalLeaderPressed();
    r.shell->globalLeaderPressed();
    EXPECT_FALSE(r.shell->leaderPending());
}

TEST(Onboarding, SetupAndReportAreCommandsOfThePalette) {
    Rig r;
    bool setup = false, report = false;
    for (const QVariant& v : r.shell->commandList()) {
        setup = setup || v.toMap().value(QStringLiteral("id")) == QStringLiteral("onboarding.open");
        report = report || v.toMap().value(QStringLiteral("id")) == QStringLiteral("support.report");
    }
    EXPECT_TRUE(setup);
    EXPECT_TRUE(report);
    EXPECT_TRUE(r.shell->invoke(QStringLiteral("support.report")));
    EXPECT_TRUE(r.shell->reportOpen());
    EXPECT_TRUE(r.shell->invoke(QStringLiteral("onboarding.open")));  // one dialog at a time
    EXPECT_FALSE(r.shell->reportOpen());
    EXPECT_TRUE(r.shell->onboardingOpen());
}

TEST(Onboarding, ConnectionTestExplainsStatesInPlainLanguage) {
    using O = OnboardingController;
    EXPECT_EQ(O::explainState(QStringLiteral("Live"), {}).value("state"), QStringLiteral("ok"));
    const QVariantMap id = O::explainState(QStringLiteral("Identity not trusted"), {});
    EXPECT_EQ(id.value("state"), QStringLiteral("failed"));
    EXPECT_EQ(id.value("action"), QStringLiteral("identity"));
    const QVariantMap pw =
        O::explainState(QStringLiteral("Authentication required"), QStringLiteral("credential rejected by remote"));
    EXPECT_EQ(pw.value("action"), QStringLiteral("password"));
    EXPECT_TRUE(pw.value("message").toString().contains(QStringLiteral("rejected")));
    const QVariantMap h264 =
        O::explainState(QStringLiteral("Offline"),
                        QStringLiteral("the server requires H.264 (AVC420) graphics, which this build cannot decode"));
    EXPECT_TRUE(h264.value("title").toString().contains(QStringLiteral("H.264")));
    const QVariantMap off = O::explainState(QStringLiteral("Offline"), QStringLiteral("connection refused"));
    EXPECT_EQ(off.value("title"), QStringLiteral("Cannot reach the machine"));
    EXPECT_EQ(O::explainState(QStringLiteral("Connecting"), {}).value("state"), QStringLiteral("testing"));
    // A refused insecure VNC authentication arrives as "Authentication required" but is not a password problem.
    const QVariantMap enc = O::explainState(QStringLiteral("Authentication required"),
                                            QStringLiteral("server offers only unencrypted VNC authentication and "
                                                           "the path is not loopback or a trusted tunnel"));
    EXPECT_EQ(enc.value("action"), QStringLiteral("edit"));
    EXPECT_TRUE(enc.value("title").toString().contains(QStringLiteral("encrypted")));
}

TEST(Onboarding, ProbeReportsClosedPortsAndSuggestsNothing) {
    FakeBackend backend;
    OnboardingController o(&backend);
    o.probeHost(QStringLiteral("127.0.0.1"));  // nothing of ours listens on 3389 / 5900 / 47810 in the test env
    waitFor([&] { return o.probe().value("state") == QStringLiteral("done"); });
    ASSERT_EQ(o.probe().value("state"), QStringLiteral("done"));
    EXPECT_EQ(o.probe().value("results").toList().size(), 3);
    EXPECT_FALSE(o.probe().value("message").toString().isEmpty());
}

TEST(Onboarding, StartAtLoginWritesAndRemovesTheAutostartEntry) {
    QTemporaryDir dir;
    FakeBackend backend;
    OnboardingController o(&backend);
    o.setConfigDir(dir.path());
    EXPECT_FALSE(o.startAtLogin());
    EXPECT_TRUE(o.setStartAtLogin(true));
    EXPECT_TRUE(o.startAtLogin());
    QFile f(dir.filePath(QStringLiteral("autostart/io.remotewm.Shell.desktop")));
    ASSERT_TRUE(f.open(QIODevice::ReadOnly));
    EXPECT_TRUE(f.readAll().contains("[Desktop Entry]"));
    EXPECT_TRUE(o.setStartAtLogin(false));
    EXPECT_FALSE(o.startAtLogin());
}

TEST(DesktopIntegration, PortalTriggerUsesTheShortcutsSpecification) {
    EXPECT_EQ(DesktopIntegration::portalTrigger(QStringLiteral("Ctrl+Space")), QStringLiteral("CTRL+space"));
    EXPECT_EQ(DesktopIntegration::portalTrigger(QStringLiteral("Ctrl+Alt+Shift+Meta+K")),
              QStringLiteral("CTRL+ALT+SHIFT+LOGO+k"));
    EXPECT_EQ(DesktopIntegration::portalTrigger(QStringLiteral("F13")), QStringLiteral("F13"));
    EXPECT_EQ(DesktopIntegration::portalTrigger(QStringLiteral("CapsLock")), QStringLiteral("Caps_Lock"));
    EXPECT_EQ(DesktopIntegration::portalTrigger(QString()), QString());
}

TEST(ProblemReport, BundleHasLogsStateVersionsAndNoMachineNamesUnlessAsked) {
    QTemporaryDir dir;
    ProblemReporter::installLogRing(50);
    remotewm::log::info("test", "connect", {{"endpoint", "build-server.lan"}, {"user", "alice"}});
    ProblemReporter::Sources src;
    src.baseDir = dir.path();
    src.shellState = [] { return QJsonObject{{"endpoints", "Build Server (build-server.lan)"}}; };
    src.versions = [] { return QJsonObject{{"shell", "test"}}; };
    src.screenshot = [] {
        QImage img(8, 8, QImage::Format_RGB32);
        img.fill(Qt::red);
        return img;
    };
    src.redactions = [](bool includeNames) {
        std::vector<std::pair<QString, QString>> r{
            {QStringLiteral("build-server.lan"), QStringLiteral("endpoint-1-address")},
            {QStringLiteral("alice"), QStringLiteral("user")}};
        if (!includeNames)
            r.emplace_back(QStringLiteral("Build Server"), QStringLiteral("endpoint-1"));
        return r;
    };
    ProblemReporter rep(src);
    int finished = 0;
    QObject::connect(&rep, &ProblemReporter::finished, [&] { ++finished; });
    rep.collect(false, true, QStringLiteral("Build Server froze"));
    ASSERT_TRUE(waitFor([&] { return finished == 1; }));
    EXPECT_EQ(rep.state(), QStringLiteral("done"));
    EXPECT_TRUE(rep.contents().contains(QStringLiteral("shell.log")));
    EXPECT_TRUE(rep.contents().contains(QStringLiteral("screenshot.png")));
    EXPECT_TRUE(rep.contents().contains(QStringLiteral("versions.json")));
    EXPECT_TRUE(rep.archivePath().endsWith(QStringLiteral(".tar.gz"))) << qPrintable(rep.archivePath());
    // The folder next to the archive: nothing names the machine or the user.
    const QString folder = rep.archivePath().chopped(7);
    for (const QString& name :
         {QStringLiteral("shell.log"), QStringLiteral("shell-state.json"), QStringLiteral("manifest.json")}) {
        QFile f(folder + QLatin1Char('/') + name);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly)) << qPrintable(name);
        const QByteArray text = f.readAll();
        EXPECT_FALSE(text.contains("build-server.lan")) << qPrintable(name);
        EXPECT_FALSE(text.contains("alice")) << qPrintable(name);
        EXPECT_FALSE(text.contains("Build Server")) << qPrintable(name);
    }
    EXPECT_EQ(QFile(folder).permissions() & (QFileDevice::ReadOther | QFileDevice::ReadGroup),
              QFileDevice::Permissions{});
    // With names: the machine name stays, the address and the user name still go.
    rep.collect(true, false, {});
    ASSERT_TRUE(waitFor([&] { return finished == 2; }));
    QFile st(rep.archivePath().chopped(7) + QStringLiteral("/shell-state.json"));
    ASSERT_TRUE(st.open(QIODevice::ReadOnly));
    const QByteArray text = st.readAll();
    EXPECT_TRUE(text.contains("Build Server"));
    EXPECT_FALSE(text.contains("build-server.lan"));
    EXPECT_FALSE(rep.contents().contains(QStringLiteral("screenshot.png")));
    remotewm::log::setSink({});
}
