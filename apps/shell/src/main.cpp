// remotewm-shell: Qt Quick workspace UI. `--demo` runs against DemoBackend; `--screenshot` renders headlessly.
#ifdef _WIN32
#include <windows.h>

#include <thread>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <QApplication>
#include <QClipboard>
#include <QCommandLineParser>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QPalette>
#include <QStyleHints>
#include <QIcon>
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
#include <QRegularExpression>
#include <QScreen>
#include <QSocketNotifier>
#include <QSurfaceFormat>
#include <QSysInfo>
#include <QTimer>
#include <cmath>
#include <cstdio>
#include <memory>

#include "agent_server.h"
#include "core_backend.h"
#include "demo_backend.h"
#include "desktop_controller.h"
#include "onboarding.h"
#include "platform/desktop_integration.h"
#include "platform/open_with.h"
#include "platform/tray_icon.h"
#include "problem_report.h"
#include "qt_input.h"
#include "remotewm/base/log.h"
#include "remotewm/input/keymap.h"
#include "remotewm/layout/json.h"
#include "remotewm/render/frame_latency.h"
#include "remotewm/render/frame_source_registry.h"
#include "remotewm/render/remote_surface_item.h"
#include "remotewm/render/shm_frame_source.h"
#include "shell_controller.h"
#include "shell_settings.h"
#include "transfer_controller.h"
#include "window_manager.h"
#include "workspace_controller.h"

namespace {

namespace in = remotewm::input;

// Synthetic key events carry the same native scancode the platform plugin would deliver, so scripts take the
// production path (scancode -> HID usage -> InputRouter).
void sendKey(QWindow* w, bool press, int key, Qt::KeyboardModifiers mods, const QString& text = {}) {
    const in::Usage usage = remotewm::shell::qtKeyToUsage(key);
    const quint32 scancode = remotewm::shell::nativeScancodeForUsage(usage);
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
        const in::Usage usage = remotewm::shell::qtKeyToUsage(kc.key());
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

std::optional<remotewm::layout::Topology> loadTopology(const QString& spec, QString* error) {
    if (auto t = remotewm::layout::standardTopology(spec.toStdString()))
        return *t;
    QFile f(spec);
    if (!f.open(QIODevice::ReadOnly) || f.size() > 1024 * 1024) {
        *error = QStringLiteral("'%1' is neither a standard topology (%2) nor a readable JSON file").arg(spec, [] {
            QStringList names;
            for (const std::string& n : remotewm::layout::standardTopologyNames())
                names << QString::fromStdString(n);
            return names.join(QStringLiteral(", "));
        }());
        return std::nullopt;
    }
    auto t = remotewm::layout::topologyFromJson(f.readAll().toStdString());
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
                 WindowManager* windows, DesktopController* desktop, std::function<void()> done)
        : m_steps(std::move(steps)),
          m_backend(backend),
          m_workspace(workspace),
          m_shell(shell),
          m_windows(windows),
          m_desktop(desktop),
          m_done(std::move(done)) {}
    // --script -: steps arrive on standard input, a line at a time, while the shell runs (end of input ends the
    // script). Lets a test drive a running shell step by step, e.g. two shells against the same endpoints.
#ifdef _WIN32
    // Windows: no pollable stdin; a reader thread hands chunks to the GUI thread.
    void readFromStdin() {
        m_streaming = true;
        QPointer<ScriptRunner> self(this);
        std::thread([self] {
            char buf[4096];
            for (;;) {
                DWORD n = 0;
                const bool ok = ::ReadFile(::GetStdHandle(STD_INPUT_HANDLE), buf, sizeof buf, &n, nullptr) && n > 0;
                const QByteArray chunk = ok ? QByteArray(buf, static_cast<qsizetype>(n)) : QByteArray();
                QMetaObject::invokeMethod(
                    QCoreApplication::instance(),
                    [self, chunk, ok] {
                        if (!self)
                            return;
                        if (ok)
                            self->m_input.append(chunk);
                        else
                            self->m_streaming = false;
                        if (self->m_input.size() > (1 << 20))
                            self->m_input.clear();
                        for (qsizetype nl; (nl = self->m_input.indexOf('\n')) >= 0; self->m_input.remove(0, nl + 1))
                            self->m_steps +=
                                QString::fromUtf8(self->m_input.left(nl)).split(QLatin1Char(';'), Qt::SkipEmptyParts);
                        if (self->m_idle && (!self->m_steps.isEmpty() || !self->m_streaming)) {
                            self->m_idle = false;
                            self->next();
                        }
                    },
                    Qt::QueuedConnection);
                if (!ok)
                    return;
            }
        }).detach();
    }
#else
    void readFromStdin() {
        m_streaming = true;
        ::fcntl(0, F_SETFL, ::fcntl(0, F_GETFL) | O_NONBLOCK);
        auto* notifier = new QSocketNotifier(0, QSocketNotifier::Read, this);
        connect(notifier, &QSocketNotifier::activated, this, [this, notifier] {
            char buf[4096];
            for (;;) {
                const ssize_t n = ::read(0, buf, sizeof buf);
                if (n > 0) {
                    m_input.append(buf, static_cast<qsizetype>(n));
                    continue;
                }
                if (n == 0) {  // end of input
                    notifier->setEnabled(false);
                    m_streaming = false;
                }
                break;
            }
            if (m_input.size() > (1 << 20))
                m_input.clear();
            for (qsizetype nl; (nl = m_input.indexOf('\n')) >= 0; m_input.remove(0, nl + 1))
                m_steps += QString::fromUtf8(m_input.left(nl)).split(QLatin1Char(';'), Qt::SkipEmptyParts);
            if (m_idle && (!m_steps.isEmpty() || !m_streaming)) {
                m_idle = false;
                next();
            }
        });
    }
#endif
    void next() {
        if (m_steps.isEmpty()) {
            if (m_streaming)
                m_idle = true;  // more steps may arrive
            else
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
                std::fprintf(stderr, "remotewm-shell: script: cannot parse key '%s'\n", qPrintable(rest));
                return false;
            }
            *out = seq[0];
            return true;
        };
        QKeyCombination kc;
        // "release 640 600" lets go of the pointer button, "release Alt+Tab" of keys.
        static const QRegularExpression xyRe(QStringLiteral("^-?[0-9.]+\\s+-?[0-9.]+$"));
        const bool pointerRelease = verb == QLatin1String("release") && xyRe.match(rest).hasMatch();
        if (!window && verb != QLatin1String("wait")) {
            std::fprintf(stderr, "remotewm-shell: script: no window for step '%s'\n", qPrintable(step));
        } else if (verb == QLatin1String("leader")) {
            const in::KeyChord chord = m_shell->leaderChord();
            sendChord(window, QKeyCombination(remotewm::shell::toQtMods(chord.mods),
                                              static_cast<Qt::Key>(remotewm::shell::usageToQtKey(chord.key))));
        } else if (verb == QLatin1String("key")) {
            if (parseKey(&kc))
                sendChord(window, kc);
        } else if (verb == QLatin1String("hold")) {
            if (parseKey(&kc))
                sendChord(window, kc, true, false);
        } else if (verb == QLatin1String("release") && !pointerRelease) {
            if (parseKey(&kc))
                sendChord(window, kc, false, true);
        } else if (verb == QLatin1String("text")) {
            for (const QChar c : rest) {
                // The US-layout key and Shift state that type it ('!' is Shift+1, not "1"); anything else as before.
                QKeyCombination chord = remotewm::shell::usChordForChar(c.unicode());
                if (chord.key() == Qt::Key_unknown)
                    chord = QKeyCombination(c.isUpper() ? Qt::ShiftModifier : Qt::NoModifier,
                                            static_cast<Qt::Key>(c.isLetter() ? c.toUpper().unicode() : c.unicode()));
                sendChord(window, chord);
            }
        } else if (verb == QLatin1String("type") || verb == QLatin1String("typefile")) {
            // Text for the focused native text field, character by character (any characters, no key mapping).
            // typefile reads it from a file so that a secret (an enrolment code) never appears in argv.
            QString textToType = rest;
            if (verb == QLatin1String("typefile")) {
                QFile f(rest);
                textToType = f.open(QIODevice::ReadOnly) && f.size() < 4096 ? QString::fromUtf8(f.readAll()).trimmed()
                                                                            : QString();
            }
            QObject* focus = QGuiApplication::focusObject();
            for (const QChar c : textToType) {
                QKeyEvent press(QEvent::KeyPress, 0, Qt::NoModifier, QString(c));
                QCoreApplication::sendEvent(focus ? focus : window, &press);
                QKeyEvent release(QEvent::KeyRelease, 0, Qt::NoModifier);
                QCoreApplication::sendEvent(focus ? focus : window, &release);
            }
        } else if (verb == QLatin1String("clip")) {
            QGuiApplication::clipboard()->setText(rest);  // a local copy, as another application would make it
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
        } else if (verb == QLatin1String("press") || verb == QLatin1String("dragto") ||
                   verb == QLatin1String("release")) {
            // A held left button: press X Y; dragto X Y (repeatable); release X Y.
            const QStringList xy = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (xy.size() == 2) {
                const QPointF pos(xy[0].toDouble(), xy[1].toDouble());
                const bool move = verb == QLatin1String("dragto"), up = verb == QLatin1String("release");
                QMouseEvent ev(move ? QEvent::MouseMove
                               : up ? QEvent::MouseButtonRelease
                                    : QEvent::MouseButtonPress,
                               pos, window->mapToGlobal(pos), move ? Qt::NoButton : Qt::LeftButton,
                               up ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
                QCoreApplication::sendEvent(window, &ev);
            }
        } else if (verb == QLatin1String("display")) {
            m_display = rest.toInt();
            m_shell->setUiDisplay(m_display);
        } else if (verb == QLatin1String("topology")) {
            QString error;
            if (auto t = loadTopology(rest, &error))
                m_windows->simulateDisplayChange(*t);
            else
                std::fprintf(stderr, "remotewm-shell: script: %s\n", qPrintable(error));
        } else if (verb == QLatin1String("activate")) {
            m_shell->windowActivated(windowRow(rest));
        } else if (verb == QLatin1String("window")) {
            // window <id | endpoint/title> <action> [x y w h]  (remote desktop pixels)
            const QStringList parts = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (parts.size() >= 2) {
                QRect r;
                if (parts.size() >= 6)
                    r = QRect(parts[2].toInt(), parts[3].toInt(), parts[4].toInt(), parts[5].toInt());
                m_backend->windowCommand(windowRow(parts[0]), parts[1], r);
            }
        } else if (verb == QLatin1String("dwin")) {
            // Desktop mode: dwin <id | title substring> <activate|minimise|restore|maximise|close|ontop|sticky|
            //   move X Y|resize W H|snap SLOT|desktop N|otherfocus>
            const QStringList parts = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            const QString id = parts.isEmpty() ? QString() : desktopWindow(parts[0]);
            const QString action = parts.value(1);
            if (id.isEmpty() || action.isEmpty()) {
                std::fprintf(stderr, "remotewm-shell: script: no desktop window for '%s'\n", qPrintable(rest));
            } else if (action == QLatin1String("activate")) {
                m_desktop->activate(id);
            } else if (action == QLatin1String("restore")) {
                m_desktop->restore(id);
            } else if (action == QLatin1String("move") && parts.size() == 4) {
                m_desktop->moveWindow(id, parts[2].toDouble(), parts[3].toDouble());
            } else if (action == QLatin1String("resize") && parts.size() == 4) {
                const QVariantMap row = m_desktop->windows()->byId(id);
                const QVariantMap fm = m_desktop->frameMetrics();
                const int border = fm.value(QStringLiteral("border")).toInt(),
                          title = fm.value(QStringLiteral("title")).toInt();
                m_desktop->beginResize(id, 2 | 8);
                m_desktop->resizeBy(
                    id, parts[2].toDouble() + 2 * border - row.value(QStringLiteral("w")).toDouble(),
                    parts[3].toDouble() + 2 * border + title - row.value(QStringLiteral("h")).toDouble());
                m_desktop->endResize(id);
            } else if (action == QLatin1String("snap") && parts.size() == 3) {
                m_desktop->snap(id, parts[2]);
            } else if (action == QLatin1String("desktop") && parts.size() == 3) {
                m_desktop->moveWindowToDesktop(id, parts[2].toInt());
            } else if (action == QLatin1String("otherfocus") || action == QLatin1String("othermax")) {
                if (auto* demo = qobject_cast<DemoBackend*>(m_backend)) {  // the demo's second client acts
                    if (action == QLatin1String("otherfocus"))
                        demo->simulateOtherClientFocus(id);
                    else
                        demo->simulateOtherClientMaximise(id);
                }
            } else {
                m_desktop->windowAction(id, action == QLatin1String("ontop") ? QStringLiteral("alwaysOnTop") : action);
            }
        } else if (verb == QLatin1String("wpointer")) {
            // wpointer <id | endpoint/title> <move|press|release> <x> <y>  (pixels of the window's pixel source)
            const QStringList parts = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (parts.size() == 4) {
                const int kind = parts[1] == QLatin1String("press") ? 1 : parts[1] == QLatin1String("release") ? 2 : 0;
                m_shell->windowPointer(windowRow(parts[0]), kind, parts[2].toDouble(), parts[3].toDouble(), 0,
                                       kind ? Qt::LeftButton : Qt::NoButton, 0, 0);
            }
        } else if (verb == QLatin1String("shot")) {
            const QImage img = m_windows->grabAll();
            if (img.isNull() || !img.save(rest))
                std::fprintf(stderr, "remotewm-shell: script: failed to write %s\n", qPrintable(rest));
        } else if (verb == QLatin1String("state")) {
            QJsonObject o = stateJson(*m_backend, *m_workspace, *m_shell, *m_windows);
            if (auto* demo = qobject_cast<DemoBackend*>(m_backend)) {
                o.insert(QStringLiteral("keyEvents"), demo->forwardedKeyEvents());
                o.insert(QStringLiteral("pointerEvents"), demo->forwardedPointerEvents());
                o.insert(QStringLiteral("releaseAll"), demo->releaseAllCount());
            }
            if (auto* core = qobject_cast<CoreBackend*>(m_backend)) {
                o.insert(QStringLiteral("inputEnvelopes"), static_cast<qint64>(core->inputEnvelopesSent()));
                o.insert(QStringLiteral("openSurfaces"), core->openSurfaceCount());
                o.insert(QStringLiteral("ringsFromFd"), static_cast<qint64>(core->ringsOpenedFromFd()));
            }
            QJsonArray wins, eps;
            for (const QVariantMap& w : m_backend->remoteWindows()->rows())
                wins.push_back(QJsonObject{{"id", w.value("id").toString()},
                                           {"title", w.value("title").toString()},
                                           {"pixelSource", w.value("pixelSource").toString()},
                                           {"popup", w.value("popup").toBool()},
                                           {"parent", w.value("parentId").toString()},
                                           {"rect", QStringLiteral("%1,%2 %3x%4")
                                                        .arg(w.value("rx").toInt())
                                                        .arg(w.value("ry").toInt())
                                                        .arg(w.value("rw").toInt())
                                                        .arg(w.value("rh").toInt())}});
            for (const QVariantMap& e : m_backend->endpoints()->rows())
                eps.push_back(QJsonObject{{"name", e.value("name").toString()},
                                          {"kind", e.value("kind").toString()},
                                          {"state", e.value("state").toString()},
                                          {"freshness", e.value("freshness").toString()},
                                          {"slot", e.value("slot").toInt()},
                                          {"audio", e.value("audioAction").toString() + QLatin1Char('/') +
                                                        e.value("audioSupport").toString()},
                                          {"seamless", e.value("seamlessMode").toString()},
                                          {"desktops", static_cast<int>(e.value("virtualDesktops").toList().size())},
                                          {"surface", !e.value("surfaceId").toString().isEmpty()}});
            o.insert(QStringLiteral("remoteWindows"), wins);
            o.insert(QStringLiteral("mode"), m_shell->mode());
            if (m_shell->desktopMode()) {
                QJsonArray dw;
                for (const QVariantMap& w : m_desktop->windows()->rows())
                    dw.push_back(QJsonObject{
                        {"id", w.value("id").toString()},
                        {"title", w.value("title").toString()},
                        {"host", w.value("endpointName").toString()},
                        {"rect", QStringLiteral("%1,%2 %3x%4")
                                     .arg(w.value("x").toInt())
                                     .arg(w.value("y").toInt())
                                     .arg(w.value("w").toInt())
                                     .arg(w.value("h").toInt())},
                        {"desktop", w.value("desktop").toInt()},
                        {"z", w.value("z").toInt()},
                        {"active", w.value("active").toBool()},
                        {"minimised", w.value("minimised").toBool()},
                        {"maximised", w.value("maximised").toBool()},
                        {"snap", w.value("snap").toString()},
                        {"focusedByOther", w.value("focusedByOther").toBool()},
                        {"focusClient", w.value("focusClientName").toString()},
                        {"icon", !w.value("iconUrl").toString().isEmpty()},
                        {"visible", w.value("visible").toBool()},
                        {"live", w.value("live").toBool()},
                        {"sizeWithheld", w.value("sizeWithheld").toBool()},
                        {"remote",
                         QStringLiteral("%1x%2").arg(w.value("remoteW").toInt()).arg(w.value("remoteH").toInt())}});
                QJsonArray hosts;
                for (const QVariant& v : m_desktop->hosts()) {
                    const QVariantMap h = v.toMap();
                    hosts.push_back(QJsonObject{
                        {"name", h.value("endpointName").toString()},
                        {"online", h.value("online").toBool()},
                        {"canLaunch", h.value("canLaunch").toBool()},
                        {"load1", h.value("load1").toDouble()},
                        {"memAvailableMiB", std::floor(h.value("memAvailable").toDouble() / 1048576)},
                        {"apps", static_cast<int>(m_desktop->apps(h.value("endpointId").toString()).size())}});
                }
                o.insert(QStringLiteral("hosts"), hosts);
                o.insert(QStringLiteral("layoutPending"), m_desktop->layoutPending());
                o.insert(QStringLiteral("activeWindow"), m_desktop->activeWindowId());
                o.insert(QStringLiteral("desktopTopology"), m_desktop->topologyFingerprint());
                o.insert(QStringLiteral("desktopWindows"), dw);
                o.insert(QStringLiteral("currentDesktop"), m_desktop->currentDesktop());
                o.insert(QStringLiteral("desktops"), static_cast<int>(m_desktop->desktops().size()));
                o.insert(QStringLiteral("switcherOpen"), m_desktop->switcher().value("open").toBool());
                o.insert(QStringLiteral("overviewOpen"), m_desktop->overviewOpen());
                o.insert(QStringLiteral("taskbarEntries"), static_cast<int>(m_desktop->taskbarEntries().size()));
            }
            o.insert(QStringLiteral("endpoints"), eps);
            o.insert(QStringLiteral("clipboardConfirmation"), m_backend->clipboardOffer().value("active").toBool());
            o.insert(QStringLiteral("enrol"), m_backend->enrolState().value("state").toString());
            o.insert(QStringLiteral("audioMode"), m_backend->audio().value("mode").toString());
            o.insert(QStringLiteral("audioSource"), m_backend->audio().value("sourceName").toString());
            o.insert(QStringLiteral("localClipboardChars"),
                     static_cast<int>(QGuiApplication::clipboard()->text().size()));
            // Scripted test runs only: a short hash of the local clipboard (never its text) to compare.
            o.insert(QStringLiteral("localClipboardSha"),
                     QString::fromLatin1(QCryptographicHash::hash(QGuiApplication::clipboard()->text().toUtf8(),
                                                                  QCryptographicHash::Sha256)
                                             .toHex()
                                             .left(12)));
            std::fprintf(stderr, "STATE %s%s\n", rest.isEmpty() ? "" : qPrintable(rest + QLatin1Char(' ')),
                         QJsonDocument(o).toJson(QJsonDocument::Compact).constData());
        } else if (verb == QLatin1String("echo")) {
            std::fprintf(stderr, "ECHO %s\n", qPrintable(rest));  // a marker a driving test can wait for
        } else if (verb == QLatin1String("wait")) {
            delay = std::max(0, rest.toInt());
        } else if (!verb.isEmpty()) {
            std::fprintf(stderr, "remotewm-shell: script: unknown step '%s'\n", qPrintable(step));
        }
        QTimer::singleShot(delay, this, [this] { next(); });
    }

private:
    QWindow* target() const { return m_windows->windowForDisplay(m_display >= 0 ? m_display : m_shell->uiDisplay()); }
    // A seamless window by row id, or by "<endpoint name>/<title substring>" (ids are session uuids).
    QString windowRow(const QString& spec) const {
        const int slash = static_cast<int>(spec.indexOf(QLatin1Char('/')));
        if (slash > 0)
            for (const QVariantMap& w : m_backend->remoteWindows()->rows())
                if (m_backend->endpoint(w.value(QStringLiteral("endpointId")).toString())
                            .value(QStringLiteral("name"))
                            .toString() == spec.left(slash) &&
                    w.value(QStringLiteral("title")).toString().contains(spec.mid(slash + 1), Qt::CaseInsensitive))
                    return w.value(QStringLiteral("id")).toString();
        return spec;
    }
    // A desktop-mode window by id or by a case-insensitive part of its title.
    QString desktopWindow(const QString& spec) const {
        if (!m_desktop->windows()->byId(spec).isEmpty())
            return spec;
        for (const QVariantMap& w : m_desktop->windows()->rows())
            if (w.value(QStringLiteral("title")).toString().contains(spec, Qt::CaseInsensitive))
                return w.value(QStringLiteral("id")).toString();
        return {};
    }
    QStringList m_steps;
    ShellBackend* m_backend;
    WorkspaceController* m_workspace;
    ShellController* m_shell;
    WindowManager* m_windows;
    DesktopController* m_desktop;
    std::function<void()> m_done;
    QByteArray m_input;
    bool m_streaming = false, m_idle = false;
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

    // Latency (docs/performance/latency.md): Qt delays every requestUpdate() by QT_QPA_UPDATE_IDLE_TIME (5 ms)
    // on platforms without frame callbacks (xcb without _NET_WM_FRAME_DRAWN); remote frames are drawn at once.
    if (qEnvironmentVariableIsEmpty("QT_QPA_UPDATE_IDLE_TIME"))
        qputenv("QT_QPA_UPDATE_IDLE_TIME", "0");
    // REMOTEWM_PRESENT=low-latency: swap interval 0 (no vsync wait in the render thread; the compositor still
    // composes tear-free on Wayland and composited X11). Opt-in until measured on real displays.
    if (qgetenv("REMOTEWM_PRESENT") == "low-latency") {
        QSurfaceFormat fmt = QSurfaceFormat::defaultFormat();
        fmt.setSwapInterval(0);
        QSurfaceFormat::setDefaultFormat(fmt);
    }

    // QApplication (not QGuiApplication) for the tray icon's menu (Qt Widgets); the UI itself is Qt Quick.
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("remotewm-shell"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));
    // Wayland app_id / X11 WM_CLASS = the desktop file id: the compositor shows the right icon and name, and the
    // portals attribute requests (the global Leader) to io.remotewm.Shell.
    QGuiApplication::setDesktopFileName(QString::fromLatin1(DesktopIntegration::kAppId));
    QGuiApplication::setWindowIcon(QIcon::fromTheme(QString::fromLatin1(DesktopIntegration::kAppId)));
    // REMOTEWM_LATENCY_STATS=1: per-frame relay/render/total latency summary every 10 s (docs/performance/latency.md).
    if (qgetenv("REMOTEWM_LATENCY_STATS") == "1") {
        auto* t = new QTimer(&app);
        QObject::connect(t, &QTimer::timeout, [] {
            remotewm::log::info("render", "frame_latency",
                                {{"summary", remotewm::render::FrameLatencyStats::instance().summary()}});
        });
        t->start(10000);
    }
    remotewm::log::setProcessName("remotewm-shell");
    ProblemReporter::installLogRing();  // "Report a problem" bundles the recent lines

    QCommandLineParser cli;
    cli.setApplicationDescription(QStringLiteral("RemoteWM"));
    cli.addHelpOption();
    cli.addVersionOption();
    const auto opt = [](const char* name, const char* help, const char* value = nullptr, const char* def = nullptr) {
        return value ? QCommandLineOption(QString::fromLatin1(name), QString::fromUtf8(help),
                                          QString::fromLatin1(value), def ? QString::fromLatin1(def) : QString())
                     : QCommandLineOption(QString::fromLatin1(name), QString::fromUtf8(help));
    };
    QCommandLineOption demoOpt = opt("demo", "Run against the built-in demo backend (no remotewm-core needed).");
    QCommandLineOption shotOpt =
        opt("screenshot",
            "Render headlessly, write a PNG of every shell window composed at its display position, and exit.", "png");
    QCommandLineOption afterOpt = opt("after-ms", "Delay before the script/screenshot (default 600).", "ms", "600");
    QCommandLineOption scriptOpt =
        opt("script",
            "Steps separated by ';': leader | key <seq> | hold <seq> | release <seq> | text "
            "<chars> | type <text> | typefile <path> | clip <text> | click <x> <y> | move <x> <y> | "
            "press <x> <y> | dragto <x> <y> | release <x> <y> | "
            "cmd <id> [k=v] | display <n> | topology <name|file> | activate <window> | "
            "window <window> <action> [x y w h] | wpointer <window> <move|press|release> "
            "<x> <y> | dwin <window> <activate|minimise|restore|maximise|close|ontop|"
            "sticky|move X Y|resize W H|snap SLOT|desktop N|otherfocus|othermax> | "
            "shot <png> | state [label] | echo <marker> | wait <ms>. "
            "'-' reads steps from standard input line by line while the shell runs.",
            "script");
    QCommandLineOption sizeOpt = opt("size",
                                     "Size WxH of the primary display's window (windowed mode), or of the headless "
                                     "display for screenshots (default 2560x1080).",
                                     "WxH");
    QCommandLineOption leaderOpt = opt("leader", "Leader chord, e.g. Ctrl+Space (default) or F13.", "chord");
    const auto agentEndpoint =
        opt("agent-endpoint", "Allow MCP observation of this endpoint UUID (repeatable).", "uuid");
    const auto agentControl = opt("agent-control", "Permit agent input, connect, window actions and app launch.");
    const auto agentTransfers = opt("agent-transfers", "Permit agent file retrieval, relay and cancellation.");
    const auto agentShare = opt("agent-share", "Additionally permit uploads from this folder.", "directory");
    QCommandLineOption socketOpt =
        opt("socket", "remotewm-core socket path (default: $REMOTEWM_CORE_SOCKET or the runtime dir).", "path");
    QCommandLineOption ringOpt = opt(
        "demo-ring", "With --demo: show this shared-memory frame ring in the first tile (renderer test).", "shm-name");
    QCommandLineOption windowedOpt = opt("windowed", "Start windowed even if fullscreen was saved.");
    QCommandLineOption immersiveOpt = opt("immersive", "Start in fullscreen Desktop mode.");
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
    QCommandLineOption configOpt =
        opt("config",
            "Shell settings file (default: $XDG_CONFIG_HOME/remotewm/shell.json; not used with "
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
    QCommandLineOption modeOpt = opt("mode",
                                     "Display mode: desktop (Window mode: a window manager whose windows are remote "
                                     "application windows, agentless endpoints as virtual desktops; ADR 0010/0011) or "
                                     "tiles (the tile workspace). Default: the mode used last, else desktop. <Leader> "
                                     "Shift+D switches at run time.",
                                     "desktop|tiles");
    QCommandLineOption onboardingOpt = opt("onboarding", "Open the setup (Leader key, first machine, clipboard).");
    QCommandLineOption reportOpt = opt("report-problem", "Open \"Report a problem\" (bundle logs for a bug report).");
    QCommandLineOption openOpt = opt("open", "Choose a Host destination for a local file or web link.", "file-or-url");
    QCommandLineOption noTrayOpt = opt("no-tray", "No system tray icon.");
    QCommandLineOption newInstanceOpt =
        opt("new-instance", "Run even when another remotewm-shell of this user is running (tests).");
    cli.addOptions({agentEndpoint, agentControl, agentTransfers, agentShare});
    cli.addOptions({windowedOpt, immersiveOpt, modeOpt,     demoOpt,   shotOpt,       afterOpt,  scriptOpt,    sizeOpt,
                    leaderOpt,   socketOpt, ringOpt,       fullOpt,   displaysOpt,  topologyOpt,
                    debounceOpt, configOpt, contrastOpt,   motionOpt, textScaleOpt, hoverOpt,
                    grabOpt,     noGrabOpt, onboardingOpt, reportOpt, noTrayOpt,    newInstanceOpt, openOpt});
    cli.process(app);
    // An ordinary interactive start (not the demo, a screenshot or a scripted test run) is the user's desktop app.
    const bool interactive = !cli.isSet(demoOpt) && !screenshotMode && !cli.isSet(scriptOpt);
    const auto openCommand = OpenWith::commandFor(cli.value(openOpt));
    if (cli.isSet(openOpt) && (!interactive || openCommand.isEmpty() || cli.values(openOpt).size() != 1 ||
                               !cli.positionalArguments().isEmpty())) {
        std::fprintf(stderr, "Expected a single absolute file path or HTTP(S) link for --open.\n");
        return 2;
    }
    AgentServer::Grants grants;
    for (const auto& value : cli.values(agentEndpoint)) {
        const auto id = remotewm::shell::parseUuid(value);
        if (!id || remotewm::shell::idString(*id) != value.toLower()) {
            std::fprintf(stderr, "Use a full --agent-endpoint UUID from remotewm --json endpoint list.\n");
            return 2;
        }
        grants.endpoints.insert(value.toLower());
    }
    grants.control = cli.isSet(agentControl);
    grants.transfers = cli.isSet(agentTransfers);
    if (cli.isSet(agentShare)) {
        const QDir share(cli.value(agentShare));
        grants.share = share.canonicalPath();
        if (!grants.transfers || !share.isAbsolute() || !share.exists() || grants.share.isEmpty() ||
            QDir(grants.share).isRoot()) {
            std::fprintf(stderr, "--agent-share requires --agent-transfers and an absolute, non-root directory.\n");
            return 2;
        }
    }
    if (grants.endpoints.isEmpty() && (grants.control || grants.transfers)) {
        std::fprintf(stderr, "Agent permissions require at least one --agent-endpoint.\n");
        return 2;
    }
    DesktopIntegration desktopIntegration;
    if (interactive && !cli.isSet(newInstanceOpt)) {
        const QString forward = !openCommand.isEmpty() ? openCommand
                                : cli.isSet(onboardingOpt) ? QStringLiteral("onboarding.open")
                                : cli.isSet(reportOpt)   ? QStringLiteral("support.report")
                                                         : QString();
        if (!desktopIntegration.claimInstance(forward)) {
            if (!grants.endpoints.isEmpty()) {
                std::fprintf(stderr, "Quit the running shell before starting it with agent permissions.\n");
                return 2;
            }
            std::fprintf(stderr, "remotewm-shell: already running; asked it to %s\n",
                         forward.isEmpty() ? "come to the front" : "handle the request");
            return 0;
        }
    }

    QSize size = screenshotMode ? QSize(2560, 1080) : QSize();
    if (cli.isSet(sizeOpt)) {
        const QStringList wh = cli.value(sizeOpt).toLower().split(QLatin1Char('x'));
        if (wh.size() == 2)
            size = QSize(qBound(640, wh[0].toInt(), 7680), qBound(400, wh[1].toInt(), 4320));
    }

    // Display arrangement: simulated (named / file / headless single display) or the real screens.
    std::optional<remotewm::layout::Topology> simulated;
    if (cli.isSet(topologyOpt)) {
        QString error;
        simulated = loadTopology(cli.value(topologyOpt), &error);
        if (!simulated) {
            std::fprintf(stderr, "remotewm-shell: --topology: %s\n", qPrintable(error));
            return 2;
        }
    } else if (screenshotMode && QGuiApplication::screens().size() <= 1) {
        remotewm::layout::DisplayInfo d;
        d.connector = "HEADLESS-1";
        d.vendor = "RemoteWM";
        d.product = "Headless";
        d.name = "Headless";
        d.logical = {0, 0, static_cast<double>(size.width()), static_cast<double>(size.height())};
        d.pixels = {size.width(), size.height()};
        d.primary = true;
        simulated = remotewm::layout::Topology{{d}};
    }

    remotewm::render::registerQmlTypes();
    const bool demo = cli.isSet(demoOpt);
    std::unique_ptr<ShellBackend> backendOwner;
    if (demo)
        backendOwner = std::make_unique<DemoBackend>(
            simulated ? *simulated
                      : WindowManager::topologyFromScreens(cli.value(displaysOpt) == QLatin1String("primary")));
    else
        backendOwner = std::make_unique<CoreBackend>(cli.value(socketOpt));
    ShellBackend& backend = *backendOwner;
    std::shared_ptr<remotewm::render::ShmFrameSource> demoRing;
    QTimer demoRingPoll;
    if (demo && cli.isSet(ringOpt)) {
        std::string err;
        demoRing = remotewm::render::ShmFrameSource::open(cli.value(ringOpt).toStdString(), &err);
        if (!demoRing) {
            std::fprintf(stderr, "remotewm-shell: cannot open ring: %s\n", err.c_str());
            return 2;
        }
        remotewm::render::FrameSourceRegistry::instance()->add(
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

    if (auto* core = qobject_cast<CoreBackend*>(&backend)) {
        core->setLocalClipboardOffers(settings.localClipboardOffers());
        core->setNewEndpointClipboard(settings.newEndpointClipboard());
        QObject::connect(&settings, &ShellSettings::changed, core, [core, &settings] {
            core->setLocalClipboardOffers(settings.localClipboardOffers());
            core->setNewEndpointClipboard(settings.newEndpointClipboard());
        });
    }
    WorkspaceController workspace(&backend, &settings);
    workspace.setDebounce(remotewm::layout::DebounceConfig{
        std::chrono::milliseconds(qBound(0, cli.value(debounceOpt).toInt(), 10000)),
        std::chrono::milliseconds(std::max(6000, 4 * qBound(0, cli.value(debounceOpt).toInt(), 10000)))});
    QObject::connect(&workspace, &WorkspaceController::notification, &backend, &ShellBackend::notification);
    ShellController shell(&backend, &workspace, &settings);
    if (cli.isSet(windowedOpt) && (cli.isSet(fullOpt) || cli.isSet(immersiveOpt))) {
        std::fprintf(stderr, "remotewm-shell: --windowed conflicts with --fullscreen and --immersive\n");
        return 2;
    }
    const bool immersive = cli.isSet(immersiveOpt) || (!cli.isSet(windowedOpt) && settings.immersive());
    shell.setFullscreen(!cli.isSet(windowedOpt) && (immersive || cli.isSet(fullOpt) || settings.fullscreen()));
    QObject::connect(&shell, &ShellController::fullscreenChanged, &settings,
                     [&settings, &shell] { settings.setFullscreen(shell.fullscreen()); });
    if (cli.isSet(leaderOpt)) {
        const QKeySequence seq = QKeySequence::fromString(cli.value(leaderOpt), QKeySequence::PortableText);
        const in::KeyChord chord =
            seq.count() == 1 ? remotewm::shell::chordFromQt(seq[0].key(), seq[0].keyboardModifiers()) : in::KeyChord{};
        if (chord.key == in::kNoUsage || ShellController::reservedChord(chord)) {
            std::fprintf(stderr, "remotewm-shell: invalid --leader chord\n");
            return 2;
        }
        shell.setLeaderChord(chord);
    } else if (!settings.leader().isEmpty() && !shell.setLeaderSequence(settings.leader())) {
        std::fprintf(stderr, "remotewm-shell: ignoring the saved Leader '%s' (not a usable key)\n",
                     qPrintable(settings.leader()));
    }
    // --mode wins; otherwise the mode used last (shell settings), else desktop mode. Screenshots and the demo
    // keep no settings file, so without --mode they start in desktop mode too.
    const QString mode = cli.isSet(modeOpt)                  ? cli.value(modeOpt).toLower()
                         : immersive                          ? QStringLiteral("desktop")
                         : !settings.displayMode().isEmpty() ? settings.displayMode()
                                                             : QStringLiteral("desktop");
    if (mode != QLatin1String("tiles") && mode != QLatin1String("desktop")) {
        std::fprintf(stderr, "remotewm-shell: --mode must be tiles or desktop\n");
        return 2;
    }
    if (auto* demoBackend = qobject_cast<DemoBackend*>(&backend)) {
        // The demo has one set of synthetic windows per mode (connected first: the controller reads them).
        if (screenshotMode)
            demoBackend->setAutonomous(false);  // deterministic pictures: the second client only moves when told
        demoBackend->seedDesktopDemo();
        QObject::connect(&shell, &ShellController::modeChanged, demoBackend,
                         [demoBackend, &shell] { demoBackend->setDesktopDemo(shell.desktopMode()); });
    }
    DesktopController desktop(&backend, &workspace, &shell);
    TransferController transfers(&backend);  // file drag and drop (ADR 0012)
    OpenWith openWith(backend, transfers);
    shell.setFilePasteHandler([&transfers](const QString& window) { return transfers.offerFilePaste(window); });
    transfers.setDesktopNotifications(!screenshotMode);
    shell.setMode(mode);
    QObject::connect(&shell, &ShellController::modeChanged, &settings,
                     [&settings, &shell] { settings.setDisplayMode(shell.mode()); });
    remotewm::shell::QtInputPlatformAdapter adapter(shell.fullscreen());
    // Host shortcuts (Alt+Tab, Meta, Alt+F4) reach a focused remote: on Wayland the compositor decides per window
    // (keyboard-shortcuts-inhibit; KWin grants it, and its own escape shortcut stays), so it is requested in windowed
    // mode too. On X11 only in full-screen mode: there it is a real keyboard grab. Windows (ADR 0016): the low-level
    // hook only acts while the shell's own window is the foreground window, so windowed mode too.
    const bool waylandSession = QGuiApplication::platformName().startsWith(QLatin1String("wayland"));
    const bool windowsSession = QGuiApplication::platformName() == QLatin1String("windows");
    shell.setPlatformAdapter(
        &adapter, cli.isSet(grabOpt) || ((waylandSession || windowsSession) && !screenshotMode), cli.isSet(noGrabOpt));
    shell.setFollowWindowActivation(!screenshotMode);
    app.installEventFilter(&shell);

    AgentServer agents(shell, desktop, grants);
    if (!grants.endpoints.isEmpty() && !agents.listen(cli.value(socketOpt))) {
        std::fprintf(stderr, "Could not start the private agent interface. Check for another enabled shell.\n");
        return 3;
    }
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("agentServer"), &agents);
    engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
    engine.rootContext()->setContextProperty(QStringLiteral("workspace"), &workspace);
    engine.rootContext()->setContextProperty(QStringLiteral("shell"), &shell);
    engine.rootContext()->setContextProperty(QStringLiteral("desktop"), &desktop);
    engine.rootContext()->setContextProperty(QStringLiteral("openWith"), &openWith);
    engine.rootContext()->setContextProperty(QStringLiteral("transfers"), &transfers);
    DesktopController::installImageProvider(&engine);
    engine.rootContext()->setContextProperty(QStringLiteral("settings"), &settings);
    engine.rootContext()->setContextProperty(QStringLiteral("headless"), screenshotMode);
    // Resolve one scheme for shell chrome and optional per-launch hints.
    if (auto* theme = engine.singletonInstance<QObject*>("RemoteWM.Shell", "Theme")) {
        const auto apply = [theme, &settings, core = qobject_cast<CoreBackend*>(&backend)] {
            bool light = settings.colourScheme() == QLatin1String("light");
            if (settings.colourScheme() == QLatin1String("system")) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
                const auto scheme = QGuiApplication::styleHints()->colorScheme();
                light = scheme == Qt::ColorScheme::Light ||
                        (scheme == Qt::ColorScheme::Unknown && QGuiApplication::palette().window().color().lightness() > 127);
#else
                light = QGuiApplication::palette().window().color().lightness() > 127;
#endif
            }
            if (core)
                core->setLaunchLightTheme(settings.matchAppTheme() ? std::optional<bool>(light) : std::nullopt);
            theme->setProperty("light", light);
            theme->setProperty("accent", settings.accent());
            theme->setProperty("highContrast", settings.highContrast());
            theme->setProperty("reducedMotion", settings.reducedMotion());
            theme->setProperty("textScale", settings.textScale());
            theme->setProperty("largeTargetOverlay", settings.largeTargetOverlay());
        };
        apply();
        QObject::connect(&settings, &ShellSettings::changed, theme, apply);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
        QObject::connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, theme, apply);
#endif
    }

    WindowManager::Options wopts;
    wopts.primaryOnly = cli.value(displaysOpt) == QLatin1String("primary");
    wopts.size = size;
    wopts.fill = screenshotMode;
    // ---- desktop integration: report a problem, setup, global Leader, notifications, tray, core service ----
    ProblemReporter::Sources reportSources;
    WindowManager* windowsPtr = nullptr;  // the windows are created below, after these context properties
    reportSources.screenshot = [&windowsPtr] { return windowsPtr ? windowsPtr->grabAll() : QImage(); };
    reportSources.shellState = [&] {
        QJsonObject o = windowsPtr ? stateJson(backend, workspace, shell, *windowsPtr) : QJsonObject();
        QJsonArray eps;
        for (const QVariantMap& e : backend.endpoints()->rows())
            eps.push_back(QJsonObject{{"name", e.value("name").toString()},
                                      {"kind", e.value("kind").toString()},
                                      {"protocol", e.value("protocol").toString()},
                                      {"sessionMode", e.value("sessionMode").toString()},
                                      {"trustZone", e.value("trustZone").toString()},
                                      {"state", e.value("state").toString()},
                                      {"stateDetail", e.value("stateDetail").toString()},
                                      {"freshness", e.value("freshness").toString()},
                                      {"latencyMs", e.value("latencyMs").toInt()},
                                      {"seamless", e.value("seamlessMode").toString()}});
        o.insert(QStringLiteral("endpoints"), eps);
        o.insert(QStringLiteral("coreState"), backend.coreState());
        o.insert(QStringLiteral("mode"), shell.mode());
        o.insert(QStringLiteral("leader"), shell.leaderSequence());
        return o;
    };
    reportSources.versions = [&] {
        QJsonArray screens;
        for (QScreen* sc : QGuiApplication::screens())
            screens.push_back(QJsonObject{{"name", sc->name()},
                                          {"geometry", QStringLiteral("%1,%2 %3x%4")
                                                           .arg(sc->geometry().x())
                                                           .arg(sc->geometry().y())
                                                           .arg(sc->geometry().width())
                                                           .arg(sc->geometry().height())},
                                          {"devicePixelRatio", sc->devicePixelRatio()},
                                          {"refreshRate", sc->refreshRate()}});
        return QJsonObject{{"shell", QCoreApplication::applicationVersion()},
                           {"qt", QString::fromLatin1(qVersion())},
                           {"qpa", QGuiApplication::platformName()},
                           {"os", QSysInfo::prettyProductName()},
                           {"kernel", QSysInfo::kernelVersion()},
                           {"desktop", qEnvironmentVariable("XDG_CURRENT_DESKTOP")},
                           {"sessionType", qEnvironmentVariable("XDG_SESSION_TYPE")},
                           {"globalLeader", desktopIntegration.globalLeaderState()},
                           {"inputCapabilities", QJsonArray::fromStringList(shell.inputDisclosure())},
                           {"screens", screens}};
    };
    reportSources.redactions = [&backend](bool includeNames) {
        std::vector<std::pair<QString, QString>> out;
        int n = 0;
        for (const QVariantMap& e : backend.endpoints()->rows()) {
            const QString alias = QStringLiteral("endpoint-%1").arg(++n);
            const QVariantMap spec = backend.endpointSpec(e.value(QStringLiteral("id")).toString());
            if (!includeNames) {
                out.emplace_back(e.value(QStringLiteral("name")).toString(), alias);
                out.emplace_back(e.value(QStringLiteral("alias")).toString(), alias);
            }
            out.emplace_back(spec.value(QStringLiteral("host")).toString(), alias + QStringLiteral("-address"));
            out.emplace_back(e.value(QStringLiteral("address")).toString(), alias + QStringLiteral("-address"));
            out.emplace_back(spec.value(QStringLiteral("username")).toString(), QStringLiteral("user"));
            out.emplace_back(spec.value(QStringLiteral("gatewayHost")).toString(), alias + QStringLiteral("-gateway"));
        }
        out.emplace_back(QDir::homePath(), QStringLiteral("~"));
        out.emplace_back(qEnvironmentVariable("USER"), QStringLiteral("user"));
        return out;
    };
    reportSources.cliPath = QCoreApplication::applicationDirPath() + QStringLiteral("/remotewm");
#ifdef _WIN32
    reportSources.cliPath += QStringLiteral(".exe");
#endif
    reportSources.coreSocket = cli.value(socketOpt);
    ProblemReporter reporter(reportSources);
    OnboardingController onboarding(&backend);
    engine.rootContext()->setContextProperty(QStringLiteral("reporter"), &reporter);
    engine.rootContext()->setContextProperty(QStringLiteral("onboarding"), &onboarding);
    engine.rootContext()->setContextProperty(QStringLiteral("desktopIntegration"), &desktopIntegration);

    WindowManager windows(&engine, &workspace, &shell, wopts);
    windowsPtr = &windows;

    auto raiseWindows = [&windows, &shell](const QString& activationToken = QString()) {
        const QList<QQuickWindow*> list = windows.displayWindows();
        for (QQuickWindow* w : list) {
            if (!w->isVisible())
                w->show();
            if (w->windowStates() & Qt::WindowMinimized)
                w->setWindowStates(w->windowStates() & ~Qt::WindowMinimized);
        }
        QQuickWindow* w = windows.windowForDisplay(shell.uiDisplay());
        if (!w && !list.isEmpty())
            w = list.first();
        if (w) {
            // Wayland: an xdg-activation token (from the portal that delivered the shortcut) lets the compositor
            // focus the window without counting it as focus stealing; Qt reads it from the environment once.
            if (!activationToken.isEmpty())
                qputenv("XDG_ACTIVATION_TOKEN", activationToken.toUtf8());
            w->raise();
            w->requestActivate();
        }
    };
    QObject::connect(&desktopIntegration, &DesktopIntegration::commandRequested, &app,
                     [&raiseWindows, &shell, &openWith](const QString& command) {
                         if (command.startsWith(QStringLiteral("open:"))) {
                             openWith.present(command);
                             return;
                         }
                         raiseWindows();
                         if (!command.isEmpty())
                             shell.invoke(command);
                     });
    if (interactive) {
        if (!openCommand.isEmpty())
            QTimer::singleShot(0, &openWith, [&openWith, openCommand] { openWith.present(openCommand); });
        // Global Leader: works while RemoteWM is in the background (KDE, GNOME 48+ and others with the portal).
        const auto bindGlobal = [&desktopIntegration, &shell, &settings, &adapter] {
            // Not before the user chose a Leader (or finished the setup): the desktop asks to confirm the shortcut,
            // which should not be the very first thing a new user sees.
            const bool chosen = settings.onboardingDone() >= 1 || !settings.leader().isEmpty();
            if (settings.globalLeader() && chosen)
                desktopIntegration.bindGlobalLeader(shell.leaderSequence(),
                                                    QStringLiteral("RemoteWM Leader (command prefix; brings RemoteWM "
                                                                   "to the front when it is in the background)"));
            else
                desktopIntegration.unbindGlobalLeader();
            adapter.setGlobalShortcutState(desktopIntegration.globalLeaderState());
        };
        bindGlobal();
        QObject::connect(&shell, &ShellController::leaderConfigChanged, &desktopIntegration, bindGlobal);
        QObject::connect(&settings, &ShellSettings::changed, &desktopIntegration, bindGlobal);
        QObject::connect(&desktopIntegration, &DesktopIntegration::changed, &shell, [&] {
            adapter.setGlobalShortcutState(desktopIntegration.globalLeaderState());
            emit shell.inputOwnerChanged();  // the disclosure lines changed
        });
        QObject::connect(&desktopIntegration, &DesktopIntegration::globalLeaderActivated, &shell,
                         [&raiseWindows, &shell, &desktopIntegration](const QString& token) {
                             if (QGuiApplication::applicationState() != Qt::ApplicationActive) {
                                 raiseWindows(token);
                                 // Plasma's portal sends no activation token: KWin would keep the other
                                 // application focused (and the next key would go there), so ask KWin directly.
                                 if (token.isEmpty())
                                     desktopIntegration.activateOwnWindowOnKWin();
                             }
                             shell.globalLeaderPressed();
                         });
        // Problems while RemoteWM is in the background reach the desktop's notifications too.
        QObject::connect(&backend, &ShellBackend::notification, &desktopIntegration,
                         [&desktopIntegration](const QString& level, const QString& title, const QString& body) {
                             if ((level == QLatin1String("error") || level == QLatin1String("warn")) &&
                                 QGuiApplication::applicationState() != Qt::ApplicationActive)
                                 desktopIntegration.notify(level, title, body);
                         });
        transfers.setDesktopNotifier([&desktopIntegration](const QString& title, const QString& body) {
            desktopIntegration.notify(QStringLiteral("info"), title, body);
        });
        // Packaged installs run core as a systemd user service; start it if this login has none yet.
        if (qobject_cast<CoreBackend*>(&backend) && !cli.isSet(socketOpt))
            QTimer::singleShot(1500, &desktopIntegration, [&backend, &desktopIntegration] {
                if (backend.coreState() != QLatin1String("connected"))
                    desktopIntegration.startCoreService();
            });
    }
    std::unique_ptr<TrayIcon> tray;
    if (interactive && settings.trayIcon() && !cli.isSet(noTrayOpt)) {
        tray = std::make_unique<TrayIcon>(&backend, &shell, [&raiseWindows] { raiseWindows(); });
        if (tray->available()) {
            tray->setVisible(true);
            QApplication::setQuitOnLastWindowClosed(false);  // closing the window keeps RemoteWM in the tray
        }
    }

    if (!windows.start(simulated)) {
        std::fprintf(stderr, "remotewm-shell: cannot create the shell windows: %s\n", qPrintable(windows.lastError()));
        return 3;
    }
    if (interactive && (cli.isSet(onboardingOpt) || settings.onboardingDone() < 1))
        QTimer::singleShot(300, &shell, [&shell] { shell.invoke(QStringLiteral("onboarding.open")); });
    else if (cli.isSet(reportOpt))
        QTimer::singleShot(300, &shell, [&shell] { shell.invoke(QStringLiteral("support.report")); });

    if (screenshotMode) {
        const QString out = cli.value(shotOpt);
        QStringList steps = cli.value(scriptOpt).split(QLatin1Char(';'), Qt::SkipEmptyParts);
        if (cli.value(scriptOpt).trimmed() == QLatin1String("-"))
            steps.clear();
        auto* runner = new ScriptRunner(steps, &backend, &workspace, &shell, &windows, &desktop, [&windows, out] {
            QTimer::singleShot(250, qApp, [&windows, out] {
                const QImage img = windows.grabAll();
                const bool ok = !img.isNull() && img.save(out);
                if (!ok)
                    std::fprintf(stderr, "remotewm-shell: failed to write %s\n", qPrintable(out));
                QCoreApplication::exit(ok ? 0 : 4);
            });
        });
        runner->setParent(&app);
        if (cli.value(scriptOpt).trimmed() == QLatin1String("-"))
            runner->readFromStdin();
        QTimer::singleShot(std::max(0, cli.value(afterOpt).toInt()), runner, [runner] { runner->next(); });
    } else if (cli.isSet(scriptOpt)) {
        // Interactive run with a script (integration tests under a real display server): runs once, keeps going.
        QStringList steps = cli.value(scriptOpt).split(QLatin1Char(';'), Qt::SkipEmptyParts);
        if (cli.value(scriptOpt).trimmed() == QLatin1String("-"))
            steps.clear();
        auto* runner = new ScriptRunner(steps, &backend, &workspace, &shell, &windows, &desktop, [] {});
        runner->setParent(&app);
        if (cli.value(scriptOpt).trimmed() == QLatin1String("-"))
            runner->readFromStdin();
        QTimer::singleShot(std::max(0, cli.value(afterOpt).toInt()), runner, [runner] { runner->next(); });
    }
    return app.exec();
}
