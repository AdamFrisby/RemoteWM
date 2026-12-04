// rws-shell: Qt Quick workspace UI. `--demo` runs against DemoBackend; `--screenshot` renders headlessly.
#include <QCommandLineParser>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMouseEvent>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include <QTimer>
#include <cstdio>
#include <memory>

#include "core_backend.h"
#include "demo_backend.h"
#include "qt_input.h"
#include "rws/base/log.h"
#include "rws/input/keymap.h"
#include "rws/layout/json.h"
#include "rws/render/frame_source_registry.h"
#include "rws/render/remote_surface_item.h"
#include "rws/render/shm_frame_source.h"
#include "shell_controller.h"
#include "shell_settings.h"
#include "window_manager.h"
#include "workspace_controller.h"

namespace {

namespace in = rws::input;

// Synthetic key events carry the same native scancode a Linux platform plugin would deliver, so scripts take the
// production path (scancode -> HID usage -> InputRouter).
void sendKey(QWindow* w, bool press, int key, Qt::KeyboardModifiers mods, const QString& text = {}) {
    const in::Usage usage = rws::shell::qtKeyToUsage(key);
    const quint32 scancode = in::usageToQtNativeScancodeLinux(usage).value_or(0);
    QKeyEvent ev(press ? QEvent::KeyPress : QEvent::KeyRelease, key, mods, scancode, 0, 0, press ? text : QString());
    QCoreApplication::sendEvent(w, &ev);
}

// Press the chord the way a keyboard does: modifiers down, key down/up, modifiers up.
void sendChord(QWindow* w, const QKeyCombination& kc, bool press = true, bool release = true) {
    static const std::pair<Qt::KeyboardModifier, int> order[] = {{Qt::ControlModifier, Qt::Key_Control},
                                                                 {Qt::AltModifier, Qt::Key_Alt},
                                                                 {Qt::ShiftModifier, Qt::Key_Shift},
                                                                 {Qt::MetaModifier, Qt::Key_Meta}};
    const Qt::KeyboardModifiers mods = kc.keyboardModifiers();
    Qt::KeyboardModifiers held;
    if (press) {
        for (const auto& [mod, key] : order)
            if (mods & mod) {
                sendKey(w, true, key, held);
                held |= mod;
            }
        QString text;
        const in::Usage usage = rws::shell::qtKeyToUsage(kc.key());
        if (!(mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)))
            if (const char32_t c = in::usLayoutChar(usage, mods & Qt::ShiftModifier))
                text = QString::fromUcs4(&c, 1);
        sendKey(w, true, kc.key(), mods, text);
    }
    if (release) {
        held = mods;
        sendKey(w, false, kc.key(), mods);
        for (auto it = std::rbegin(order); it != std::rend(order); ++it)
            if (mods & it->first) {
                held &= ~it->first;
                sendKey(w, false, it->second, held);
            }
    }
}

QJsonObject stateJson(ShellBackend& backend, WorkspaceController& workspace, ShellController& shell,
                      WindowManager& windows) {
    QJsonArray tiles, displays;
    for (const QVariantMap& t : workspace.tiles()->rows())
        tiles.push_back(
            QJsonObject{{"endpoint", backend.endpoint(t.value("endpointId").toString()).value("name").toString()},
                        {"display", t.value("displayIndex").toInt()},
                        {"x", t.value("x").toDouble()},
                        {"y", t.value("y").toDouble()},
                        {"w", t.value("w").toDouble()},
                        {"h", t.value("h").toDouble()},
                        {"visible", t.value("visible").toBool()},
                        {"compact", t.value("compact").toBool()},
                        {"overviewOnly", t.value("overviewOnly").toBool()},
                        {"focused", t.value("id").toString() == workspace.focusedTileId()},
                        {"reason", t.value("reason").toString()},
                        {"fit", t.value("fitMode").toString()}});
    for (const QVariantMap& d : workspace.displays()->rows())
        displays.push_back(QJsonObject{{"name", d.value("name").toString()},
                                       {"alias", d.value("alias").toString()},
                                       {"x", d.value("x").toDouble()},
                                       {"y", d.value("y").toDouble()},
                                       {"w", d.value("width").toDouble()},
                                       {"h", d.value("height").toDouble()},
                                       {"scale", d.value("scale").toDouble()}});
    return QJsonObject{{"inputOwner", shell.inputOwner()},
                       {"pointerCaptured", shell.pointerCaptured()},
                       {"pointerRelative", shell.pointerRelative()},
                       {"platform", QJsonArray::fromStringList(shell.inputDisclosure())},
                       {"target", backend.endpoint(shell.targetEndpointId()).value("name").toString()},
                       {"leaderPending", shell.leaderPending()},
                       {"view", shell.view()},
                       {"topology", workspace.topologyName()},
                       {"topologyState", workspace.topologyState()},
                       {"remapped", workspace.remapped()},
                       {"workspace", workspace.activeWorkspace().value("name").toString()},
                       {"windows", static_cast<int>(windows.displayWindows().size())},
                       {"remoteResizeRequests", workspace.remoteResizeRequests()},
                       {"displays", displays},
                       {"tiles", tiles}};
}

std::optional<rws::layout::Topology> loadTopology(const QString& spec, QString* error) {
    if (auto t = rws::layout::standardTopology(spec.toStdString()))
        return *t;
    QFile f(spec);
    if (!f.open(QIODevice::ReadOnly) || f.size() > 1024 * 1024) {
        *error = QStringLiteral("'%1' is neither a standard topology (%2) nor a readable JSON file").arg(spec, [] {
            QStringList names;
            for (const std::string& n : rws::layout::standardTopologyNames())
                names << QString::fromStdString(n);
            return names.join(QStringLiteral(", "));
        }());
        return std::nullopt;
    }
    auto t = rws::layout::topologyFromJson(f.readAll().toStdString());
    if (!t || t->displays.empty()) {
        *error = QStringLiteral("cannot parse topology JSON: ") +
                 (t ? QStringLiteral("no displays") : QString::fromStdString(t.error().message));
        return std::nullopt;
    }
    return *t;
}

// Script grammar (';'-separated): see --help.
class ScriptRunner : public QObject {
public:
    ScriptRunner(QStringList steps, ShellBackend* backend, WorkspaceController* workspace, ShellController* shell,
                 WindowManager* windows, std::function<void()> done)
        : m_steps(std::move(steps)),
          m_backend(backend),
          m_workspace(workspace),
          m_shell(shell),
          m_windows(windows),
          m_done(std::move(done)) {}
    void next() {
        if (m_steps.isEmpty()) {
            m_done();
            return;
        }
        const QString step = m_steps.takeFirst().trimmed();
        const QString verb = step.section(QLatin1Char(' '), 0, 0).toLower();
        const QString rest = step.section(QLatin1Char(' '), 1).trimmed();
        int delay = 60;
        QWindow* window = target();
        auto parseKey = [&](QKeyCombination* out) {
            const QKeySequence seq = QKeySequence::fromString(rest, QKeySequence::PortableText);
            if (seq.count() < 1 || seq[0].key() == Qt::Key_unknown) {
                std::fprintf(stderr, "rws-shell: script: cannot parse key '%s'\n", qPrintable(rest));
                return false;
            }
            *out = seq[0];
            return true;
        };
        QKeyCombination kc;
        if (!window && verb != QLatin1String("wait")) {
            std::fprintf(stderr, "rws-shell: script: no window for step '%s'\n", qPrintable(step));
        } else if (verb == QLatin1String("leader")) {
            const in::KeyChord chord = m_shell->leaderChord();
            sendChord(window, QKeyCombination(rws::shell::toQtMods(chord.mods),
                                              static_cast<Qt::Key>(rws::shell::usageToQtKey(chord.key))));
        } else if (verb == QLatin1String("key")) {
            if (parseKey(&kc))
                sendChord(window, kc);
        } else if (verb == QLatin1String("hold")) {
            if (parseKey(&kc))
                sendChord(window, kc, true, false);
        } else if (verb == QLatin1String("release")) {
            if (parseKey(&kc))
                sendChord(window, kc, false, true);
        } else if (verb == QLatin1String("text")) {
            for (const QChar c : rest) {
                const bool upper = c.isUpper();
                const int key = c.isLetter() ? c.toUpper().unicode() : c.unicode();
                sendChord(window,
                          QKeyCombination(upper ? Qt::ShiftModifier : Qt::NoModifier, static_cast<Qt::Key>(key)));
            }
        } else if (verb == QLatin1String("cmd")) {
            const QStringList parts = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            QVariantMap args;
            for (int i = 1; i < parts.size(); ++i) {
                const QString k = parts[i].section(QLatin1Char('='), 0, 0), v = parts[i].section(QLatin1Char('='), 1);
                bool isInt = false;
                const int n = v.toInt(&isInt);
                // endpointId=<alias> is resolved for convenience (ids are UUIDs).
                QVariant value = isInt ? QVariant(n) : QVariant(v);
                if (k == QLatin1String("endpointId"))
                    for (const QVariantMap& e : m_backend->endpoints()->rows())
                        if (e.value(QStringLiteral("alias")).toString() == v ||
                            e.value(QStringLiteral("name")).toString() == v)
                            value = e.value(QStringLiteral("id"));
                args.insert(k, value);
            }
            if (!parts.isEmpty())
                m_shell->invoke(parts[0], args);
        } else if (verb == QLatin1String("click") || verb == QLatin1String("move")) {
            const QStringList xy = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (xy.size() == 2) {
                const QPointF pos(xy[0].toDouble(), xy[1].toDouble());
                QMouseEvent mv(QEvent::MouseMove, pos, window->mapToGlobal(pos), Qt::NoButton, Qt::NoButton,
                               Qt::NoModifier);
                QCoreApplication::sendEvent(window, &mv);
                if (verb == QLatin1String("click")) {
                    QMouseEvent press(QEvent::MouseButtonPress, pos, window->mapToGlobal(pos), Qt::LeftButton,
                                      Qt::LeftButton, Qt::NoModifier);
                    QCoreApplication::sendEvent(window, &press);
                    QMouseEvent release(QEvent::MouseButtonRelease, pos, window->mapToGlobal(pos), Qt::LeftButton,
                                        Qt::NoButton, Qt::NoModifier);
                    QCoreApplication::sendEvent(window, &release);
                }
            }
        } else if (verb == QLatin1String("display")) {
            m_display = rest.toInt();
            m_shell->setUiDisplay(m_display);
        } else if (verb == QLatin1String("topology")) {
            QString error;
            if (auto t = loadTopology(rest, &error))
                m_windows->simulateDisplayChange(*t);
            else
                std::fprintf(stderr, "rws-shell: script: %s\n", qPrintable(error));
        } else if (verb == QLatin1String("activate")) {
            m_shell->windowActivated(rest);
        } else if (verb == QLatin1String("shot")) {
            const QImage img = m_windows->grabAll();
            if (img.isNull() || !img.save(rest))
                std::fprintf(stderr, "rws-shell: script: failed to write %s\n", qPrintable(rest));
        } else if (verb == QLatin1String("state")) {
            QJsonObject o = stateJson(*m_backend, *m_workspace, *m_shell, *m_windows);
            if (auto* demo = qobject_cast<DemoBackend*>(m_backend)) {
                o.insert(QStringLiteral("keyEvents"), demo->forwardedKeyEvents());
                o.insert(QStringLiteral("pointerEvents"), demo->forwardedPointerEvents());
                o.insert(QStringLiteral("releaseAll"), demo->releaseAllCount());
            }
            if (auto* core = qobject_cast<CoreBackend*>(m_backend))
                o.insert(QStringLiteral("inputEnvelopes"), static_cast<qint64>(core->inputEnvelopesSent()));
            std::fprintf(stderr, "STATE %s%s\n", rest.isEmpty() ? "" : qPrintable(rest + QLatin1Char(' ')),
                         QJsonDocument(o).toJson(QJsonDocument::Compact).constData());
        } else if (verb == QLatin1String("wait")) {
            delay = std::max(0, rest.toInt());
        } else if (!verb.isEmpty()) {
            std::fprintf(stderr, "rws-shell: script: unknown step '%s'\n", qPrintable(step));
        }
        QTimer::singleShot(delay, this, [this] { next(); });
    }

private:
    QWindow* target() const { return m_windows->windowForDisplay(m_display >= 0 ? m_display : m_shell->uiDisplay()); }
    QStringList m_steps;
    ShellBackend* m_backend;
    WorkspaceController* m_workspace;
    ShellController* m_shell;
    WindowManager* m_windows;
    std::function<void()> m_done;
    int m_display = -1;
};

}  // namespace

int main(int argc, char** argv) {
    // Decide the scene-graph backend before QGuiApplication exists.
    bool screenshotMode = false;
    for (int i = 1; i < argc; ++i)
        if (QByteArray(argv[i]).startsWith("--screenshot"))
            screenshotMode = true;
    if (screenshotMode && qEnvironmentVariableIsEmpty("QT_QUICK_BACKEND"))
        QQuickWindow::setSceneGraphBackend(QStringLiteral("software"));
    if (screenshotMode && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");

    QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("rws-shell"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));
    rws::log::setProcessName("rws-shell");

    QCommandLineParser cli;
    cli.setApplicationDescription(QStringLiteral("Remote Workspace Shell"));
    cli.addHelpOption();
    cli.addVersionOption();
    const auto opt = [](const char* name, const char* help, const char* value = nullptr, const char* def = nullptr) {
        return value ? QCommandLineOption(QString::fromLatin1(name), QString::fromUtf8(help),
                                          QString::fromLatin1(value), def ? QString::fromLatin1(def) : QString())
                     : QCommandLineOption(QString::fromLatin1(name), QString::fromUtf8(help));
    };
    QCommandLineOption demoOpt = opt("demo", "Run against the built-in demo backend (no rws-core needed).");
    QCommandLineOption shotOpt =
        opt("screenshot",
            "Render headlessly, write a PNG of every shell window composed at its display position, and exit.", "png");
    QCommandLineOption afterOpt = opt("after-ms", "Delay before the script/screenshot (default 600).", "ms", "600");
    QCommandLineOption scriptOpt = opt("script",
                                       "Steps separated by ';': leader | key <seq> | hold <seq> | release <seq> | text "
                                       "<chars> | click <x> <y> | move <x> <y> | "
                                       "cmd <id> [k=v] | display <n> | topology <name|file> | activate <window-id> | "
                                       "shot <png> | state [label] | wait <ms>.",
                                       "script");
    QCommandLineOption sizeOpt = opt("size",
                                     "Size WxH of the primary display's window (windowed mode), or of the headless "
                                     "display for screenshots (default 2560x1080).",
                                     "WxH");
    QCommandLineOption leaderOpt = opt("leader", "Leader chord, e.g. Ctrl+Space (default) or F13.", "chord");
    QCommandLineOption socketOpt =
        opt("socket", "rws-core socket path (default: $RWS_CORE_SOCKET or the runtime dir).", "path");
    QCommandLineOption ringOpt = opt(
        "demo-ring", "With --demo: show this shared-memory frame ring in the first tile (renderer test).", "shm-name");
    QCommandLineOption fullOpt = opt("fullscreen",
                                     "Full-screen application mode: one frameless full-screen window per display; host "
                                     "shortcuts are inhibited while a remote owns input (if the platform allows).");
    QCommandLineOption displaysOpt = opt("displays",
                                         "all (default: one window per display) or primary (only the primary display; "
                                         "other displays' tiles collapse onto it).",
                                         "which", "all");
    QCommandLineOption topologyOpt =
        opt("topology",
            "Simulate a display arrangement instead of using the real screens: a standard name (laptop, dual-4k, "
            "ultrawide-only, "
            "ultrawide-portraits, …) or a topology JSON file. Development and screenshots.",
            "name|file");
    QCommandLineOption debounceOpt = opt("debounce-ms", "Display hot-plug settle time (default 1500).", "ms", "1500");
    QCommandLineOption configOpt = opt("config",
                                       "Shell settings file (default: $XDG_CONFIG_HOME/rws/shell.json; not used with "
                                       "--demo or --screenshot unless given).",
                                       "path");
    QCommandLineOption contrastOpt = opt("high-contrast", "High-contrast focus markers and chrome.");
    QCommandLineOption motionOpt = opt("reduced-motion", "No geometry animation or flashes.");
    QCommandLineOption textScaleOpt = opt("text-scale", "Scale local UI text (0.8–2.0).", "factor");
    QCommandLineOption hoverOpt = opt("hover-focus", "Enable hover focus with dwell (default: click to focus).");
    QCommandLineOption grabOpt =
        opt("inhibit-shortcuts",
            "Ask the platform to inhibit host shortcuts while a remote owns input (default in --fullscreen).");
    QCommandLineOption noGrabOpt = opt("no-inhibit-shortcuts", "Never ask the platform to inhibit host shortcuts.");
    cli.addOptions({demoOpt, shotOpt, afterOpt, scriptOpt, sizeOpt, leaderOpt, socketOpt, ringOpt, fullOpt, displaysOpt,
                    topologyOpt, debounceOpt, configOpt, contrastOpt, motionOpt, textScaleOpt, hoverOpt, grabOpt,
                    noGrabOpt});
    cli.process(app);

    QSize size = screenshotMode ? QSize(2560, 1080) : QSize();
    if (cli.isSet(sizeOpt)) {
        const QStringList wh = cli.value(sizeOpt).toLower().split(QLatin1Char('x'));
        if (wh.size() == 2)
            size = QSize(qBound(640, wh[0].toInt(), 7680), qBound(400, wh[1].toInt(), 4320));
    }

    // Display arrangement: simulated (named / file / headless single display) or the real screens.
    std::optional<rws::layout::Topology> simulated;
    if (cli.isSet(topologyOpt)) {
        QString error;
        simulated = loadTopology(cli.value(topologyOpt), &error);
        if (!simulated) {
            std::fprintf(stderr, "rws-shell: --topology: %s\n", qPrintable(error));
            return 2;
        }
    } else if (screenshotMode && QGuiApplication::screens().size() <= 1) {
        rws::layout::DisplayInfo d;
        d.connector = "HEADLESS-1";
        d.vendor = "RWS";
        d.product = "Headless";
        d.name = "Headless";
        d.logical = {0, 0, static_cast<double>(size.width()), static_cast<double>(size.height())};
        d.pixels = {size.width(), size.height()};
        d.primary = true;
        simulated = rws::layout::Topology{{d}};
    }

    rws::render::registerQmlTypes();
    const bool demo = cli.isSet(demoOpt);
    std::unique_ptr<ShellBackend> backendOwner;
    if (demo)
        backendOwner = std::make_unique<DemoBackend>(
            simulated ? *simulated
                      : WindowManager::topologyFromScreens(cli.value(displaysOpt) == QLatin1String("primary")));
    else
        backendOwner = std::make_unique<CoreBackend>(cli.value(socketOpt));
    ShellBackend& backend = *backendOwner;
    std::shared_ptr<rws::render::ShmFrameSource> demoRing;
    QTimer demoRingPoll;
    if (demo && cli.isSet(ringOpt)) {
        std::string err;
        demoRing = rws::render::ShmFrameSource::open(cli.value(ringOpt).toStdString(), &err);
        if (!demoRing) {
            std::fprintf(stderr, "rws-shell: cannot open ring: %s\n", err.c_str());
            return 2;
        }
        rws::render::FrameSourceRegistry::instance()->add(
            QStringLiteral("surface:") + DemoBackend::endpointId(QStringLiteral("forge")), demoRing);
        QObject::connect(&demoRingPoll, &QTimer::timeout, [&] { demoRing->notifyFrameReady(); });
        demoRingPoll.start(16);
    }

    ShellSettings settings(cli.isSet(configOpt)       ? cli.value(configOpt)
                           : (demo || screenshotMode) ? QString()
                                                      : ShellSettings::defaultPath());
    if (cli.isSet(contrastOpt))
        settings.setHighContrast(true);
    if (cli.isSet(motionOpt))
        settings.setReducedMotion(true);
    if (cli.isSet(textScaleOpt))
        settings.setTextScale(cli.value(textScaleOpt).toDouble());
    if (cli.isSet(hoverOpt))
        settings.setHoverFocus(true);

    WorkspaceController workspace(&backend, &settings);
    workspace.setDebounce(rws::layout::DebounceConfig{
        std::chrono::milliseconds(qBound(0, cli.value(debounceOpt).toInt(), 10000)),
        std::chrono::milliseconds(std::max(6000, 4 * qBound(0, cli.value(debounceOpt).toInt(), 10000)))});
    QObject::connect(&workspace, &WorkspaceController::notification, &backend, &ShellBackend::notification);
    ShellController shell(&backend, &workspace, &settings);
    if (cli.isSet(leaderOpt)) {
        const QKeySequence seq = QKeySequence::fromString(cli.value(leaderOpt), QKeySequence::PortableText);
        const in::KeyChord chord =
            seq.count() == 1 ? rws::shell::chordFromQt(seq[0].key(), seq[0].keyboardModifiers()) : in::KeyChord{};
        if (chord.key == in::kNoUsage) {
            std::fprintf(stderr, "rws-shell: invalid --leader chord\n");
            return 2;
        }
        shell.setLeaderChord(chord);
    }
    const bool fullscreen = cli.isSet(fullOpt);
    rws::shell::QtInputPlatformAdapter adapter(fullscreen);
    shell.setPlatformAdapter(&adapter, (fullscreen || cli.isSet(grabOpt)) && !cli.isSet(noGrabOpt));
    shell.setFollowWindowActivation(!screenshotMode);
    app.installEventFilter(&shell);

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
    engine.rootContext()->setContextProperty(QStringLiteral("workspace"), &workspace);
    engine.rootContext()->setContextProperty(QStringLiteral("shell"), &shell);
    engine.rootContext()->setContextProperty(QStringLiteral("settings"), &settings);
    engine.rootContext()->setContextProperty(QStringLiteral("headless"), screenshotMode);
    // Accessibility options live in the Theme singleton so every component follows them.
    if (auto* theme = engine.singletonInstance<QObject*>("Rws.Shell", "Theme")) {
        const auto apply = [theme, &settings] {
            theme->setProperty("highContrast", settings.highContrast());
            theme->setProperty("reducedMotion", settings.reducedMotion());
            theme->setProperty("textScale", settings.textScale());
            theme->setProperty("largeTargetOverlay", settings.largeTargetOverlay());
        };
        apply();
        QObject::connect(&settings, &ShellSettings::changed, theme, apply);
    }

    WindowManager::Options wopts;
    wopts.fullscreen = fullscreen;
    wopts.primaryOnly = cli.value(displaysOpt) == QLatin1String("primary");
    wopts.size = size;
    wopts.fill = screenshotMode;
    WindowManager windows(&engine, &workspace, &shell, wopts);
    if (!windows.start(simulated)) {
        std::fprintf(stderr, "rws-shell: cannot create the shell windows: %s\n", qPrintable(windows.lastError()));
        return 3;
    }

    if (screenshotMode) {
        const QString out = cli.value(shotOpt);
        const QStringList steps = cli.value(scriptOpt).split(QLatin1Char(';'), Qt::SkipEmptyParts);
        auto* runner = new ScriptRunner(steps, &backend, &workspace, &shell, &windows, [&windows, out] {
            QTimer::singleShot(250, qApp, [&windows, out] {
                const QImage img = windows.grabAll();
                const bool ok = !img.isNull() && img.save(out);
                if (!ok)
                    std::fprintf(stderr, "rws-shell: failed to write %s\n", qPrintable(out));
                QCoreApplication::exit(ok ? 0 : 4);
            });
        });
        runner->setParent(&app);
        QTimer::singleShot(std::max(0, cli.value(afterOpt).toInt()), runner, [runner] { runner->next(); });
    } else if (cli.isSet(scriptOpt)) {
        // Interactive run with a script (integration tests under a real display server): runs once, keeps going.
        const QStringList steps = cli.value(scriptOpt).split(QLatin1Char(';'), Qt::SkipEmptyParts);
        auto* runner = new ScriptRunner(steps, &backend, &workspace, &shell, &windows, [] {});
        runner->setParent(&app);
        QTimer::singleShot(std::max(0, cli.value(afterOpt).toInt()), runner, [runner] { runner->next(); });
    }
    return app.exec();
}
