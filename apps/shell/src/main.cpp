// rws-shell: Qt Quick workspace UI. `--demo` runs against DemoBackend; `--screenshot` renders headlessly.
#include <QCommandLineParser>
#include <QGuiApplication>
#include <QImage>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMouseEvent>
#include <QPainter>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include <QTimer>
#include <cstdio>
#include <memory>

#include "core_backend.h"
#include "demo_backend.h"
#include "rws/render/frame_source_registry.h"
#include "rws/render/shm_frame_source.h"
#include "rws/base/log.h"
#include "rws/render/remote_surface_item.h"
#include "shell_controller.h"

namespace {

void sendKeyChord(QQuickWindow* w, const QKeyCombination& kc, const QString& text = {}) {
    QKeyEvent press(QEvent::KeyPress, kc.key(), kc.keyboardModifiers(), text);
    QCoreApplication::sendEvent(w, &press);
    QKeyEvent release(QEvent::KeyRelease, kc.key(), kc.keyboardModifiers(), text);
    QCoreApplication::sendEvent(w, &release);
}

// Script grammar (';'-separated): leader | key <Qt key sequence> | text <chars> | cmd <id> [k=v ...] | wait <ms>
class ScriptRunner : public QObject {
public:
    ScriptRunner(QStringList steps, QQuickWindow* window, ShellController* shell, std::function<void()> done)
        : m_steps(std::move(steps)), m_window(window), m_shell(shell), m_done(std::move(done)) {}
    void next() {
        if (m_steps.isEmpty()) { m_done(); return; }
        const QString step = m_steps.takeFirst().trimmed();
        const QString verb = step.section(QLatin1Char(' '), 0, 0).toLower();
        const QString rest = step.section(QLatin1Char(' '), 1).trimmed();
        int delay = 60;
        if (verb == QLatin1String("leader")) {
            sendKeyChord(m_window, QKeyCombination(Qt::KeyboardModifiers(m_shell->leaderMachine().leaderMods()), static_cast<Qt::Key>(m_shell->leaderMachine().leaderKey())));
        } else if (verb == QLatin1String("key")) {
            const QKeySequence seq = QKeySequence::fromString(rest, QKeySequence::PortableText);
            if (seq.count() > 0) {
                const QKeyCombination kc = seq[0];
                QString text;
                if (kc.keyboardModifiers() == Qt::NoModifier && kc.key() >= Qt::Key_Space && kc.key() <= Qt::Key_AsciiTilde) text = QString(QChar(static_cast<int>(kc.key()))).toLower();
                sendKeyChord(m_window, kc, text);
            } else {
                std::fprintf(stderr, "rws-shell: script: cannot parse key '%s'\n", qPrintable(rest));
            }
        } else if (verb == QLatin1String("text")) {
            for (const QChar c : rest) {
                const int key = c.isLetter() ? c.toUpper().unicode() : c.unicode();
                sendKeyChord(m_window, QKeyCombination(Qt::NoModifier, static_cast<Qt::Key>(key)), QString(c));
            }
        } else if (verb == QLatin1String("cmd")) {
            const QStringList parts = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            QVariantMap args;
            for (int i = 1; i < parts.size(); ++i) {
                const QString k = parts[i].section(QLatin1Char('='), 0, 0), v = parts[i].section(QLatin1Char('='), 1);
                bool isInt = false;
                const int n = v.toInt(&isInt);
                args.insert(k, isInt ? QVariant(n) : QVariant(v));
            }
            if (!parts.isEmpty()) m_shell->invoke(parts[0], args);
        } else if (verb == QLatin1String("click") || verb == QLatin1String("move")) {
            const QStringList xy = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (xy.size() == 2) {
                const QPointF pos(xy[0].toDouble(), xy[1].toDouble());
                QMouseEvent mv(QEvent::MouseMove, pos, m_window->mapToGlobal(pos), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
                QCoreApplication::sendEvent(m_window, &mv);
                if (verb == QLatin1String("click")) {
                    QMouseEvent press(QEvent::MouseButtonPress, pos, m_window->mapToGlobal(pos), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QCoreApplication::sendEvent(m_window, &press);
                    QMouseEvent release(QEvent::MouseButtonRelease, pos, m_window->mapToGlobal(pos), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                    QCoreApplication::sendEvent(m_window, &release);
                }
            }
        } else if (verb == QLatin1String("wait")) {
            delay = std::max(0, rest.toInt());
        } else if (!verb.isEmpty()) {
            std::fprintf(stderr, "rws-shell: script: unknown step '%s'\n", qPrintable(step));
        }
        QTimer::singleShot(delay, this, [this] { next(); });
    }
private:
    QStringList m_steps;
    QQuickWindow* m_window;
    ShellController* m_shell;
    std::function<void()> m_done;
};

// Composes every visible Quick window at its screen position (seamless windows are separate top-levels).
QImage grabAll(QQuickWindow* mainWindow) {
    QImage canvas = mainWindow->grabWindow();
    if (canvas.isNull()) return canvas;
    canvas = canvas.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    QPainter p(&canvas);
    const auto windows = QGuiApplication::topLevelWindows();
    for (QWindow* w : windows) {
        auto* qw = qobject_cast<QQuickWindow*>(w);
        if (!qw || qw == mainWindow || !qw->isVisible()) continue;
        const QImage img = qw->grabWindow();
        if (!img.isNull()) p.drawImage(qw->position() - mainWindow->position(), img);
    }
    return canvas;
}

}  // namespace

int main(int argc, char** argv) {
    // Decide the scene-graph backend before QGuiApplication exists.
    bool screenshotMode = false;
    for (int i = 1; i < argc; ++i)
        if (QByteArray(argv[i]).startsWith("--screenshot")) screenshotMode = true;
    if (screenshotMode && qEnvironmentVariableIsEmpty("QT_QUICK_BACKEND")) QQuickWindow::setSceneGraphBackend(QStringLiteral("software"));
    if (screenshotMode && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");

    QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("rws-shell"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));
    rws::log::setProcessName("rws-shell");

    QCommandLineParser cli;
    cli.setApplicationDescription(QStringLiteral("Remote Workspace Shell"));
    cli.addHelpOption();
    cli.addVersionOption();
    QCommandLineOption demoOpt(QStringLiteral("demo"), QStringLiteral("Run against the built-in demo backend (no rws-core needed)."));
    QCommandLineOption shotOpt(QStringLiteral("screenshot"), QStringLiteral("Render headlessly, write a PNG and exit."), QStringLiteral("png"));
    QCommandLineOption afterOpt(QStringLiteral("after-ms"), QStringLiteral("Delay before the script/screenshot (default 600)."), QStringLiteral("ms"), QStringLiteral("600"));
    QCommandLineOption scriptOpt(QStringLiteral("script"), QStringLiteral("Steps separated by ';': leader | key <seq> | text <chars> | click <x> <y> | move <x> <y> | cmd <id> [k=v] | wait <ms>."), QStringLiteral("script"));
    QCommandLineOption sizeOpt(QStringLiteral("size"), QStringLiteral("Window size WxH (default 2560x1080 for screenshots)."), QStringLiteral("WxH"));
    QCommandLineOption leaderOpt(QStringLiteral("leader"), QStringLiteral("Leader chord, e.g. Ctrl+Space (default) or F13."), QStringLiteral("chord"));
    QCommandLineOption socketOpt(QStringLiteral("socket"), QStringLiteral("rws-core socket path (default: $RWS_CORE_SOCKET or the runtime dir)."), QStringLiteral("path"));
    QCommandLineOption ringOpt(QStringLiteral("demo-ring"), QStringLiteral("With --demo: show this shared-memory frame ring in the first tile (renderer test)."), QStringLiteral("shm-name"));
    cli.addOptions({demoOpt, shotOpt, afterOpt, scriptOpt, sizeOpt, leaderOpt, socketOpt, ringOpt});
    cli.process(app);

    rws::render::registerQmlTypes();
    std::unique_ptr<ShellBackend> backendOwner;
    if (cli.isSet(demoOpt)) backendOwner = std::make_unique<DemoBackend>();
    else backendOwner = std::make_unique<CoreBackend>(cli.value(socketOpt));
    ShellBackend& backend = *backendOwner;
    std::shared_ptr<rws::render::ShmFrameSource> demoRing;
    QTimer demoRingPoll;
    if (cli.isSet(demoOpt) && cli.isSet(ringOpt)) {
        std::string err;
        demoRing = rws::render::ShmFrameSource::open(cli.value(ringOpt).toStdString(), &err);
        if (!demoRing) {
            std::fprintf(stderr, "rws-shell: cannot open ring: %s\n", err.c_str());
            return 2;
        }
        rws::render::FrameSourceRegistry::instance()->add(QStringLiteral("surface:ep-forge"), demoRing);
        QObject::connect(&demoRingPoll, &QTimer::timeout, [&] { demoRing->notifyFrameReady(); });
        demoRingPoll.start(16);
    }
    ShellController shell(&backend);
    if (cli.isSet(leaderOpt)) {
        const QKeySequence seq = QKeySequence::fromString(cli.value(leaderOpt), QKeySequence::PortableText);
        if (seq.count() != 1 || seq[0].key() == Qt::Key_unknown) {
            std::fprintf(stderr, "rws-shell: invalid --leader chord\n");
            return 2;
        }
        shell.setLeaderChord(seq[0].key(), static_cast<int>(seq[0].keyboardModifiers().toInt()));
    }
    app.installEventFilter(&shell);

    QSize size = screenshotMode ? QSize(2560, 1080) : QSize();
    if (cli.isSet(sizeOpt)) {
        const QStringList wh = cli.value(sizeOpt).toLower().split(QLatin1Char('x'));
        if (wh.size() == 2) size = QSize(qBound(640, wh[0].toInt(), 7680), qBound(400, wh[1].toInt(), 4320));
    }

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
    engine.rootContext()->setContextProperty(QStringLiteral("shell"), &shell);
    engine.rootContext()->setContextProperty(QStringLiteral("initialWidth"), size.isValid() ? size.width() : 1720);
    engine.rootContext()->setContextProperty(QStringLiteral("initialHeight"), size.isValid() ? size.height() : 720);
    engine.rootContext()->setContextProperty(QStringLiteral("headless"), screenshotMode);
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed, &app, [] { QCoreApplication::exit(3); }, Qt::QueuedConnection);
    engine.loadFromModule("Rws.Shell", "Main");
    if (engine.rootObjects().isEmpty()) return 3;
    auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
    if (!window) return 3;

    if (screenshotMode) {
        const QString out = cli.value(shotOpt);
        const QStringList steps = cli.value(scriptOpt).split(QLatin1Char(';'), Qt::SkipEmptyParts);
        auto* runner = new ScriptRunner(steps, window, &shell, [window, out] {
            QTimer::singleShot(250, window, [window, out] {
                const QImage img = grabAll(window);
                const bool ok = !img.isNull() && img.save(out);
                if (!ok) std::fprintf(stderr, "rws-shell: failed to write %s\n", qPrintable(out));
                QCoreApplication::exit(ok ? 0 : 4);
            });
        });
        runner->setParent(&app);
        QTimer::singleShot(std::max(0, cli.value(afterOpt).toInt()), runner, [runner] { runner->next(); });
    }
    return app.exec();
}
