#include "window_manager.h"

#include <QGuiApplication>
#include <QPainter>
#include <QQmlContext>
#include <QScreen>
#include <QTimer>
#include <algorithm>
#include <cmath>

#include "remotewm/base/log.h"

namespace L = remotewm::layout;

namespace {
// Fractional scaling (KWin 125 %, 150 %): QScreen::devicePixelRatio() is the output's integer wl_output scale (2),
// while a window on it renders at the real factor (1.25, wp_fractional_scale). The real factor is learnt from the
// display windows and used for the topology (pixel sizes of tiles, one-off remote resizes). Keyed by screen name.
QHash<QString, double>& windowScales() {
    static QHash<QString, double> scales;
    return scales;
}

QString S(const char* s) {
    return QString::fromUtf8(s);
}
}  // namespace

WindowManager::WindowManager(QQmlEngine* engine, WorkspaceController* workspace, ShellController* shell,
                             Options options, QObject* parent)
    : QObject(parent),
      m_engine(engine),
      m_workspace(workspace),
      m_shell(shell),
      m_options(options),
      m_component(engine),
      m_desktopComponent(engine) {
    m_component.loadFromModule("RemoteWM.Shell", "DisplayWindow");
    m_desktop = shell->desktopMode();
    connect(workspace, &WorkspaceController::topologyApplied, this, &WindowManager::syncWindows);
    connect(shell, &ShellController::fullscreenChanged, this, &WindowManager::applyFullscreen);
    connect(shell, &ShellController::returnToHost, this, [] {
        for (QWindow* window : QGuiApplication::topLevelWindows())
            if (window->isVisible() && (window->property("remotewmDisplayIndex").isValid() ||
                                        window->property("remotewmWindowId").isValid()))
                window->showMinimized();
    });
    connect(shell, &ShellController::modeChanged, this, &WindowManager::modeChanged);
}

WindowManager::~WindowManager() {
    delete m_seamlessHost;
    for (Entry& e : m_entries)
        delete e.window;
}

L::Topology WindowManager::topologyFromScreens(bool primaryOnly) {
    L::Topology t;
    const QScreen* primary = QGuiApplication::primaryScreen();
    const QList<QScreen*> siblings = primary ? primary->virtualSiblings() : QList<QScreen*>{};
    for (QScreen* s : QGuiApplication::screens()) {
        if (primaryOnly && s != primary)
            continue;
        // Independent X screens ("Zaphod" mode) each have their own coordinate space starting at 0,0; the workspace
        // coordinate space needs one virtual desktop. Only the primary screen's virtual desktop takes part.
        if (!siblings.isEmpty() && !siblings.contains(s)) {
            static bool warned = false;
            if (!warned)
                remotewm::log::warn("shell.windows", "screen_ignored",
                                    {{"reason", "separate X screen outside the primary virtual desktop"},
                                     {"name", s->name().left(64).toStdString()}});
            warned = true;
            continue;
        }
        const QRect g = s->geometry();
        if (g.width() < 64 || g.height() < 64)
            continue;  // placeholder screens while a dock re-enumerates
        L::DisplayInfo d;
        d.connector = s->name().left(128).toStdString();
        d.vendor = s->manufacturer().left(128).toStdString();
        d.product = s->model().left(128).toStdString();
        d.serial = s->serialNumber().left(128).toStdString();
        d.name = (s->manufacturer().isEmpty() && s->model().isEmpty()
                      ? s->name()
                      : (s->manufacturer() + QLatin1Char(' ') + s->model()).trimmed())
                     .left(128)
                     .toStdString();
        d.logical = {static_cast<double>(g.x()), static_cast<double>(g.y()), static_cast<double>(g.width()),
                     static_cast<double>(g.height())};
        d.scale = s->devicePixelRatio() > 0 ? s->devicePixelRatio() : 1.0;
        if (const auto it = windowScales().constFind(s->name()); it != windowScales().constEnd())
            d.scale = *it;
        d.pixels = {static_cast<std::int32_t>(std::lround(g.width() * d.scale)),
                    static_cast<std::int32_t>(std::lround(g.height() * d.scale))};
        const int angle = s->angleBetween(s->nativeOrientation(), s->orientation());
        d.rotation = angle == 90    ? L::Rotation::R90
                     : angle == 180 ? L::Rotation::R180
                     : angle == 270 ? L::Rotation::R270
                                    : L::Rotation::R0;
        d.primary = s == primary;
        d.internal = s->name().startsWith(QLatin1String("eDP")) || s->name().startsWith(QLatin1String("LVDS")) ||
                     s->name().startsWith(QLatin1String("DSI"));
        d.refreshHz = s->refreshRate() > 1 ? s->refreshRate() : 60.0;
        t.displays.push_back(std::move(d));
    }
    return t;
}

QString WindowManager::displayKey(const L::DisplayInfo& d) {
    return QString::fromStdString(d.connector + "|" + d.identity());
}

void WindowManager::watchScreen(QScreen* s) {
    connect(s, &QScreen::geometryChanged, this, &WindowManager::screensChanged, Qt::UniqueConnection);
    connect(s, &QScreen::logicalDotsPerInchChanged, this, &WindowManager::screensChanged, Qt::UniqueConnection);
    connect(s, &QScreen::orientationChanged, this, &WindowManager::screensChanged, Qt::UniqueConnection);
}

bool WindowManager::start(std::optional<L::Topology> simulated) {
    if (m_component.isError()) {
        m_error = m_component.errorString();
        return false;
    }
    m_simulated = simulated.has_value();
    m_started = true;
    if (!m_simulated) {
        auto* app = qGuiApp;
        connect(app, &QGuiApplication::screenAdded, this, [this](QScreen* s) {
            watchScreen(s);
            screensChanged();
        });
        connect(app, &QGuiApplication::screenRemoved, this, &WindowManager::screensChanged);
        connect(app, &QGuiApplication::primaryScreenChanged, this, &WindowManager::screensChanged);
        for (QScreen* s : QGuiApplication::screens())
            watchScreen(s);
    }
    const L::Topology t = m_simulated ? *simulated : topologyFromScreens(m_options.primaryOnly);
    if (t.displays.empty()) {
        m_error = S("no usable display");
        return false;
    }
    m_workspace->setInitialTopology(t);  // emits topologyApplied -> syncWindows
    if (m_entries.empty())
        return false;
    QQmlComponent host(m_engine);
    host.loadFromModule("RemoteWM.Shell", "SeamlessHost");
    m_seamlessHost = host.create(m_engine->rootContext());
    if (!m_seamlessHost) {
        m_error = host.errorString();
        return false;
    }
    return true;
}

void WindowManager::modeChanged() {
    if (m_shell->desktopMode() == m_desktop)
        return;
    m_desktop = m_shell->desktopMode();
    if (!m_started)
        return;  // start() creates the right kind
    // One surface per display either way; only the component differs. Sessions, layout and focus are untouched.
    for (Entry& e : m_entries)
        if (e.window) {
            e.window->hide();
            e.window->deleteLater();
        }
    m_entries.clear();
    syncWindows();
    if (m_entries.empty() && !m_fallingBack) {
        // The other mode's window cannot be created (broken QML): never leave the user without a window.
        m_fallingBack = true;
        remotewm::log::error("shell.windows", "mode_switch_failed", {{"reason", m_error.left(300).toStdString()}});
        emit m_shell->backend()->notification(S("error"), S("Display mode"),
                                              S("Cannot show that mode: ") + m_error.left(200));
        m_shell->setMode(m_desktop ? S("tiles") : S("desktop"));  // re-enters and rebuilds the previous kind
        m_fallingBack = false;
    }
}

void WindowManager::screensChanged() {
    if (m_simulated)
        return;
    const L::Topology t = topologyFromScreens(m_options.primaryOnly);
    if (t.displays.empty())
        return;  // every output gone for a moment: wait for the next event
    m_workspace->onDisplayChange(t);
}

void WindowManager::simulateDisplayChange(const L::Topology& t) {
    m_simulated = true;
    m_workspace->onDisplayChange(t);
}

QQuickWindow* WindowManager::createWindow(int displayIndex) {
    QQmlComponent& component = m_desktop ? m_desktopComponent : m_component;
    if (m_desktop && m_desktopComponent.status() == QQmlComponent::Null)
        m_desktopComponent.loadFromModule("RemoteWM.Shell", "DesktopWindow");
    QObject* obj = component.createWithInitialProperties(
        {{S("displayIndex"), displayIndex},
         {S("fullscreenMode"), m_options.fill || m_simulated}},
        m_engine->rootContext());
    auto* w = qobject_cast<QQuickWindow*>(obj);
    if (!w) {
        m_error = component.errorString();
        remotewm::log::error("shell.windows", "window_create_failed", {{"reason", m_error.left(300).toStdString()}});
        delete obj;
        return nullptr;
    }
    QQmlEngine::setObjectOwnership(w, QQmlEngine::CppOwnership);
    w->installEventFilter(this);
    return w;
}

bool WindowManager::eventFilter(QObject* watched, QEvent* event) {
    if (m_simulated || (event->type() != QEvent::DevicePixelRatioChange && event->type() != QEvent::Expose))
        return false;
    auto* w = qobject_cast<QQuickWindow*>(watched);
    if (!w || !w->screen() || !w->isExposed())
        return false;
    const QString name = w->screen()->name();
    const double dpr = w->devicePixelRatio();
    const double screenDpr = w->screen()->devicePixelRatio();
    const auto it = windowScales().constFind(name);
    const double known = it == windowScales().constEnd() ? screenDpr : *it;
    if (dpr > 0 && std::abs(dpr - known) > 0.01) {
        if (std::abs(dpr - screenDpr) > 0.01)
            windowScales().insert(name, dpr);
        else
            windowScales().remove(name);
        remotewm::log::info("shell.windows", "display_scale",
                            {{"screen", name.toStdString()}, {"window_scale", dpr}, {"screen_scale", screenDpr}});
        QTimer::singleShot(0, this, &WindowManager::screensChanged);  // re-derive the topology (debounced there)
    }
    return false;
}

void WindowManager::applyFullscreen() {
    if (m_simulated || m_options.fill)
        return;
    for (const auto& entry : m_entries) {
        auto* window = entry.window.data();
        if (!window)
            continue;
        const int index = window->property("displayIndex").toInt();
        if (m_shell->fullscreen()) {
            m_windowed.insert(entry.key, {window->geometry(), window->visibility() == QWindow::Maximized});
            // Qt removes decorations in fullscreen. Changing flags on a live window can recreate its surface.
            placeWindow(window, index, false);
        } else {
            const auto saved = m_windowed.take(entry.key);
            window->showNormal();
            if (saved.geometry.isValid())
                window->setGeometry(saved.geometry);
            placeWindow(window, index, !saved.geometry.isValid());
            if (saved.maximised)
                window->showMaximized();
        }
    }
}

void WindowManager::placeWindow(QQuickWindow* w, int displayIndex, bool fresh) {
    const L::DisplayInfo& d = m_workspace->topology().displays[static_cast<std::size_t>(displayIndex)];
    w->setProperty("displayIndex", displayIndex);
    w->setProperty("displayName", QString::fromStdString(d.connector.empty() ? d.name : d.connector));
    const QRect display(static_cast<int>(std::lround(d.logical.x)), static_cast<int>(std::lround(d.logical.y)),
                        static_cast<int>(std::lround(d.logical.w)), static_cast<int>(std::lround(d.logical.h)));
    QScreen* screen = nullptr;
    if (!m_simulated) {
        // The QScreen this display was built from: same connector and geometry, on the primary virtual desktop.
        const QScreen* primaryScreen = QGuiApplication::primaryScreen();
        const QList<QScreen*> candidates =
            primaryScreen ? primaryScreen->virtualSiblings() : QGuiApplication::screens();
        for (QScreen* s : candidates)
            if (!screen && s->name().toStdString() == d.connector && s->geometry() == display)
                screen = s;
        for (QScreen* s : candidates)
            if (!screen && s->name().toStdString() == d.connector)
                screen = s;  // geometry changed since the topology settled
    }
    if (screen && w->screen() != screen)
        w->setScreen(screen);
    const bool primary = displayIndex == m_workspace->topology().primaryIndex();
    if (m_simulated) {
        // Headless / development: the window stands in for the display.
        w->setGeometry(display);
        if (!w->isVisible())
            w->show();
    } else if (m_options.fill) {
        w->setGeometry(screen ? screen->geometry() : display);
        if (!w->isVisible())
            w->show();
    } else if (m_shell->fullscreen()) {
        if (fresh || !screen)
            w->setGeometry(screen ? screen->geometry() : display);
        if (w->visibility() != QWindow::FullScreen)
            w->showFullScreen();
    } else if (fresh) {
        const QRect avail = screen ? screen->availableGeometry() : display;
        QSize size = primary && m_options.size.isValid()
                         ? m_options.size
                         : QSize(static_cast<int>(avail.width() * 0.85), static_cast<int>(avail.height() * 0.85));
        size =
            size.boundedTo(avail.size()).expandedTo(QSize(std::min(800, avail.width()), std::min(450, avail.height())));
        w->setGeometry(QRect(avail.center() - QPoint(size.width() / 2, size.height() / 2), size));
        w->show();
    } else if (screen && !screen->geometry().intersects(w->geometry())) {
        // The display moved in the arrangement: keep the window on it.
        const QRect avail = screen->availableGeometry();
        const QSize size = w->size().boundedTo(avail.size());
        w->setGeometry(QRect(avail.center() - QPoint(size.width() / 2, size.height() / 2), size));
    }
    QMetaObject::invokeMethod(w, "reportStage");
}

void WindowManager::syncWindows() {
    const L::Topology& t = m_workspace->topology();
    std::vector<Entry> next;
    std::vector<bool> used(m_entries.size(), false);
    for (std::size_t i = 0; i < t.displays.size(); ++i) {
        const QString key = displayKey(t.displays[i]);
        Entry e{key, nullptr};
        bool fresh = false;
        for (std::size_t k = 0; k < m_entries.size(); ++k)
            if (!used[k] && m_entries[k].key == key && m_entries[k].window) {
                e.window = m_entries[k].window;
                used[k] = true;
                break;
            }
        if (!e.window) {
            e.window = createWindow(static_cast<int>(i));
            fresh = true;
        }
        if (!e.window)
            continue;
        placeWindow(e.window, static_cast<int>(i), fresh);
        next.push_back(e);
    }
    // Windows of displays that are gone. Sessions and the saved layout are untouched: only the view goes away.
    for (std::size_t k = 0; k < m_entries.size(); ++k)
        if (!used[k] && m_entries[k].window) {
            m_entries[k].window->hide();
            m_entries[k].window->deleteLater();
        }
    m_entries = std::move(next);
    remotewm::log::info(
        "shell.windows", "windows_synced",
        {{"displays", std::to_string(t.displays.size())}, {"windows", std::to_string(m_entries.size())}});
}

QList<QQuickWindow*> WindowManager::displayWindows() const {
    QList<QQuickWindow*> out;
    for (const Entry& e : m_entries)
        if (e.window)
            out.push_back(e.window);
    return out;
}

QQuickWindow* WindowManager::windowForDisplay(int displayIndex) const {
    for (const Entry& e : m_entries)
        if (e.window && e.window->property("displayIndex").toInt() == displayIndex)
            return e.window;
    return m_entries.empty() ? nullptr : m_entries.front().window.data();
}

QImage WindowManager::grabAll() const {
    QList<QQuickWindow*> windows;
    QRect bounds;
    for (QWindow* w : QGuiApplication::topLevelWindows()) {
        auto* qw = qobject_cast<QQuickWindow*>(w);
        if (!qw || !qw->isVisible() || qw->visibility() == QWindow::Minimized)
            continue;
        windows.push_back(qw);
        bounds = bounds.united(qw->geometry());
    }
    if (windows.isEmpty() || bounds.isEmpty() || bounds.width() > 32768 || bounds.height() > 16384)
        return {};
    // Display windows first, seamless windows above them.
    auto layer = [](QQuickWindow* w) {
        return w->property("remotewmDisplayIndex").isValid() ? 0 : w->property("remotewmPopup").toBool() ? 2 : 1;
    };
    std::stable_sort(windows.begin(), windows.end(),
                     [&](QQuickWindow* a, QQuickWindow* b) { return layer(a) < layer(b); });
    QImage canvas(bounds.size(), QImage::Format_ARGB32_Premultiplied);
    canvas.fill(QColor(0, 0, 0));
    QPainter p(&canvas);
    for (QQuickWindow* w : windows) {
        const QImage img = w->grabWindow();
        if (!img.isNull())
            p.drawImage(QRect(w->position() - bounds.topLeft(), w->size()), img);
    }
    return canvas;
}
