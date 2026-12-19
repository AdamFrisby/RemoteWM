#include "desktop_controller.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QKeySequence>
#include <QMutex>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <QQuickWindow>
#include <QRegion>
#include <QRegularExpression>
#include <QStandardPaths>
#include <algorithm>
#include <cmath>

#include "platform/app_shortcut.h"
#include "qt_input.h"
#include "remotewm/base/log.h"
#include "remotewm/render/frame_latency.h"
#include "remotewm/render/frame_source_registry.h"
#include "remotewm/render/remote_surface_item.h"

namespace D = remotewm::desktop;
namespace L = remotewm::layout;
namespace in = remotewm::input;

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
std::string str(const QString& s) {
    return s.toStdString();
}
QString qs(const std::string& s) {
    return QString::fromStdString(s);
}
QRectF toQRect(const D::Rect& r) {
    return QRectF(r.x, r.y, r.w, r.h);
}
constexpr int kMaxWindows = 512;  // rows come from endpoints: bound what is modelled

// Thumbnails for the software scene graph: frames are snapshotted on the GUI thread (frame sources are GUI-thread
// only) and handed to the image provider, which may run on a loader thread.
struct ThumbCache {
    QMutex mutex;
    QHash<QString, QImage> images;
};
ThumbCache& thumbCache() {
    static ThumbCache c;
    return c;
}
class WindowImageProvider final : public QQuickImageProvider {
public:
    WindowImageProvider() : QQuickImageProvider(QQuickImageProvider::Image) {}
    QImage requestImage(const QString& id, QSize* size, const QSize& requested) override {
        const QString key = id.section(QLatin1Char('?'), 0, 0);
        QImage img;
        {
            QMutexLocker lock(&thumbCache().mutex);
            img = thumbCache().images.value(key);
        }
        if (img.isNull()) {
            img = QImage(2, 2, QImage::Format_RGB32);
            img.fill(Qt::black);
        }
        if (requested.isValid() && !requested.isEmpty())
            img = img.scaled(requested, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        if (size)
            *size = img.size();
        return img;
    }
};

struct DefaultBinding {
    const char* keys;
    const char* command;
    const char* title;
    const char* argKey = nullptr;
    int arg = 0;
};
// KDE / Windows-like defaults. Data, not code: a "keymap" list in the desktop state replaces it.
const DefaultBinding kDefaultKeymap[] = {
    {"Alt+Tab", "desktop.switcher.next", "Switch window"},
    {"Alt+Shift+Tab", "desktop.switcher.previous", "Switch window (backwards)"},
    {"Alt+`", "desktop.switcher.sameapp", "Switch between windows of this application"},
    {"Meta+Tab", "desktop.overview", "Overview"},
    {"Meta+R", "desktop.launcher", "Run an application"},
    {"Meta+E", "desktop.files", "File manager on the active machine"},
    {"Ctrl+Shift+Esc", "desktop.machines", "Machine status and controls"},
    {"Meta+W", "desktop.overview", "Overview"},
    {"Meta+D", "desktop.show", "Show desktop"},
    {"Alt+F1", "desktop.launcher", "Application launcher"},
    {"Alt+F4", "desktop.window.close", "Close window"},
    {"Alt+F3", "desktop.window.menu", "Window menu"},
    {"Meta+Left", "desktop.window.snap.left", "Snap left"},
    {"Meta+Right", "desktop.window.snap.right", "Snap right"},
    {"Meta+Up", "desktop.window.snap.up", "Maximise / snap up"},
    {"Meta+Down", "desktop.window.snap.down", "Restore / minimise"},
    {"Meta+PgUp", "desktop.window.maximise", "Maximise / restore"},
    {"Meta+PgDown", "desktop.window.minimise", "Minimise"},
    {"Meta+Shift+Left", "desktop.window.to_display.previous", "Move window to the previous display"},
    {"Meta+Shift+Right", "desktop.window.to_display.next", "Move window to the next display"},
    {"Alt+F7", "desktop.window.move", "Move window with the keyboard"},
    {"Alt+F8", "desktop.window.resize", "Resize window with the keyboard"},
    {"Meta+Ctrl+Left", "desktop.switch.previous", "Previous desktop"},
    {"Meta+Ctrl+Right", "desktop.switch.next", "Next desktop"},
    {"Meta+Ctrl+Shift+Left", "desktop.window.to_desktop.previous", "Move window to the previous desktop"},
    {"Meta+Ctrl+Shift+Right", "desktop.window.to_desktop.next", "Move window to the next desktop"},
    {"Meta+Ctrl+D", "desktop.add", "New desktop"},
    {"Meta+Ctrl+F4", "desktop.remove", "Remove this desktop"},
    {"Meta+1", "desktop.switch", "Desktop 1", "index", 1},
    {"Meta+2", "desktop.switch", "Desktop 2", "index", 2},
    {"Meta+3", "desktop.switch", "Desktop 3", "index", 3},
    {"Meta+4", "desktop.switch", "Desktop 4", "index", 4},
    {"Meta+5", "desktop.switch", "Desktop 5", "index", 5},
    {"Meta+6", "desktop.switch", "Desktop 6", "index", 6},
    {"Meta+7", "desktop.switch", "Desktop 7", "index", 7},
    {"Meta+8", "desktop.switch", "Desktop 8", "index", 8},
    {"Meta+9", "desktop.switch", "Desktop 9", "index", 9},
    {"Meta+Shift+1", "desktop.window.to_desktop", "Move window to desktop 1", "index", 1},
    {"Meta+Shift+2", "desktop.window.to_desktop", "Move window to desktop 2", "index", 2},
    {"Meta+Shift+3", "desktop.window.to_desktop", "Move window to desktop 3", "index", 3},
    {"Meta+Shift+4", "desktop.window.to_desktop", "Move window to desktop 4", "index", 4},
    {"Meta+Shift+5", "desktop.window.to_desktop", "Move window to desktop 5", "index", 5},
    {"Meta+Shift+6", "desktop.window.to_desktop", "Move window to desktop 6", "index", 6},
    {"Meta+Shift+7", "desktop.window.to_desktop", "Move window to desktop 7", "index", 7},
    {"Meta+Shift+8", "desktop.window.to_desktop", "Move window to desktop 8", "index", 8},
    {"Meta+Shift+9", "desktop.window.to_desktop", "Move window to desktop 9", "index", 9},
};

struct PaletteCommand {
    const char* id;
    const char* title;
};
const PaletteCommand kPaletteCommands[] = {
    {"desktop.settings", "Settings and keyboard shortcuts"},
    {"desktop.machines", "Machines, connection status and troubleshooting"},
    {"desktop.appearance", "Appearance, window controls and taskbar"},
    {"desktop.shortcuts", "Keyboard shortcuts"},
    {"desktop.audio", "App volume and remote sound"},
    {"desktop.notifications", "Notification centre"},
    {"desktop.help", "Help and troubleshooting"},
    {"desktop.sessions", "Saved application sessions and window rules"},
    {"desktop.performance", "Toggle performance overlay"},
    {"desktop.overview", "Desktop: overview of all windows"},
    {"desktop.show", "Desktop: show desktop"},
    {"desktop.files", "Open file manager on the active machine"},
    {"desktop.launcher", "Desktop: application launcher"},
    {"desktop.switcher.next", "Desktop: switch window"},
    {"desktop.window.maximise", "Window: maximise / restore (shared)"},
    {"desktop.window.minimise", "Window: minimise (local)"},
    {"desktop.window.close", "Window: close (shared)"},
    {"desktop.window.snap.left", "Window: snap left"},
    {"desktop.window.snap.right", "Window: snap right"},
    {"desktop.window.ontop", "Window: always on top on / off"},
    {"desktop.window.sticky", "Window: on all desktops on / off"},
    {"desktop.window.move", "Window: move with the keyboard"},
    {"desktop.window.resize", "Window: resize with the keyboard"},
    {"desktop.switch.next", "Desktop: next virtual desktop"},
    {"desktop.switch.previous", "Desktop: previous virtual desktop"},
    {"desktop.add", "Desktop: new virtual desktop"},
    {"desktop.remove", "Desktop: remove this virtual desktop"},
    {"desktop.layout.apply", "Desktop: apply my layout (send stored sizes)"},
};

D::Placement placementFromRow(const QVariantMap& r) {
    D::Placement p;
    p.id = str(r.value(S("id")).toString());
    p.endpointId = str(r.value(S("endpointId")).toString());
    p.appKey = str(r.value(S("appKey")).toString());
    p.titleKey = str(r.value(S("titleKey")).toString());
    p.ordinal = std::clamp(r.value(S("ordinal")).toInt(), 0, 4096);
    p.topology = str(r.value(S("topology")).toString());
    p.displayId = r.value(S("displayId")).toInt();
    p.pos = {r.value(S("x")).toInt(), r.value(S("y")).toInt()};
    p.size = {std::clamp(r.value(S("w")).toInt(), 0, 16384), std::clamp(r.value(S("h")).toInt(), 0, 16384)};
    p.desktop = r.value(S("desktop")).toInt();
    p.snap = D::snapSlotFromString(str(r.value(S("snap")).toString()));
    p.minimised = r.value(S("minimised")).toBool();
    p.maximised = r.value(S("maximised")).toBool();
    p.lastUsedMs = r.value(S("lastUsedMs")).toLongLong();
    return p;
}
}  // namespace

void DesktopController::installImageProvider(QQmlEngine* engine) {
    if (engine && !engine->imageProvider(S("remotewmwindow")))
        engine->addImageProvider(S("remotewmwindow"), new WindowImageProvider);
}

DesktopController::DesktopController(ShellBackend* backend, WorkspaceController* workspace, ShellController* shell,
                                     QObject* parent)
    : QObject(parent), m_backend(backend), m_workspace(workspace), m_shell(shell) {
    connect(backend, &ShellBackend::notification, this,
            [this](const QString& level, const QString& title, const QString& body) {
                if (m_backend->shielded())
                    return;
                m_notices.prepend(QVariantMap{{S("level"), level},
                                              {S("title"), title.left(160)},
                                              {S("body"), body.left(512)},
                                              {S("time"), QTime::currentTime().toString(S("HH:mm"))}});
                while (m_notices.size() > 50)
                    m_notices.removeLast();
                emit noticesChanged();
            });
    connect(backend, &ShellBackend::shieldedChanged, this, &DesktopController::clearNotices);
    m_model.setFrameMetrics({30, 2});
    m_settings = {{S("taskbarPosition"), S("bottom")},
                  {S("taskbarHeight"), 44},
                  {S("autoHideTaskbar"), false},
                  {S("titleHeight"), 30},
                  {S("borderWidth"), 2},
                  {S("preferNativeControls"), true},
                  {S("groupTaskbar"), true},
                  {S("showHostLabels"), true},
                  {S("remoteMetaTap"), false},
                  {S("switcherAllDesktops"), false}};
    m_defaults = m_settings;
    buildKeymap();
    m_restoreTimer.setInterval(500);
    connect(&m_restoreTimer, &QTimer::timeout, this, &DesktopController::advanceRestore);
    connect(backend, &ShellBackend::shieldedChanged, this, [this] {
        if (m_backend->shielded()) {
            cancelRestore();
            m_removals.clear();
            emit settingsChanged();
        } else
            syncNow();
    });
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(600);
    connect(&m_saveTimer, &QTimer::timeout, this, &DesktopController::flushPersistence);
    // Continuous edits can postpone the idle save, but never restart this deadline.
    m_saveDeadline.setSingleShot(true);
    m_saveDeadline.setInterval(5000);
    connect(&m_saveDeadline, &QTimer::timeout, this, &DesktopController::flushPersistence);
    m_resizeTimer.setSingleShot(true);
    m_resizeTimer.setInterval(50);
    connect(&m_resizeTimer, &QTimer::timeout, this, [this] {
        // Trailing edge of the resize throttle: the newest wanted size goes out.
        const D::Window* w = m_model.find(str(m_resize.id));
        if (!w || !w->pendingSize)
            return;
        const QSize want(w->pendingSize->w, w->pendingSize->h);
        if (want != m_resize.lastSent) {
            m_resize.lastSent = want;
            sendSize(m_resize.id, S("resize"), want);
            m_resizeTimer.start();
        }
    });

    // The backend's model changes row by row; look at it once it has settled.
    const auto queueSync = [this] {
        if (m_syncQueued || !m_active)
            return;
        m_syncQueued = true;
        QMetaObject::invokeMethod(this, &DesktopController::syncNow, Qt::QueuedConnection);
    };
    VariantListModel* rows = backend->remoteWindows();
    connect(rows, &QAbstractItemModel::rowsInserted, this, queueSync);
    connect(rows, &QAbstractItemModel::rowsRemoved, this, queueSync);
    connect(rows, &QAbstractItemModel::rowsMoved, this, queueSync);
    connect(rows, &QAbstractItemModel::dataChanged, this, queueSync);
    connect(rows, &QAbstractItemModel::modelReset, this, queueSync);
    connect(backend, &ShellBackend::endpointsChanged, this, queueSync);
    connect(backend, &ShellBackend::windowIconChanged, this, queueSync);
    connect(backend, &ShellBackend::presenceChanged, this, queueSync);
    connect(backend, &ShellBackend::hostStatsChanged, this, [this] {
        if (!m_active)
            return;
        m_hosts = mergedHosts();
        // A host whose agent (re)appeared: its catalogue may be asked for again (window icons fall back to it).
        QSet<QString> online;
        bool appeared = false;
        for (const QVariant& v : std::as_const(m_hosts)) {
            const QVariantMap h = v.toMap();
            const QString ep = h.value(S("endpointId")).toString();
            if (!h.value(S("online")).toBool())
                continue;
            online.insert(ep);
            if (!m_onlineHosts.contains(ep) && m_backend->apps(ep).isEmpty())
                appeared = m_appsRequested.remove(ep) || appeared;
        }
        m_onlineHosts = online;
        emit hostsChanged();
        if (appeared)
            publish();
    });
    // Placement history and desktop state arrive asynchronously from a real core: start (again) once they are in.
    connect(backend, &ShellBackend::windowPlacementsChanged, this, [this] {
        if (!m_active || m_storeReady || !m_backend->desktopStoreReady())
            return;
        m_storeReady = true;
        m_topology.clear();  // read the stored desktop state of this arrangement now
        syncDisplays();
        updateDesktopUi();
        syncNow();
    });
    connect(backend, &ShellBackend::appsChanged, this, [this](const QString& endpointId) {
        m_taskNames.remove(endpointId);
        emit appsChanged(endpointId);
        if (m_active)
            publish();  // refresh labels and icons even when no window changed
    });
    connect(workspace, &WorkspaceController::topologyApplied, this, [this] {
        if (m_active) {
            syncDisplays();
            syncNow();
        }
    });
    connect(shell, &ShellController::modeChanged, this, [this] { setActive(m_shell->desktopMode()); });
    connect(shell, &ShellController::windowKeySent, this, &DesktopController::noteSharedTyping);
    if (auto* app = qGuiApp)
        connect(app, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState s) {
            if (s == Qt::ApplicationActive)
                return;
            m_metaDown = m_metaUsed = false;  // the releases went to another application
            m_remoteMeta = false;
            m_remoteKeys.clear();
            m_consumedKeys.clear();
            switcherCancel();
        });
    shell->setDesktopHooks(this);
    setActive(shell->desktopMode());
}

DesktopController::~DesktopController() {
    flushPersistence();
    m_shell->setDesktopHooks(nullptr);
}

// ---------------- activation of the mode, displays ----------------

void DesktopController::setActive(bool active) {
    if (active == m_active)
        return;
    if (!active) {
        flushPersistence();
        m_remoteMeta = m_metaDown = m_metaUsed = false;
        m_remoteKeys.clear();
        m_consumedKeys.clear();
        switcherCancel();
        m_overview = false;
        m_keyboardMode.clear();
        m_panelActive = false;
        cancelRestore();
        m_active = false;
        // The model is rebuilt from the backend and the placement history the next time the mode is entered.
        for (const D::Window& w : std::vector<D::Window>(m_model.windows()))
            m_model.remove(w.id);
        m_meta.clear();
        m_pendingAttention.clear();
        setPeekId({});
        m_backendRows.clear();
        m_reconnecting.clear();
        m_withheld.clear();
        m_withheldMaximise.clear();
        m_tiers.clear();
        m_rows.sync({});
        m_taskbarRows.clear();
        m_rdResizeSent.clear();
        m_backend->setExtraWindowRows({});  // the remote-desktop windows only exist in desktop mode
        m_shell->setDesktopUiActive(false);
        emit taskbarEntriesChanged();
        emit activeChanged();
        emit overviewChanged();
        emit layoutPendingChanged();
        return;
    }
    m_active = true;
    m_storeReady = m_backend->desktopStoreReady();
    m_initialSync = true;
    m_launchFocus.invalidate();
    m_cascade = 0;
    m_topology.clear();
    syncDisplays();
    m_hosts = mergedHosts();
    emit hostsChanged();
    emit activeChanged();
    syncNow();
}

void DesktopController::syncDisplays() {
    const remotewm::layout::Topology& topo = m_workspace->topology();
    std::vector<D::Display> displays, nominal;
    const int strut = m_settings.value(S("autoHideTaskbar")).toBool()
                          ? 3
                          : std::clamp(m_settings.value(S("taskbarHeight")).toInt(), 0, 200);
    const bool top = m_settings.value(S("taskbarPosition")).toString() == S("top");
    for (std::size_t i = 0; i < topo.displays.size() && i < 16; ++i) {
        const auto& l = topo.displays[i].logical;
        D::Display d;
        d.id = static_cast<int>(i);
        d.geometry = {static_cast<int>(std::lround(l.x)), static_cast<int>(std::lround(l.y)),
                      static_cast<int>(std::lround(l.w)), static_cast<int>(std::lround(l.h))};
        d.primary = topo.displays[i].primary;
        nominal.push_back(d);
        // A windowed desktop surface is smaller than its display: windows live inside what is really there.
        const QSizeF s = m_surfaceSizes.value(d.id);
        if (s.width() >= 64 && s.height() >= 64) {
            d.geometry.w = static_cast<int>(std::lround(s.width()));
            d.geometry.h = static_cast<int>(std::lround(s.height()));
        }
        (top ? d.strutTop : d.strutBottom) = strut;
        displays.push_back(d);
    }
    if (displays.empty())
        return;
    const QString fingerprint = qs(D::topologyFingerprint(nominal));
    const bool changed = fingerprint != m_topology;
    if (changed && !m_topology.isEmpty())
        flushPersistence();  // what is pending belongs to the old arrangement
    m_model.setDisplays(displays);
    if (changed) {
        m_topology = fingerprint;
        loadState();
        // A different arrangement: every window goes where history says it belongs there (exact or scaled);
        // windows without history only stay reachable.
        std::vector<D::Placement> history;
        for (const QVariant& v : m_backend->windowPlacements(QString()))
            history.push_back(placementFromRow(v.toMap()));
        for (const D::Window& snapshot : std::vector<D::Window>(m_model.windows())) {
            const auto meta = m_meta.constFind(qs(snapshot.id));
            if (snapshot.popup || meta == m_meta.constEnd() || !meta->placed)
                continue;
            D::PlacementContext ctx;
            ctx.displays = m_model.displays();
            ctx.metrics = m_model.frameMetrics();
            ctx.desktopCount = static_cast<int>(m_model.desktops().size());
            ctx.currentDesktop = m_model.currentDesktop();
            ctx.currentSize = snapshot.shared.size;
            ctx.onlyClient = false;  // a display change never resizes shared windows by itself
            const D::PlacementDecision d = D::decidePlacement(
                history, {str(meta->endpointId), str(meta->appKey), str(meta->titleKey), meta->ordinal}, ctx);
            // History rows belong to one topology: this window's row for the new one (if any) is the one to update.
            m_meta[qs(snapshot.id)].placementId =
                d.source == D::PlacementDecision::Source::Exact ? qs(d.placementId) : QString();
            if (d.source == D::PlacementDecision::Source::Cascade)
                continue;
            D::Window* w = m_model.find(snapshot.id);
            w->snap = D::SnapSlot::None;
            w->restore.reset();
            w->display = d.display;
            m_model.moveTo(snapshot.id, d.pos);
            m_model.moveWindowToDesktop(snapshot.id, d.desktop);
            if (d.snap != D::SnapSlot::None)
                m_model.snapTo(snapshot.id, d.snap, d.display);
        }
    }
    m_model.clampAll();
    ++m_displayRevision;
    emit displaysChanged();
    publish();
}

void DesktopController::setSurfaceSize(int displayId, qreal width, qreal height) {
    const QSizeF s(width, height);
    if (m_surfaceSizes.value(displayId) == s)
        return;
    m_surfaceSizes.insert(displayId, s);
    if (m_active)
        syncDisplays();
}

QRectF DesktopController::workArea(int displayId) const {
    return toQRect(m_model.workArea(displayId));
}

QRectF DesktopController::displayRect(int displayId) const {
    const D::Display* d = m_model.display(displayId);
    return d ? toQRect(d->geometry) : QRectF();
}

QVariantMap DesktopController::frameMetrics() const {
    return {{S("title"), m_model.frameMetrics().title}, {S("border"), m_model.frameMetrics().border}};
}

// ---------------- backend rows -> window model ----------------

bool DesktopController::onlyClient(const QString& endpointId) const {
    for (const QVariant& v : m_backend->presence(endpointId))
        if (!v.toMap().value(S("self")).toBool())
            return false;
    return true;
}

QString DesktopController::endpointName(const QString& endpointId, const QVariantMap& row) const {
    const QString n = row.value(S("endpointName")).toString();
    return n.isEmpty() ? m_backend->endpoint(endpointId).value(S("name")).toString() : n;
}

QString DesktopController::hostColor(const QString& endpointId, const QVariantMap& row) const {
    const QString c = row.value(S("hostColor")).toString();
    if (!c.isEmpty())
        return c;
    const QString e = m_backend->endpoint(endpointId).value(S("colour")).toString();
    return e.isEmpty() ? S("#7C89A6") : e;
}

void DesktopController::syncNow() {
    m_syncQueued = false;
    syncWindows();
    if (m_active && m_storeReady && !m_backend->shielded() && !m_startupChecked && !m_topology.isEmpty() &&
        !m_backend->endpoints()->rows().empty()) {
        m_startupChecked = true;
        if (!m_startupSession.isEmpty())
            restoreSession(m_startupSession);
    }
}

void DesktopController::syncWindows() {
    if (!m_active || !m_storeReady || m_model.displays().empty())
        return;
    syncRemoteDesktops();  // agentless endpoints: their desktops and window rows (merged into remoteWindows)
    const QVector<QVariantMap>& rows = m_backend->remoteWindows()->rows();
    QHash<QString, QVariantMap> byId;
    for (const QVariantMap& r : rows)
        byId.insert(r.value(S("id")).toString(), r);
    // The parent of a row: an explicit row id, or the transient-for window number on the same endpoint.
    const QString activeBeforeSync = activeId();
    const auto parentOf = [&](const QVariantMap& r) -> QString {
        const auto sameHost = [&](const QString& id) {
            return id != r.value(S("id")).toString() && byId.contains(id) &&
                   byId.value(id).value(S("endpointId")) == r.value(S("endpointId"));
        };
        const QString p = r.value(S("parentId")).toString();
        if (!p.isEmpty())
            return sameHost(p) ? p : QString();
        const QVariant t = r.value(S("transientFor"));
        if (t.typeId() == QMetaType::QString && byId.contains(t.toString()))
            return sameHost(t.toString()) ? t.toString() : QString();
        const quint64 n = t.toULongLong();
        if (n == 0) {
            // The Host PID is exposed as audioProcess. Only infer ownership for an otherwise
            // unowned modal from the same session, never for a regular window or an unknown PID.
            const auto pid = r.value(S("audioProcess")).toUInt();
            if (pid && r.value(S("modal")).toBool() && sameHost(activeBeforeSync) &&
                (t.toString().isEmpty() || t.toString() == S("0"))) {
                const auto owner = byId.value(activeBeforeSync);
                if (owner.value(S("audioProcess")).toUInt() == pid && !r.value(S("sessionId")).toString().isEmpty() &&
                    owner.value(S("sessionId")) == r.value(S("sessionId")))
                    return activeBeforeSync;
            }
            return {};
        }
        for (const QVariantMap& o : rows)
            if (o.value(S("windowId")).toULongLong() == n && o.value(S("endpointId")) == r.value(S("endpointId")) &&
                o.value(S("id")) != r.value(S("id")))
                return o.value(S("id")).toString();
        return {};
    };
    const auto sharedOf = [](const QVariantMap& r) {
        D::SharedState s;
        const int w = r.value(S("rw")).toInt() > 0 ? r.value(S("rw")).toInt() : r.value(S("sw")).toInt();
        const int h = r.value(S("rh")).toInt() > 0 ? r.value(S("rh")).toInt() : r.value(S("sh")).toInt();
        s.size = {std::clamp(w, 1, 16384), std::clamp(h, 1, 16384)};
        s.maximised = r.value(S("maximised")).toBool() || r.value(S("state")).toString() == S("maximised");
        s.fullscreen = r.value(S("fullscreen")).toBool();
        s.urgent = r.value(S("urgent")).toBool();
        s.title = str(r.value(S("title")).toString().left(512));
        s.focusClient = str(r.value(S("focusClientId")).toString().left(128));
        s.focusedByOther = r.value(S("focusedByOther")).toBool();
        s.hints.min = {std::max(1, r.value(S("minW")).toInt()), std::max(1, r.value(S("minH")).toInt())};
        s.hints.max = {std::max(0, r.value(S("maxW")).toInt()), std::max(0, r.value(S("maxH")).toInt())};
        s.hints.inc = {std::max(0, r.value(S("incW")).toInt()), std::max(0, r.value(S("incH")).toInt())};
        s.hints.base = {std::max(0, r.value(S("baseW")).toInt()), std::max(0, r.value(S("baseH")).toInt())};
        return s;
    };

    std::vector<D::Placement> history;
    bool historyLoaded = false;
    QStringList fresh;
    // Parents before their transients and popups.
    for (int pass = 0; pass < 3; ++pass)
        for (const QVariantMap& r : rows) {
            const QString id = r.value(S("id")).toString();
            const QString parent = parentOf(r);
            const bool popup = r.value(S("popup")).toBool() && !parent.isEmpty();
            const int wantPass = parent.isEmpty() ? 0 : popup ? 2 : 1;
            if (id.isEmpty() || wantPass != pass)
                continue;
            D::SharedState shared = sharedOf(r);
            const bool initial = r.value(S("fromSnapshot")).toBool();
            if (D::Window* existing = m_model.find(str(id))) {
                auto& previous = m_meta[id];
                if (initial && m_reconnecting.contains(id)) {
                    m_pendingAttention.remove(id);
                    previous.initialUrgency = shared.urgent;
                }
                previous.initialUrgency = previous.initialUrgency && shared.urgent;
                if (previous.initialUrgency)
                    shared.urgent = false;
                m_model.updateShared(existing->id, shared);
                if (r.value(S("remoteDesktop")).toBool())
                    applyEndpointView(existing, r);
                if (existing->popup && byId.contains(parent))
                    existing->popupOffset = {r.value(S("rx")).toInt() - byId[parent].value(S("rx")).toInt(),
                                             r.value(S("ry")).toInt() - byId[parent].value(S("ry")).toInt()};
                Meta& meta = m_meta[id];
                existing->modal = r.value(S("modal")).toBool();
                const QString app = r.value(S("app")).toString().trimmed();
                if (!app.isEmpty() && !r.value(S("remoteDesktop")).toBool())
                    meta.appName = app.left(64);
                const auto appId = r.value(S("desktopFile")).toString().left(128);
                if (!appId.isEmpty() && appId != meta.appId) {
                    meta.appId = appId;
                    existing->appKey = D::Taskbar::appKeyForAppId(str(appId));
                    meta.appKey = qs(existing->appKey);
                }
                if (!shared.maximised && !shared.fullscreen && existing->snap == D::SnapSlot::None &&
                    !existing->pendingSize)
                    meta.normalSize = QSize(shared.size.w, shared.size.h);
                continue;
            }
            if (static_cast<int>(m_model.windows().size()) >= kMaxWindows)
                continue;
            if (r.value(S("remoteDesktop")).toBool()) {
                // ADR 0011: an endpoint's whole remote desktop. No placement history: it fills its own desktop,
                // or (shown as a window) cascades onto the current one.
                D::Window w;
                w.id = str(id);
                w.endpointId = str(r.value(S("endpointId")).toString());
                w.shared = shared;
                w.appKey = "remotewm-remote-desktop";
                w.display = m_model.primaryDisplay();
                w.desktop = m_model.currentDesktop();
                const D::Rect wa = m_model.workArea(w.display);
                w.pos = {wa.x + 40 + 24 * (m_cascade % 8), wa.y + 40 + 24 * (m_cascade % 8)};
                Meta meta;
                meta.endpointId = r.value(S("endpointId")).toString();
                meta.appKey = S("remotewm-remote-desktop");
                meta.appName = r.value(S("endpointName")).toString().left(64);
                meta.normalSize = QSize(shared.size.w, shared.size.h);
                m_model.add(std::move(w));
                m_meta.insert(id, meta);
                applyEndpointView(m_model.find(str(id)), r);
                continue;
            }
            D::Window w;
            w.id = str(id);
            w.endpointId = str(r.value(S("endpointId")).toString());
            w.shared = shared;
            w.parentId = str(parent);
            w.popup = popup;
            w.modal = r.value(S("modal")).toBool();
            Meta meta;
            meta.endpointId = r.value(S("endpointId")).toString();
            meta.initialUrgency = initial && shared.urgent;
            if (meta.initialUrgency)
                w.shared.urgent = false;
            meta.appId = r.value(S("desktopFile")).toString().left(128);
            meta.appKey = qs(D::makeAppKey(str(meta.appId), str(r.value(S("wmClass")).toString()),
                                           str(r.value(S("instance")).toString()), str(r.value(S("app")).toString())));
            meta.titleKey = qs(D::makeTitleKey(str(r.value(S("role")).toString()), shared.title));
            meta.appName = r.value(S("app")).toString().left(64);
            if (meta.appName.isEmpty())
                meta.appName = meta.appKey.left(1).toUpper() + meta.appKey.mid(1);
            meta.normalSize = QSize(shared.size.w, shared.size.h);
            w.appKey = str(meta.appKey);
            if (popup) {
                w.popupOffset = {r.value(S("rx")).toInt() - byId[parent].value(S("rx")).toInt(),
                                 r.value(S("ry")).toInt() - byId[parent].value(S("ry")).toInt()};
                m_model.add(std::move(w));
                m_meta.insert(id, meta);
                continue;
            }
            if (const D::Window* p = parent.isEmpty() ? nullptr : m_model.find(str(parent))) {
                // A dialog opens centred over its parent, wholly inside the work area, and shares its desktop.
                const D::Rect pf = m_model.frameRect(*p);
                const D::Size outer = m_model.frameMetrics().outer(shared.size);
                w.pos = D::placeTransient(pf, outer, m_model.displays());
                w.desktop = p->desktop;
                w.sticky = p->sticky;
                w.display = p->display;
                const bool parentActive = m_model.active() == p->id;
                if (!parentActive && !m_initialSync && !initial && w.modal)
                    m_pendingAttention.insert(id);
                m_model.add(std::move(w), parentActive && !m_initialSync && !initial);
                m_meta.insert(id, meta);
                continue;
            }
            if (!historyLoaded) {
                for (const QVariant& v : m_backend->windowPlacements(QString()))
                    history.push_back(placementFromRow(v.toMap()));
                historyLoaded = true;
            }
            std::vector<int> used;
            for (auto it = m_meta.constBegin(); it != m_meta.constEnd(); ++it)
                if (it->placed && it->endpointId == meta.endpointId && it->appKey == meta.appKey)
                    used.push_back(it->ordinal);
            meta.ordinal = D::nextOrdinal(used);
            meta.placed = true;
            D::PlacementContext ctx;
            ctx.displays = m_model.displays();
            ctx.metrics = m_model.frameMetrics();
            ctx.desktopCount = static_cast<int>(m_model.desktops().size());
            ctx.currentDesktop = m_model.currentDesktop();
            ctx.currentSize = shared.size;
            ctx.onlyClient = onlyClient(meta.endpointId);
            ctx.cascadeIndex = m_cascade;
            D::PlacementDecision d =
                D::decidePlacement(history, {w.endpointId, w.appKey, str(meta.titleKey), meta.ordinal}, ctx);
            const auto rule = m_rules.value(meta.endpointId + QLatin1Char('|') + meta.appKey).toMap();
            if (!rule.isEmpty()) {
                const int display = rule.value(S("display")).toInt();
                const int desk = rule.value(S("desktop")).toInt();
                if (m_model.display(display) && desk >= 0 && desk < ctx.desktopCount &&
                    !m_model.isRemoteDesktop(desk)) {
                    d.display = display;
                    d.desktop = desk;
                    d.snap = D::snapSlotFromString(str(rule.value(S("snap")).toString()));
                    d.maximised = false;
                    d.minimised = false;
                    const D::Rect frame{rule.value(S("x")).toInt(), rule.value(S("y")).toInt(), shared.size.w,
                                        shared.size.h};
                    d.pos = D::clampToReachable(frame, ctx.displays, ctx.metrics.title).topLeft();
                }
            }
            if (d.source == D::PlacementDecision::Source::Cascade)
                ++m_cascade;
            if (d.source == D::PlacementDecision::Source::Exact)
                meta.placementId = qs(d.placementId);
            w.pos = d.pos;
            w.display = d.display;
            w.desktop = d.desktop;
            w.minimised = d.minimised;
            const std::string wid = w.id;
            m_model.add(std::move(w));
            m_meta.insert(id, meta);
            const bool tiled = d.desktop >= 0 && d.desktop < ctx.desktopCount &&
                               m_model.desktops()[static_cast<std::size_t>(d.desktop)].tiled;
            const bool mayApply = !tiled && D::mayApplyStoredSize(ctx.onlyClient, false);
            if (d.snap != D::SnapSlot::None) {
                const D::GeometryRequest req = m_model.snapTo(wid, d.snap, d.display);
                if (D::Window* placed = m_model.find(wid))
                    placed->restore = D::Rect{d.pos.x, d.pos.y, m_model.frameMetrics().outer(d.storedSize).w,
                                              m_model.frameMetrics().outer(d.storedSize).h};
                if (req.ok && req.resize) {
                    if (mayApply)
                        sendSize(id, S("resize"), QSize(req.size.w, req.size.h));
                    else
                        m_withheld.insert(id, QSize(req.size.w, req.size.h));
                }
            } else if (d.requestSize && !d.maximised && !tiled) {
                const D::Size outer = m_model.frameMetrics().outer(*d.requestSize);
                const D::GeometryRequest req = m_model.resizeTo(wid, {d.pos.x, d.pos.y, outer.w, outer.h});
                if (req.ok && req.resize)
                    sendSize(id, S("resize"), QSize(req.size.w, req.size.h));
                m_meta[id].normalSize = QSize(req.size.w, req.size.h);
            } else if ((d.sizeWithheld || (tiled && d.requestSize)) && !d.maximised) {
                m_withheld.insert(id, QSize(d.storedSize.w, d.storedSize.h));
            }
            if (d.maximised && !shared.maximised) {
                if (mayApply)
                    sendSize(
                        id, S("maximise"),
                        QSize(m_model.maximisedContentSize(d.display).w, m_model.maximisedContentSize(d.display).h));
                else
                    m_withheldMaximise.insert(id, true);
            }
            fresh << id;
        }
    for (const QVariantMap& r : rows)
        m_backendRows.insert(r.value(S("id")).toString(), r);
    // Windows that are gone (closed on the endpoint, by any client).
    for (const D::Window& w : std::vector<D::Window>(m_model.windows())) {
        const QString id = qs(w.id);
        if (byId.contains(id)) {
            m_reconnecting.remove(id);
            continue;
        }
        // Keep local placement through a short transport interruption. Drop all links to the
        // old pixels and input session immediately. Never retain a closed window on a live Host.
        const auto ep = m_backend->endpoint(qs(w.endpointId));
        if (m_meta.value(id).placed && !w.popup && !m_backend->shielded() &&
            ep.value(S("state")).toString() == S("Reconnecting")) {
            auto& gap = m_reconnecting[id];
            if (!gap.isValid()) {
                gap.start();
                QTimer::singleShot(30050, this, [this, id] {
                    if (m_reconnecting.contains(id))
                        syncNow();
                });
            }
            if (gap.elapsed() < 30000) {
                auto& saved = m_backendRows[id];
                saved.remove(S("surfaceId"));
                saved.remove(S("sessionId"));
                m_tiers.remove(id);
                continue;
            }
        }
        m_reconnecting.remove(id);
        m_switcher.windowRemoved(w.id);
        m_model.remove(w.id);
        m_pendingAttention.remove(id);
        m_meta.remove(id);
        m_backendRows.remove(id);
        m_withheld.remove(id);
        m_withheldMaximise.remove(id);
        m_tiers.remove(id);
        m_dirtyPlacements.remove(id);
        m_contentItems.remove(id);
        if (m_overviewSelection == id)
            m_overviewSelection.clear();
    }
    if (m_switcher.active() || !m_switcherState.isEmpty())
        updateSwitcherState();
    // Only startup follows the initial stack. Later snapshots are imports, not launches.
    if (m_initialSync) {
        if (!rows.isEmpty()) {
            m_initialSync = false;
            m_launchFocus.invalidate();
            const std::vector<D::WindowId> stack = m_model.stacking(m_model.currentDesktop());
            for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
                const D::Window* w = m_model.find(*it);
                if (w && !w->popup && !w->shared.focusedByOther) {
                    m_model.activate(*it);
                    break;
                }
            }
        }
    } else {
        const auto source = byId.value(activeBeforeSync);
        const auto session = source.value(S("sessionId")).toString();
        for (const QString& id : fresh) {
            const D::Window* w = m_model.find(str(id));
            if (!w || !m_model.visible(*w))
                continue;
            const bool initial = byId.value(id).value(S("fromSnapshot")).toBool();
            const bool requested = !initial && m_launchFocus.isValid() && m_launchFocus.elapsed() < 15000 &&
                                   qs(w->endpointId) == m_launchEndpoint && qs(w->appKey) == m_launchAppKey;
            if (requested)
                m_launchFocus.invalidate();
            // A portal picker or file viewer may run in another process without
            // a transient parent. Follow new foreground windows on the active
            // session only, never an existing window's later Host restack.
            const auto row = byId.value(id);
            const bool foreground =
                !initial && !session.isEmpty() && !m_backend->shielded() && !m_panelActive && !m_overview &&
                !m_switcher.active() && source.value(S("endpointId")) == row.value(S("endpointId")) &&
                row.value(S("sessionId")).toString() == session &&
                (row.value(S("remoteFocused")).toBool() || w->modal) && onlyClient(qs(w->endpointId));
            if ((requested || foreground) && !w->shared.focusedByOther)
                m_model.activate(w->id);
            else if (!m_model.active().empty()) {
                if (!initial)
                    m_pendingAttention.insert(id);
                m_model.raise(m_model.active());  // adding a window appends it above the current one
            }
        }
    }
    emit layoutPendingChanged();
    if (const QVariantList hosts = mergedHosts(); hosts != m_hosts) {  // machine list: agentless / RemoteApp rows
        m_hosts = hosts;
        emit hostsChanged();
    }
    publish();
}

// ---------------- publishing ----------------

QVariantMap DesktopController::windowRow(const D::Window& w, int z) const {
    const QString id = qs(w.id);
    const QVariantMap src = m_backendRows.value(id);
    const Meta meta = m_meta.value(id);
    const QString endpointId = qs(w.endpointId);
    const D::Rect f = m_model.frameRect(w), area = m_model.contentRect(w);
    const D::Presentation p = m_model.presentation(w);
    const QVariantMap ep = m_backend->endpoint(endpointId);
    const bool own = src.value(S("pixelSource")).toString() == S("surface");
    const QString fresh =
        ep.value(own && ep.contains(S("windowFreshness")) ? S("windowFreshness") : S("freshness")).toString();
    return QVariantMap{
        {S("id"), id},
        {S("endpointId"), endpointId},
        {S("endpointName"), endpointName(endpointId, src)},
        {S("hostColor"), hostColor(endpointId, src)},
        {S("title"), qs(w.shared.title)},
        {S("appKey"), qs(w.appKey)},
        {S("appName"), meta.appName},
        {S("volumePercent"), ep.value(S("appAudio")).toBool() ? src.value(S("volumePercent"), -1).toInt() : -1},
        {S("audioMuted"), src.value(S("audioMuted")).toBool()},
        {S("audioProcess"), src.value(S("audioProcess")).toUInt()},
        {S("iconUrl"), windowIconUrl(id, endpointId, meta.appId)},
        {S("desktop"), w.desktop},
        {S("tiled"), w.tile.has_value()},
        {S("minimised"), w.minimised},
        {S("maximised"), w.shared.maximised},
        {S("fullscreen"), w.shared.fullscreen},
        {S("active"), w.id == m_model.active()},
        {S("urgent"), w.shared.urgent},
        {S("focusedByOther"), w.shared.focusedByOther},
        {S("focusClientName"), src.value(S("focusClientName")).toString().left(64)},
        {S("focusClientColor"), src.value(S("focusClientColor")).toString().left(16)},
        {S("surfaceId"), src.value(S("surfaceId")).toString()},
        {S("x"), f.x},
        {S("y"), f.y},
        {S("w"), f.w},
        {S("h"), f.h},
        {S("z"), z},
        {S("sticky"), w.sticky},
        {S("alwaysOnTop"), w.alwaysOnTop},
        {S("displayId"), w.display},
        {S("visible"), m_model.visible(w)},
        {S("popup"), w.popup},
        {S("parentId"), qs(w.parentId)},
        {S("modal"), w.modal},
        {S("decorated"), m_model.decorated(w)},
        {S("snap"), w.snap == D::SnapSlot::None ? QString() : S(D::toString(w.snap))},
        {S("pending"), w.pendingSize.has_value()},
        {S("sizeWithheld"), m_withheld.contains(id) || m_withheldMaximise.contains(id)},
        {S("contentX"), p.dest.x},
        {S("contentY"), p.dest.y},
        {S("contentW"), p.dest.w},
        {S("contentH"), p.dest.h},
        {S("areaX"), area.x},
        {S("areaY"), area.y},
        {S("areaW"), area.w},
        {S("areaH"), area.h},
        {S("scale"), p.scale},
        {S("letterboxed"), p.letterboxed},
        {S("remoteW"), w.shared.size.w},
        {S("remoteH"), w.shared.size.h},
        {S("ownSurface"), own},
        {S("sourceX"), own ? 0 : src.value(S("sx")).toInt()},
        {S("sourceY"), own ? 0 : src.value(S("sy")).toInt()},
        {S("sourceW"), own ? 0 : src.value(S("sw")).toInt()},
        {S("sourceH"), own ? 0 : src.value(S("sh")).toInt()},
        {S("live"), !m_reconnecting.contains(id) && (fresh.isEmpty() || fresh == S("live") || fresh == S("quiet"))},
        {S("minW"), w.shared.hints.min.w},
        {S("minH"), w.shared.hints.min.h},
        // ADR 0011: the whole remote desktop of an endpoint (fill = on its own virtual desktop)
        {S("remoteDesktop"), src.value(S("remoteDesktop")).toBool()},
        {S("fill"), w.fill},
        {S("online"), !src.value(S("sessionId")).toString().isEmpty()},
        {S("stateLabel"), src.value(S("stateLabel")).toString()}};
}

// A window's own icon (_NET_WM_ICON), else the icon of its desktop entry in the host's catalogue (xterm and many
// older programs set no window icon), else "" (the frame draws a letter).
QString DesktopController::windowIconUrl(const QString& id, const QString& endpointId, const QString& appId) const {
    const QString own = m_backend->windowIconUrl(id);
    return own.isEmpty() ? appIconUrl(endpointId, appId) : own;
}

QString DesktopController::appIconUrl(const QString& endpointId, const QString& appId) const {
    if (appId.isEmpty())
        return {};
    for (const QVariant& v : m_backend->apps(endpointId)) {
        const QVariantMap a = v.toMap();
        if (a.value(S("id")).toString() == appId)
            return a.value(S("iconUrl")).toString();
    }
    return m_pinnedIcons.value(endpointId + QLatin1Char('|') + appId);
}

// Pointer motion changes only the frame and its transients. Stack, taskbar and visibility
// tiers are reconciled by the normal publish on release.
void DesktopController::publishGeometry(const QString& id) {
    if (!m_active)
        return;
    const auto update = [this](const D::Window& window) {
        const int row = m_rows.indexOfId(qs(window.id));
        if (row >= 0)
            m_rows.updateRow(row, windowRow(window, m_rows.get(row).value(S("z")).toInt()));
    };
    const auto* moving = m_model.find(str(id));
    if (!moving)
        return;
    update(*moving);
    for (const auto& window : m_model.windows())
        if (!window.parentId.empty())
            update(window);
}

QString DesktopController::taskbarName(const QString& endpointId, const D::TaskbarEntry& entry) {
    const QString key = qs(entry.appKey);
    QString name = qs(entry.name).trimmed();
    if (key == S("remotewm-remote-desktop"))
        return name;

    // Use only the catalogue on this machine. A window class can match a desktop file before its
    // launch id arrives. The lookup is for display only and must never supply an id for launching.
    if (!m_taskNames.contains(endpointId)) {
        QHash<QString, QString> names;
        for (const auto& v : m_backend->apps(endpointId)) {
            const auto app = v.toMap();
            const auto id = app.value(S("id")).toString().trimmed();
            const auto label = app.value(S("name")).toString().trimmed();
            if (!id.isEmpty() && !label.isEmpty())
                names.insert(qs(D::Taskbar::appKeyForAppId(str(id))), label);
        }
        m_taskNames.insert(endpointId, std::move(names));
    }
    const auto& names = m_taskNames[endpointId];
    const auto label = names.value(key);
    if (!label.isEmpty())
        return label;
    if (name.isEmpty())
        name = key;
    if (name.endsWith(S(".desktop"), Qt::CaseInsensitive))
        name.chop(8);
    // Without a catalogue, shorten reverse-DNS identifiers but keep ordinary names like Visual Studio Code.
    static const QRegularExpression bundle(S(R"(^(?:[A-Za-z0-9_-]+\.){2,}([A-Za-z][A-Za-z0-9_-]*)$)"));
    const auto match = bundle.match(name);
    if (match.hasMatch()) {
        const auto leaf = match.captured(1);
        return leaf.left(1).toUpper() + leaf.mid(1);
    }
    return name;
}

void DesktopController::publish(bool stackOnly) {
    if (!m_active)
        return;
    if (!stackOnly)
        m_model.arrangeTiles();
    if (!m_peekId.isEmpty() && !m_model.find(str(m_peekId)))
        setPeekId({});
    // A dialog has no task button of its own. Attribute its focus and attention to its root.
    const auto taskOwner = [this](const D::Window* w) {
        for (size_t depth = 0; w && !w->parentId.empty() && depth < m_model.windows().size(); ++depth) {
            const auto* parent = m_model.find(w->parentId);
            if (!parent)
                break;
            w = parent;
        }
        return w ? w->id : D::WindowId{};
    };
    m_pendingAttention.remove(activeId());
    QSet<QString> attention;
    for (const auto& w : m_model.windows())
        if (!w.popup && (w.shared.urgent || m_pendingAttention.contains(qs(w.id))))
            attention.insert(qs(taskOwner(&w)));
    const std::vector<D::WindowId> stack = m_model.stacking();
    QHash<QString, int> z;
    for (std::size_t i = 0; i < stack.size(); ++i)
        z.insert(qs(stack[i]), static_cast<int>(i) + 1);
    const bool raised = stackOnly && m_rows.syncStack(z, activeId());
    QVariantList rows;
    std::vector<D::TaskbarWindow> running;
    for (const D::Window& w : m_model.windows()) {
        const QString id = qs(w.id);
        if (!raised)
            rows.push_back(windowRow(w, z.value(id)));
        if (w.popup || (!w.parentId.empty() && m_model.find(w.parentId)))
            continue;
        const Meta meta = m_meta.value(id);
        D::TaskbarWindow t;
        t.id = w.id;
        t.endpointId = w.endpointId;
        t.appKey = w.appKey;
        t.appId = str(meta.appId);
        t.appName = str(meta.appName);
        t.urgent = attention.contains(id);
        running.push_back(std::move(t));
    }
    if (!raised)
        m_rows.sync(rows);

    m_taskbar.setGrouped(m_settings.value(S("groupTaskbar")).toBool());
    QVariantList entries;
    for (const D::TaskbarEntry& e : m_taskbar.update(running, taskOwner(m_model.find(m_model.active())))) {
        const QString endpointId = qs(e.endpointId);
        // Even windows with their own icon need the host's application names.
        if (!e.appId.empty() || e.appKey.find('.') != std::string::npos)
            apps(endpointId);
        QStringList ids;
        for (const D::WindowId& id : e.windowIds)
            ids << qs(id);
        const QVariantMap first = ids.isEmpty() ? QVariantMap{} : m_backendRows.value(ids.first());
        const QString icon =
            ids.isEmpty() ? appIconUrl(endpointId, qs(e.appId)) : windowIconUrl(ids.first(), endpointId, qs(e.appId));
        entries.push_back(QVariantMap{{S("key"), qs(e.key)},
                                      {S("endpointId"), endpointId},
                                      {S("endpointName"), endpointName(endpointId, first)},
                                      {S("hostColor"), hostColor(endpointId, first)},
                                      {S("appKey"), qs(e.appKey)},
                                      {S("appId"), qs(e.appId)},
                                      {S("name"), taskbarName(endpointId, e)},
                                      {S("iconUrl"), icon},
                                      {S("pinned"), e.pinned},
                                      {S("running"), e.running},
                                      {S("active"), e.active},
                                      {S("urgent"), e.urgent},
                                      {S("windowIds"), ids}});
    }
    if (entries != m_taskbarRows) {
        m_taskbarRows = entries;
        emit taskbarEntriesChanged();
    }

    QVariantList desktops;
    for (std::size_t i = 0; i < m_model.desktops().size(); ++i) {
        const D::VirtualDesktop& vd = m_model.desktops()[i];
        QVariantMap d{{S("index"), static_cast<int>(i)},
                      {S("name"), qs(vd.name)},
                      {S("tiled"), vd.tiled},
                      {S("windowCount"), m_model.windowCount(static_cast<int>(i))},
                      {S("remote"), !vd.endpointId.empty()}};
        if (!vd.endpointId.empty()) {
            // A remote desktop entry: live thumbnail of the endpoint's screen, host colour, state.
            const QString ep = qs(vd.endpointId);
            const QVariantMap e = m_backend->endpoint(ep);
            d.insert(S("endpointId"), ep);
            d.insert(S("endpointName"), e.value(S("name")).toString().left(80));
            d.insert(S("hostColor"), hostColor(ep, {}));
            d.insert(S("windowId"), S("rd:") + ep);  // thumbnailInfo / thumbnailSource of the remote screen
            d.insert(S("online"),
                     !e.value(S("sessionId")).toString().isEmpty() && !e.value(S("surfaceId")).toString().isEmpty());
            d.insert(S("stateLabel"), e.isEmpty() ? S("Removed") : e.value(S("state")).toString().left(40));
            d.insert(S("thumbRevision"), e.value(S("remoteWidth")).toInt() * 65536 +
                                             e.value(S("remoteHeight")).toInt() +
                                             (d.value(S("online")).toBool() ? 1 << 30 : 0));
        }
        desktops.push_back(d);
    }
    const bool showing = m_model.showingDesktop();
    if (desktops != m_desktopRows || showing != m_lastShowing) {
        m_desktopRows = desktops;
        m_lastShowing = showing;
        emit desktopsChanged();
    }
    if (m_model.currentDesktop() != m_lastDesktop) {
        m_switchDirection = m_model.currentDesktop() > m_lastDesktop ? 1 : -1;
        m_lastDesktop = m_model.currentDesktop();
        scheduleStateSave();
        emit currentDesktopChanged();
    }
    applyActivation();
    reportTiers();
    fitRemoteDesktops();
}

void DesktopController::applyActivation() {
    const QString id = m_reconnecting.contains(activeId()) ? QString() : activeId();
    if (id != m_shell->targetWindowId()) {
        if (id.isEmpty())
            m_shell->windowDeactivated(m_shell->targetWindowId());
        else
            m_shell->windowActivated(id);  // remote focus + input target, through the shell's one input path
    }
    if (id != m_reportedWindow) {
        // Activating a window takes the remote focus, so by the first key the endpoint already names us as its
        // focus owner: remember whose focus it was, for the "shared with" notice (decision 4).
        m_sharedWith.clear();
        const QVariantMap row = m_backendRows.value(id);
        if (row.value(S("focusedByOther")).toBool())
            m_sharedWith.insert(id, row.value(S("focusClientName")).toString().left(64));
        m_reportedWindow = id;
        m_sharedNoticeShown.clear();
        if (const D::Window* w = m_model.find(str(id)))
            m_shell->setUiDisplay(w->display);
        emit activeWindowChanged();
    }
}

void DesktopController::setPeekId(const QString& id) {
    const auto* w = m_model.find(str(id));
    const QString next = m_active && w && !w->popup ? id : QString();
    if (next == m_peekId)
        return;
    m_peekId = next;
    emit peekChanged();
    if (m_active)
        reportTiers();
}

void DesktopController::reportTiers() {
    // Walk front to back. Only opaque content can obscure another window. Keep preview
    // sources live during Overview and switching, and never pause a partly exposed frame.
    QSet<QString> covered;
    if (!m_overview && !m_switcher.active() && !m_panelActive) {
        QRegion opaque;
        const auto stack = m_model.stacking();
        for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
            const auto* w = m_model.find(*it);
            if (!w || !m_model.visible(*w) || w->popup)
                continue;
            const auto area = m_model.contentRect(*w);
            const QRect rect(area.x, area.y, area.w, area.h);
            if (!rect.isEmpty() && QRegion(rect).subtracted(opaque).isEmpty())
                covered.insert(qs(*it));
            opaque += rect;
        }
    }
    // Per-window stream tier: a window nobody can see (minimised, other desktop) is paused; minimise itself is
    // never sent to the endpoint.
    for (const D::Window& w : m_model.windows()) {
        const QString id = qs(w.id);
        if (id.startsWith(S("rd:"))) {
            // ADR 0011: a remote desktop is the session's whole surface: its tier is the session's (shown here =
            // live; elsewhere it still feeds the live pager / overview thumbnails at the thumbnail rate).
            const bool shown = m_model.visible(w);
            const L::VisibilityTier t = !shown                     ? L::VisibilityTier::Thumbnail
                                        : w.id == m_model.active() ? L::VisibilityTier::Focused
                                                                   : L::VisibilityTier::Visible;
            const D::Presentation p = m_model.presentation(w);
            const QString stamp = QString::number(static_cast<int>(t)) + QLatin1Char(':') + QString::number(p.dest.w) +
                                  QLatin1Char('x') + QString::number(p.dest.h);
            if (m_tiers.value(id) != stamp && !m_backendRows.value(id).value(S("sessionId")).toString().isEmpty()) {
                m_tiers.insert(id, stamp);
                TileReport r;
                r.tileId = qs(w.endpointId);
                r.endpointId = qs(w.endpointId);
                r.tilePersisted = false;
                r.pixelSize = QSize(p.dest.w, p.dest.h);
                r.tier = t;
                m_backend->reportTileGeometry(r);
            }
            continue;
        }
        if (m_backendRows.value(id).value(S("pixelSource")).toString() != S("surface"))
            continue;
        QString tier = S("visible");
        if (id == m_peekId && w.id != m_model.active())
            tier = S("visible");
        else if (!m_model.visible(w))
            tier = S("hidden");
        else if (w.id == m_model.active() || (w.popup && w.parentId == m_model.active()))
            tier = S("focused");
        else if (covered.contains(id))
            tier = S("hidden");
        if (m_tiers.value(id) != tier) {
            m_tiers.insert(id, tier);
            m_backend->reportWindowVisibility(id, tier);
        }
    }
}

// ---------------- persistence ----------------

QVariantMap DesktopController::stateDocument() const {
    QVariantList desktops, pinned;
    for (const D::VirtualDesktop& d : m_model.desktops()) {
        QVariantMap m{{S("name"), qs(d.name)}};
        if (d.tiled)
            m.insert(S("tiled"), true);
        if (!d.endpointId.empty())
            m.insert(S("endpointId"), qs(d.endpointId));
        desktops.push_back(m);
    }
    QVariantMap views;
    for (auto it = m_endpointViews.constBegin(); it != m_endpointViews.constEnd(); ++it)
        views.insert(it.key(), it.value());
    for (const D::PinnedApp& p : m_taskbar.pinned())
        pinned.push_back(
            QVariantMap{{S("endpointId"), qs(p.endpointId)},
                        {S("appId"), qs(p.appId)},
                        {S("name"), qs(p.name)},
                        {S("iconUrl"), m_pinnedIcons.value(qs(p.endpointId) + QLatin1Char('|') + qs(p.appId))}});
    QStringList order;
    for (const std::string& k : m_taskbar.order())
        order << qs(k);
    QVariantMap doc{{S("version"), 1},
                    {S("desktops"), desktops},
                    {S("current"), m_model.currentDesktop()},
                    {S("pinned"), pinned},
                    {S("taskbarOrder"), order},
                    {S("settings"), m_settings},
                    {S("recentApps"), m_recentApps},
                    {S("sessions"), m_sessions},
                    {S("startupSession"), m_startupSession},
                    {S("rules"), m_rules},
                    {S("endpointViews"), views}};
    if (!m_keymapOverride.isEmpty())
        doc.insert(S("keymap"), m_keymapOverride);
    return doc;
}

void DesktopController::loadState() {
    const QVariantMap doc = m_backend->desktopState(m_topology);
    std::vector<D::VirtualDesktop> desktops;
    for (const QVariant& v : doc.value(S("desktops")).toList()) {
        const QString name = v.toMap().value(S("name")).toString().left(64);
        const QString ep = v.toMap().value(S("endpointId")).toString().left(64);
        if (!name.isEmpty() && desktops.size() < static_cast<std::size_t>(D::WindowModel::kMaxDesktops))
            desktops.push_back({str(name), str(ep), ep.isEmpty() && v.toMap().value(S("tiled")).toBool()});
    }
    m_endpointViews.clear();
    const QVariantMap views = doc.value(S("endpointViews")).toMap();
    for (auto it = views.constBegin(); it != views.constEnd() && m_endpointViews.size() < 512; ++it) {
        const QString v = it.value().toString();
        if (v == S("desktop") || v == S("window") || v == S("off"))
            m_endpointViews.insert(it.key().left(64), v);
    }
    if (desktops.empty())
        desktops.push_back({"Desktop 1"});
    m_model.setDesktops(desktops, doc.value(S("current")).toInt());
    m_lastDesktop = m_model.currentDesktop();
    std::vector<D::PinnedApp> pinned;
    m_pinnedIcons.clear();
    for (const QVariant& v : doc.value(S("pinned")).toList()) {
        const QVariantMap p = v.toMap();
        const QString ep = p.value(S("endpointId")).toString().left(128),
                      app = p.value(S("appId")).toString().left(128);
        pinned.push_back({str(ep), str(app), str(p.value(S("name")).toString().left(64))});
        if (!p.value(S("iconUrl")).toString().isEmpty())
            m_pinnedIcons.insert(ep + QLatin1Char('|') + app, p.value(S("iconUrl")).toString());
    }
    std::vector<std::string> order;
    for (const QString& k : doc.value(S("taskbarOrder")).toStringList())
        if (order.size() < 512)
            order.push_back(str(k.left(300)));
    m_taskbar.setOrder(order);
    m_taskbar.setPinned(pinned);
    m_settings = m_defaults;
    m_model.setFrameMetrics({30, 2});
    const QVariantMap stored = doc.value(S("settings")).toMap();
    for (auto it = stored.constBegin(); it != stored.constEnd(); ++it)
        applySetting(it.key(), it.value());
    m_recentApps.clear();
    for (const QVariant& v : doc.value(S("recentApps")).toList())
        if (m_recentApps.size() < 12 && !v.toMap().value(S("appId")).toString().isEmpty())
            m_recentApps.push_back(v);
    m_removals.clear();
    m_sessions = doc.value(S("sessions")).toMap();
    m_startupSession = doc.value(S("startupSession")).toString();
    if (!m_sessions.contains(m_startupSession))
        m_startupSession.clear();
    m_rules = doc.value(S("rules")).toMap();
    m_keymapOverride = doc.value(S("keymap")).toList();
    buildKeymap();
    m_stateDirty = false;
    emit settingsChanged();
    emit recentAppsChanged();
    emit currentDesktopChanged();
}

void DesktopController::schedulePlacementSave(const QString& id) {
    m_dirtyPlacements.insert(id);
    scheduleSave();
}

void DesktopController::savePlacement(const QString& id) {
    const D::Window* w = m_model.find(str(id));
    const auto meta = m_meta.constFind(id);
    if (!w || meta == m_meta.constEnd() || !meta->placed || m_topology.isEmpty())
        return;
    // The free-floating geometry is what is remembered: a snapped or maximised window stores where it returns to.
    D::Point pos = w->pos;
    QSize size = meta->normalSize;
    if (w->snap != D::SnapSlot::None && w->restore) {
        pos = w->restore->topLeft();
        const D::Size c = m_model.frameMetrics().content(w->restore->size());
        size = QSize(c.w, c.h);
    } else if (w->pendingSize) {
        size = QSize(w->pendingSize->w, w->pendingSize->h);
    }
    if (m_withheld.contains(id) && w->snap == D::SnapSlot::None)
        size = m_withheld.value(id);  // "my layout" keeps my size until I change it myself
    const QString key =
        QStringList{meta->endpointId, meta->appKey, meta->titleKey, QString::number(meta->ordinal), m_topology}.join(
            QLatin1Char('\x1f'));
    const QString rowId =
        !meta->placementId.isEmpty()
            ? meta->placementId
            : remotewm::shell::idString(remotewm::layout::deterministicUuid("remotewm-placement:" + key.toStdString()));
    m_backend->saveWindowPlacement({{S("id"), rowId},
                                    {S("endpointId"), meta->endpointId},
                                    {S("appKey"), meta->appKey},
                                    {S("titleKey"), meta->titleKey},
                                    {S("ordinal"), meta->ordinal},
                                    {S("topology"), m_topology},
                                    {S("displayId"), w->display},
                                    {S("x"), pos.x},
                                    {S("y"), pos.y},
                                    {S("w"), size.width()},
                                    {S("h"), size.height()},
                                    {S("desktop"), w->desktop},
                                    {S("snap"), w->snap == D::SnapSlot::None ? QString() : S(D::toString(w->snap))},
                                    {S("minimised"), w->minimised},
                                    {S("maximised"), w->shared.maximised || m_withheldMaximise.contains(id)},
                                    {S("lastUsedMs"), QDateTime::currentMSecsSinceEpoch()}});
}

void DesktopController::flushPersistence() {
    m_saveTimer.stop();
    m_saveDeadline.stop();
    if (!m_storeReady) {  // nothing was read yet: nothing of ours may replace what is stored
        m_dirtyPlacements.clear();
        m_stateDirty = false;
        return;
    }
    const QSet<QString> dirty = std::exchange(m_dirtyPlacements, {});
    for (const QString& id : dirty)
        savePlacement(id);
    if (m_stateDirty && !m_topology.isEmpty()) {
        m_stateDirty = false;
        m_backend->saveDesktopState(m_topology, stateDocument());
    }
}

// ---------------- window actions ----------------

void DesktopController::sendSize(const QString& id, const QString& action, const QSize& size) {
    if (id.startsWith(S("rd:"))) {
        // A remote desktop shown as a window: its "size" is the remote resolution (dynamic resolution).
        const QString sid = m_backendRows.value(id).value(S("sessionId")).toString();
        if (action == S("resize") && !sid.isEmpty() && size.width() >= 200 && size.height() >= 200)
            m_backend->requestRemoteResize(remotewm::shell::idFrom<remotewm::SessionId>(sid), size);
        return;
    }
    m_backend->windowSizeCommand(id, action, size);
}

void DesktopController::requestGeometry(const QString& id, const D::GeometryRequest& req) {
    if (!req.ok)
        return;
    m_withheld.remove(id);  // the user chose a size himself
    m_withheldMaximise.remove(id);
    if (req.resize)
        sendSize(id, S("resize"), QSize(req.size.w, req.size.h));
    emit layoutPendingChanged();
}

void DesktopController::activate(const QString& id) {
    m_launchFocus.invalidate();
    if (!m_active)
        return;
    const bool ordinary = !m_overview && !m_model.showingDesktop();
    const auto result = m_model.activate(str(id));
    if (!result.ok)
        return;
    if (m_overview) {
        m_assistSource.clear();
        m_overview = false;
        emit overviewChanged();
        updateDesktopUi();
    }
    publish(ordinary && !result.switchedDesktop && !result.unminimised);
}

void DesktopController::restore(const QString& id) {
    activate(id);
    schedulePlacementSave(id);
}

void DesktopController::minimise(const QString& id) {
    if (!m_model.setMinimised(str(id), true))
        return;
    schedulePlacementSave(id);
    publish();
}

void DesktopController::toggleMinimise(const QString& id) {
    const D::Window* w = m_model.find(str(id));
    if (!w)
        return;
    if (!w->minimised && w->id == m_model.active() && m_model.visible(*w))
        minimise(id);
    else {
        activate(id);
        schedulePlacementSave(id);
    }
}

void DesktopController::close(const QString& id) {
    if (m_reconnecting.contains(id)) {
        m_reconnecting[id].invalidate();
        m_backendRows.remove(id);
        m_meta[id].placed = false;
        syncWindows();
        return;
    }
    if (const D::Window* w = m_model.find(str(id)); w && id.startsWith(S("rd:"))) {
        // Closing a remote desktop only hides it here; the session stays connected.
        const QString ep = qs(w->endpointId);
        setEndpointView(ep, S("off"));
        emit m_backend->notification(S("info"), S("Remote desktop hidden"),
                                     S("%1 stays connected. Show it again from the start menu (its machine entry).")
                                         .arg(m_backend->endpoint(ep).value(S("name")).toString().left(80)));
        return;
    }
    if (m_model.find(str(id)))
        m_backend->windowCommand(id, S("close"));  // shared: the window goes away for every client
}

void DesktopController::maximise(const QString& id, bool on) {
    const D::Window* w = m_model.find(str(id));
    if (!w || w->popup)
        return;
    m_withheld.remove(id);
    m_withheldMaximise.remove(id);
    if (on) {
        const D::Size s = m_model.maximisedContentSize(w->display);
        sendSize(id, S("maximise"), QSize(s.w, s.h));
    } else {
        sendSize(id, S("restore"), {});
    }
    schedulePlacementSave(id);
    emit layoutPendingChanged();
}

void DesktopController::toggleMaximise(const QString& id) {
    if (const D::Window* w = m_model.find(str(id)))
        maximise(id, !w->shared.maximised);
}

void DesktopController::showDesktop() {
    m_model.toggleShowDesktop();
    publish();
}

void DesktopController::setAlwaysOnTop(const QString& id, bool on) {
    if (m_model.setAlwaysOnTop(str(id), on))
        publish();
}

void DesktopController::setSticky(const QString& id, bool on) {
    if (!m_model.setSticky(str(id), on))
        return;
    schedulePlacementSave(id);
    publish();
}

void DesktopController::moveWindow(const QString& id, qreal x, qreal y) {
    if (!m_model.moveTo(str(id), {static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}))
        return;
    if (const D::Window* w = m_model.find(str(id))) {  // never out of reach (dead space between displays, …)
        const D::Rect f = m_model.frameRect(*w);
        const D::Rect c = D::clampToReachable(f, m_model.displays(), m_model.frameMetrics().title);
        if (!(c == f))
            m_model.moveTo(w->id, c.topLeft());
    }
    schedulePlacementSave(id);
    publish();
}

void DesktopController::snap(const QString& id, const QString& slotName) {
    const D::Window* w = m_model.find(str(id));
    if (!w || w->popup || w->tile)
        return;
    if (slotName == S("maximised")) {
        maximise(id, true);
        return;
    }
    const D::SnapSlot slot = D::snapSlotFromString(str(slotName));
    if (w->shared.maximised)
        sendSize(id, S("restore"), {});
    requestGeometry(id, slot == D::SnapSlot::None ? m_model.unsnap(str(id)) : m_model.snapTo(str(id), slot));
    schedulePlacementSave(id);
    publish();
    if (m_settings.value(S("snapAssist")).toBool() && !m_overview &&
        (slot == D::SnapSlot::Left || slot == D::SnapSlot::Right)) {
        m_assistSource = id;
        showOverview();
    }
}

void DesktopController::snapKey(const QString& id, const QString& direction) {
    const D::Window* w = m_model.find(str(id));
    if (!w || w->popup)
        return;
    const D::SnapKey key = direction == S("left")    ? D::SnapKey::Left
                           : direction == S("right") ? D::SnapKey::Right
                           : direction == S("up")    ? D::SnapKey::Up
                                                     : D::SnapKey::Down;
    const D::KeySnap k =
        D::keyboardSnap(w->snap, w->shared.maximised, key, D::isUltrawide(m_model.workArea(w->display)));
    using A = D::KeySnap::Action;
    switch (k.action) {
        case A::None:
            break;
        case A::Snap:
            snap(id, S(D::toString(k.slot)));
            break;
        case A::Restore:
            if (w->shared.maximised)
                maximise(id, false);
            else
                snap(id, S("none"));
            break;
        case A::Maximise:
            maximise(id, true);
            break;
        case A::Minimise:
            minimise(id);
            break;
    }
}

// ---------------- pointer move / resize ----------------

void DesktopController::setSnapPreview(const QVariantMap& p) {
    if (p == m_snapPreview)
        return;
    m_snapPreview = p;
    emit snapPreviewChanged();
}

void DesktopController::beginDrag(const QString& id, qreal px, qreal py) {
    const D::Window* w = m_model.find(str(id));
    if (!w || w->popup || w->tile || w->shared.fullscreen)
        return;
    m_model.activate(w->id);
    const D::Rect before = m_model.frameRect(*w);
    const double fx = before.w > 0 ? std::clamp((px - before.x) / before.w, 0.0, 1.0) : 0.5;
    m_drag = {id, QPointF(px - before.x, py - before.y), false};
    m_dragReleases = w->shared.maximised || w->snap != D::SnapSlot::None;
    m_dragFraction = fx;
    publish();
}

void DesktopController::dragTo(const QString& id, qreal px, qreal py) {
    if (m_drag.id != id)
        return;
    D::Window* w = m_model.find(str(id));
    if (!w)
        return;
    const bool restoring = m_dragReleases;
    if (restoring) {
        // Pulling a maximised or snapped window off its slot: it returns to its free size under the pointer.
        m_dragReleases = false;
        const Meta meta = m_meta.value(id);
        D::Size content{meta.normalSize.width(), meta.normalSize.height()};
        if (w->shared.maximised) {
            D::SharedState s = w->shared;  // shown restored at once; the endpoint's answer confirms it
            s.maximised = false;
            sendSize(id, S("restore"), {});
            m_model.updateShared(w->id, s);
            w = m_model.find(str(id));
            if (w->snap != D::SnapSlot::None)
                requestGeometry(id, m_model.unsnap(w->id));
            else if (!(content == w->shared.size))
                w->pendingSize = content;
        } else {
            const D::GeometryRequest req = m_model.unsnap(w->id);
            requestGeometry(id, req);
            content = req.size;
        }
        const D::Size outer = m_model.frameMetrics().outer(content);
        m_drag.grab = QPointF(outer.w * m_dragFraction, std::min<qreal>(m_drag.grab.y(), m_model.frameMetrics().title));
        w = m_model.find(str(id));
    }
    m_drag.moved = true;
    const D::Point pointer{static_cast<int>(std::lround(px)), static_cast<int>(std::lround(py))};
    D::Point pos{static_cast<int>(std::lround(px - m_drag.grab.x())),
                 static_cast<int>(std::lround(py - m_drag.grab.y()))};
    pos.y = std::max(pos.y, m_model.workArea(m_model.displayAt(pointer)).y);  // the title bar never leaves the top
    m_model.moveTo(w->id, pos);
    if (const auto edge = D::detectEdgeSnap(pointer, m_model.displays()))
        setSnapPreview({{S("visible"), true},
                        {S("displayId"), edge->display},
                        {S("slot"), S(D::toString(edge->slot))},
                        {S("x"), edge->preview.x},
                        {S("y"), edge->preview.y},
                        {S("w"), edge->preview.w},
                        {S("h"), edge->preview.h}});
    else
        setSnapPreview({});
    if (restoring) {
        publishGeometry(id);  // size, decorations and content mapping can change on restore
    } else if (m_active) {
        // Translate existing delegates without recomputing icons, endpoints or surface bindings.
        const auto preview = [this](const D::Window& window) {
            const auto f = m_model.frameRect(window);
            m_rows.previewPosition(m_rows.indexOfId(qs(window.id)), QPoint(f.x, f.y));
        };
        preview(*w);
        for (const auto& window : m_model.windows())
            if (!window.parentId.empty())
                preview(window);
    }
}

void DesktopController::endDrag(const QString& id, qreal px, qreal py) {
    if (m_drag.id != id)
        return;
    const bool moved = m_drag.moved;
    if (moved)
        dragTo(id, px, py);  // release can be ahead of the last coalesced mouse move
    m_drag = {};
    const D::Window* w = m_model.find(str(id));
    if (!w) {
        setSnapPreview({});
        return;
    }
    if (moved) {
        const D::Point pointer{static_cast<int>(std::lround(px)), static_cast<int>(std::lround(py))};
        if (const auto edge = D::detectEdgeSnap(pointer, m_model.displays())) {
            if (edge->slot == D::SnapSlot::Maximised) {
                if (D::Window* m = m_model.find(str(id)))
                    m->display = edge->display;
                maximise(id, true);
            } else {
                requestGeometry(id, m_model.snapTo(w->id, edge->slot, edge->display));
            }
        } else {
            const D::Rect f = m_model.frameRect(*w);
            const D::Rect c = D::clampToReachable(f, m_model.displays(), m_model.frameMetrics().title);
            if (!(c == f))
                m_model.moveTo(w->id, c.topLeft());
        }
        schedulePlacementSave(id);
    }
    setSnapPreview({});
    publish();
}

void DesktopController::beginResize(const QString& id, int edges) {
    const D::Window* w = m_model.find(str(id));
    if (!w || w->popup || w->tile || w->shared.maximised || w->shared.fullscreen)
        return;
    m_model.activate(w->id);
    m_resize = {id, m_model.frameRect(*w), static_cast<unsigned>(edges) & 15u, QSize()};
    publish();
}

void DesktopController::resizeBy(const QString& id, qreal dx, qreal dy) {
    const D::Window* w = m_model.find(str(id));
    if (!w || m_resize.id != id || m_resize.edges == 0)
        return;
    const D::Rect frame = D::resizeFrame(m_resize.start, m_resize.edges, static_cast<int>(std::lround(dx)),
                                         static_cast<int>(std::lround(dy)), w->shared.hints, m_model.frameMetrics());
    const D::GeometryRequest req = m_model.resizeTo(w->id, frame);
    if (!req.ok)
        return;
    m_withheld.remove(id);
    const QSize want(req.size.w, req.size.h);
    // Leading edge now, the rest throttled: an endpoint is not asked for every pointer step.
    if (!m_resizeTimer.isActive() && want != m_resize.lastSent && req.resize) {
        m_resize.lastSent = want;
        sendSize(id, S("resize"), want);
        m_resizeTimer.start();
    }
    publishGeometry(id);
}

void DesktopController::endResize(const QString& id) {
    if (m_resize.id != id)
        return;
    m_resizeTimer.stop();
    const D::Window* w = m_model.find(str(id));
    if (w && w->pendingSize) {
        const QSize want(w->pendingSize->w, w->pendingSize->h);
        if (want != m_resize.lastSent)
            sendSize(id, S("resize"), want);
        // An endpoint that never answers must not leave the frame showing a size the window does not have.
        const D::Size expected = *w->pendingSize;
        QTimer::singleShot(2500, this, [this, id, expected] {
            D::Window* still = m_model.find(str(id));
            if (still && still->pendingSize && *still->pendingSize == expected && m_resize.id != id) {
                still->pendingSize.reset();
                publish();
            }
        });
    }
    m_resize = {};
    schedulePlacementSave(id);
    emit layoutPendingChanged();
    publish();
}

// ---------------- desktops ----------------

void DesktopController::switchDesktop(int index) {
    if (!m_model.setCurrentDesktop(index))
        return;
    publish();
}

void DesktopController::addDesktop() {
    if (m_model.addDesktop() < 0)
        return;
    scheduleStateSave();
    publish();
}

void DesktopController::removeDesktop(int index) {
    if (!m_model.removeDesktop(index))
        return;
    for (const D::Window& w : m_model.windows())
        if (m_meta.value(qs(w.id)).placed)
            m_dirtyPlacements.insert(qs(w.id));
    scheduleStateSave();
    publish();
}

void DesktopController::setDesktopTiled(int index, bool enabled) {
    if (!m_model.setTiled(index, enabled))
        return;
    scheduleStateSave();
    publish();
}

void DesktopController::renameDesktop(int index, const QString& name) {
    if (!m_model.renameDesktop(index, str(name.trimmed().left(64))))
        return;
    scheduleStateSave();
    publish();
}

void DesktopController::moveDesktop(int from, int to) {
    if (!m_model.moveDesktop(from, to))
        return;
    m_lastDesktop = m_model.currentDesktop();
    for (const D::Window& w : m_model.windows())
        if (m_meta.value(qs(w.id)).placed)
            m_dirtyPlacements.insert(qs(w.id));
    scheduleStateSave();
    emit currentDesktopChanged();
    publish();
}

void DesktopController::moveWindowToDesktop(const QString& id, int index) {
    if (!m_model.moveWindowToDesktop(str(id), index)) {
        const D::Window* w = m_model.find(str(id));
        if (w && w->fill)
            refuse(
                S("Cannot move a remote desktop"),
                S("It is its own virtual desktop. Use \"Show as window\" in its menu to place it on another desktop."));
        else if (w && m_model.isRemoteDesktop(index))
            refuse(S("Cannot move the window there"),
                   S("\"%1\" is a remote desktop: it shows one machine's whole screen and holds no other windows.")
                       .arg(qs(m_model.desktops()[static_cast<std::size_t>(index)].name)));
        return;
    }
    schedulePlacementSave(id);
    publish();
}

// ---------------- task bar, launcher, settings ----------------

void DesktopController::clearNotices() {
    m_notices.clear();
    emit noticesChanged();
}

QVariantMap DesktopController::performance() const {
    const auto snapshot = remotewm::render::FrameLatencyStats::instance().snapshot();
    const auto* surface = qobject_cast<remotewm::render::RemoteSurfaceItem*>(m_contentItems.value(activeId()).data());
    return {{S("ageMs"), surface ? surface->frameAgeMs() : -1.0},
            {S("received"), surface ? surface->property("received").toInt() : 0},
            {S("presented"), QVariant::fromValue<qulonglong>(snapshot.total.count())},
            {S("renderMs"), snapshot.render.percentileMs(0.95)},
            {S("totalMs"), snapshot.total.percentileMs(0.95)},
            {S("tier"), m_tiers.value(activeId())}};
}

QString DesktopController::saveSessionWithFeedback(const QString& name) {
    const auto label = name.trimmed();
    if (label.isEmpty())
        return S("Enter a session name.");
    if (label.size() > 48)
        return S("Use a name with at most 48 characters.");
    if (m_sessions.contains(label))
        return S("That name is already in use. Choose another name.");
    if (m_sessions.size() >= 24)
        return S("You have 24 sessions. Remove one before saving another.");
    QVariantList apps;
    for (const auto& window : m_model.windows()) {
        const auto meta = m_meta.value(qs(window.id));
        if (!meta.placed || meta.appId.isEmpty())
            continue;
        apps.append(QVariantMap{{S("endpointId"), meta.endpointId},
                                {S("appId"), meta.appId},
                                {S("name"), meta.appName},
                                {S("active"), window.id == m_model.active()},
                                {S("desktop"), window.desktop},
                                {S("display"), window.display},
                                {S("x"), window.pos.x},
                                {S("y"), window.pos.y},
                                {S("snap"), S(D::toString(window.snap))},
                                {S("minimised"), window.minimised}});
        schedulePlacementSave(qs(window.id));
        if (apps.size() >= 32)
            break;
    }
    if (apps.isEmpty())
        return S("Open an app from a connected machine’s catalogue first.");
    m_sessions.insert(label, apps);
    scheduleStateSave();
    emit settingsChanged();
    return {};
}

void DesktopController::setStartupSession(const QString& name) {
    if (!name.isEmpty() && !m_sessions.contains(name))
        return;
    m_startupSession = name;
    scheduleStateSave();
    emit settingsChanged();
}

void DesktopController::cancelRestore() {
    m_restoreTimer.stop();
    m_restoreName.clear();
    m_restoreJobs.clear();
    m_restoreConnected.clear();
    m_restoreCatalogues.clear();
    m_restoreClaimed.clear();
    m_restoreReady.clear();
    m_restoreFocus.clear();
    m_restoreStatus.clear();
    emit restoreStatusChanged();
}

void DesktopController::restoreSession(const QString& name) {
    if (!m_active || m_backend->shielded() || !m_sessions.contains(name) || m_restoreTimer.isActive())
        return;
    cancelRestore();
    m_restoreJobs = m_sessions.value(name).toList().mid(0, 32);
    if (m_restoreJobs.isEmpty())
        return;
    m_restoreName = name;
    m_restoreAge.start();
    m_restoreTimer.start();
    advanceRestore();
}

void DesktopController::advanceRestore() {
    if (!m_active || m_backend->shielded())
        return cancelRestore();
    const auto elapsed = m_restoreAge.elapsed();
    QStringList waiting;
    for (auto& value : m_restoreJobs) {
        auto job = value.toMap();
        if (job.contains(S("matched")))
            continue;
        const auto ep = job.value(S("endpointId")).toString();
        const auto app = job.value(S("appId")).toString();
        const auto endpoint = m_backend->endpoint(ep);
        if (endpoint.isEmpty() || app.isEmpty())
            continue;
        const auto name = endpoint.value(S("name")).toString();
        const auto state = endpoint.value(S("state")).toString();
        QString id;
        for (const auto& window : m_model.windows()) {
            const auto candidate = qs(window.id);
            const auto meta = m_meta.value(candidate);
            if (meta.placed && meta.endpointId == ep && meta.appId == app && !m_reconnecting.contains(candidate) &&
                !m_restoreClaimed.contains(candidate)) {
                id = candidate;
                break;
            }
        }
        if (!id.isEmpty()) {
            m_restoreClaimed.insert(id);
            job.insert(S("matched"), id);
            value = job;
            if (job.contains(S("x"))) {
                m_model.moveWindowToDesktop(str(id), job.value(S("desktop")).toInt());
                m_model.moveTo(str(id), {job.value(S("x")).toInt(), job.value(S("y")).toInt()});
                const auto slot = D::snapSlotFromString(str(job.value(S("snap")).toString()));
                const auto display = job.value(S("display")).toInt();
                if (slot != D::SnapSlot::None && m_model.display(display))
                    if (auto req = m_model.snapTo(str(id), slot, display); req.ok && req.resize) {
                        if (onlyClient(ep))
                            sendSize(id, S("resize"), QSize(req.size.w, req.size.h));
                        else
                            m_withheld.insert(id, QSize(req.size.w, req.size.h));
                    }
                m_model.clampAll();
            }
            m_model.setMinimised(str(id), job.value(S("minimised")).toBool());
            if (!job.value(S("minimised")).toBool() && (job.value(S("active")).toBool() || m_restoreFocus.isEmpty()))
                m_restoreFocus = id;
            continue;
        }
        if (state != S("Live")) {
            waiting << name + S(" · ") + state;
            if (!m_restoreConnected.contains(ep) && (state == S("Offline") || state == S("Sleeping"))) {
                m_restoreConnected.insert(ep);
                m_backend->invokeCommand(state == S("Sleeping") && endpoint.value(S("canWake")).toBool()
                                             ? S("session.wake")
                                             : S("session.connect"),
                                         {{S("endpointId"), ep}});
            }
            continue;
        }
        // Reattach the initial snapshot before launching. Never repeat a launch on a slow Host.
        if (!m_restoreCatalogues.contains(ep)) {
            m_restoreCatalogues.insert(ep);
            m_restoreReady[ep] = elapsed + 1500;
            m_backend->requestApps(ep);
        }
        waiting << name + S(" · ") + job.value(S("name")).toString();
        if (elapsed >= m_restoreReady.value(ep) && !job.value(S("launched")).toBool() &&
            desktopCommand(S("desktop.app.launch"), job)) {
            job.insert(S("launched"), true);
            value = job;
            m_restoreReady[ep] = elapsed + 1500;
        }
    }
    const int missing = static_cast<int>(m_restoreJobs.size() - m_restoreClaimed.size());
    if (!missing || elapsed >= 90000) {
        const auto focus = m_restoreFocus;
        cancelRestore();
        if (!focus.isEmpty())
            restore(focus);
        if (missing)
            emit m_backend->notification(
                S("warn"), S("Session restore"),
                S("%1 windows unavailable. %2").arg(missing).arg(waiting.mid(0, 3).join(S(", "))));
    } else {
        waiting.removeDuplicates();
        m_restoreStatus = S("Restoring %1 · %2/%3 · %4")
                              .arg(m_restoreName)
                              .arg(m_restoreClaimed.size())
                              .arg(m_restoreJobs.size())
                              .arg(waiting.mid(0, 3).join(S(", ")));
        emit restoreStatusChanged();
    }
    publish();
}

// Keep the last few removals in memory only. A later save always wins over Undo.
void DesktopController::rememberRemoval(Removal removed) {
    if (m_backend->shielded())
        return;
    if (m_removals.size() >= 10)
        m_removals.removeFirst();
    m_removals.append(std::move(removed));
}

QString DesktopController::undoRemovalLabel() const {
    if (m_removals.isEmpty())
        return {};
    return m_removals.last().session ? S("Undo session removal") : S("Undo rule removal");
}

QString DesktopController::undoRemoval() {
    if (m_removals.isEmpty() || m_backend->shielded())
        return {};
    const auto item = m_removals.takeLast();
    auto& target = item.session ? m_sessions : m_rules;
    if (target.contains(item.key)) {
        emit settingsChanged();
        return S("Kept the newer version. Nothing was replaced.");
    }
    if (target.size() >= (item.session ? 24 : 128)) {
        m_removals.append(item);
        return S("No space left. Remove an unused item first.");
    }
    target.insert(item.key, item.value);
    if (item.startup && m_startupSession.isEmpty())
        m_startupSession = item.key;
    scheduleStateSave();
    emit settingsChanged();
    return item.session ? S("Session restored to the list.") : S("Window rule restored.");
}

void DesktopController::removeSession(const QString& name) {
    if (m_sessions.contains(name)) {
        rememberRemoval({name, m_sessions.take(name), true, name == m_startupSession});
        if (name == m_startupSession)
            m_startupSession.clear();
        if (name == m_restoreName)
            cancelRestore();
        scheduleStateSave();
        emit settingsChanged();
    }
}

void DesktopController::removeRule(const QString& key) {
    if (m_rules.contains(key)) {
        rememberRemoval({key, m_rules.take(key), false, false});
        scheduleStateSave();
        emit settingsChanged();
    }
}

void DesktopController::pin(const QString& endpointId, const QString& appId) {
    QString name, icon;
    for (const QVariant& v : m_backend->apps(endpointId))
        if (v.toMap().value(S("id")).toString() == appId) {
            name = v.toMap().value(S("name")).toString();
            icon = v.toMap().value(S("iconUrl")).toString();
        }
    if (name.isEmpty())  // pinned from a running window: use the name it is shown under
        for (auto it = m_meta.constBegin(); it != m_meta.constEnd(); ++it)
            if (it->endpointId == endpointId &&
                (it->appId == appId || it->appKey == qs(D::Taskbar::appKeyForAppId(str(appId)))))
                name = it->appName;
    if (!m_taskbar.pin({str(endpointId.left(128)), str(appId.left(128)), str(name.left(64))}))
        return;
    if (!icon.isEmpty())
        m_pinnedIcons.insert(endpointId + QLatin1Char('|') + appId, icon);
    scheduleStateSave();
    publish();
}

void DesktopController::unpin(const QString& endpointId, const QString& appId) {
    if (!m_taskbar.unpin(str(endpointId), str(appId)))
        return;
    m_pinnedIcons.remove(endpointId + QLatin1Char('|') + appId);
    scheduleStateSave();
    publish();
}

bool DesktopController::createShortcut(const QString& endpointId, const QString& appId) {
    if (!m_active || m_backend->shielded())
        return false;
    QString cli = QDir(QCoreApplication::applicationDirPath()).filePath(S("remotewm"));
#ifdef Q_OS_WIN
    cli += S(".exe");
#endif
    for (const auto& app : m_backend->apps(endpointId)) {
        if (app.toMap().value(S("id")) != appId)
            continue;
        const auto label = app.toMap().value(S("name")).toString() + S(" on ") + endpointName(endpointId, {});
        const bool ok = remotewm::shell::saveAppShortcut(
            QStandardPaths::writableLocation(QStandardPaths::DesktopLocation), cli, label, endpointId, appId);
        emit m_backend->notification(
            ok ? S("info") : S("warn"), S("Desktop shortcut"),
            ok ? S("Created on this computer. Connect the machine before using the shortcut.")
               : S("Check for an existing shortcut, a writable Desktop and the RemoteWM CLI beside the shell."));
        return ok;
    }
    return false;
}

void DesktopController::launch(const QString& endpointId, const QString& appId) {
    if (endpointId.isEmpty() || appId.isEmpty())
        return;
    m_launchEndpoint = endpointId;
    m_launchAppKey = qs(D::Taskbar::appKeyForAppId(str(appId)));
    m_launchFocus.start();
    m_backend->launchApp(endpointId, appId);  // by catalogue id only
    QVariantMap entry{
        {S("endpointId"), endpointId}, {S("appId"), appId}, {S("name"), appId}, {S("iconUrl"), QString()}};
    for (const QVariant& v : m_backend->apps(endpointId))
        if (v.toMap().value(S("id")).toString() == appId) {
            entry.insert(S("name"), v.toMap().value(S("name")));
            entry.insert(S("iconUrl"), v.toMap().value(S("iconUrl")));
        }
    for (qsizetype i = m_recentApps.size() - 1; i >= 0; --i) {
        const QVariantMap r = m_recentApps[i].toMap();
        if (r.value(S("endpointId")) == endpointId && r.value(S("appId")) == appId) {
            entry.insert(S("uses"), 1 + std::clamp(r.value(S("uses"), 1).toInt(), 1, 9999));
            m_recentApps.removeAt(i);
        }
    }
    m_recentApps.prepend(entry);
    while (m_recentApps.size() > 12)
        m_recentApps.removeLast();
    scheduleStateSave();
    emit recentAppsChanged();
}

void DesktopController::reorderTaskbar(const QString& key, int toIndex) {
    if (!m_taskbar.reorder(str(key), toIndex))
        return;
    scheduleStateSave();
    publish();
}

QVariantList DesktopController::apps(const QString& endpointId) {
    const QVariantList list = m_backend->apps(endpointId);
    if (list.isEmpty() && !m_appsRequested.contains(endpointId)) {
        m_appsRequested.insert(endpointId);
        m_backend->requestApps(endpointId);  // answers with appsChanged(endpointId)
    }
    return list;
}

bool DesktopController::applySetting(const QString& key, const QVariant& value) {
    QVariant v;
    if (key == S("taskbarPosition")) {
        if (value.toString() != S("top") && value.toString() != S("bottom"))
            return false;
        v = value.toString();
    } else if (key == S("titleHeight")) {
        v = std::clamp(value.toInt(), 24, 44);
    } else if (key == S("borderWidth")) {
        v = std::clamp(value.toInt(), 1, 6);
    } else if (key == S("taskbarHeight")) {
        v = std::clamp(value.toInt(), 28, 72);
    } else if (key == S("compactChrome") || key == S("preferNativeControls") || key == S("squareCorners") ||
               key == S("performance") || key == S("snapAssist") || key == S("nearestSampling")) {
        v = value.toBool();
    } else if (key == S("autoHideTaskbar") || key == S("groupTaskbar") || key == S("showHostLabels") ||
               key == S("switcherAllDesktops") || key == S("remoteMetaTap")) {
        v = value.toBool();
    } else {
        return false;
    }
    if (m_settings.value(key) == v)
        return false;
    m_settings.insert(key, v);
    if (key == S("titleHeight") || key == S("borderWidth"))
        m_model.setFrameMetrics(
            {m_settings.value(S("titleHeight")).toInt(), m_settings.value(S("borderWidth")).toInt()});
    return true;
}

void DesktopController::setSetting(const QString& key, const QVariant& value) {
    if (!applySetting(key, value))
        return;
    scheduleStateSave();
    emit settingsChanged();
    if (m_active && (key == S("autoHideTaskbar") || key == S("taskbarPosition") || key == S("taskbarHeight") ||
                     key == S("titleHeight") || key == S("borderWidth")))
        syncDisplays();  // the strut changed: work areas, maximised and snapped frames follow
    else
        publish();
}

void DesktopController::setPanelActive(bool active) {
    if (active == m_panelActive)
        return;
    m_panelActive = active;
    updateDesktopUi();
    emit panelActiveChanged();
}

QString DesktopController::panelUrl(const QString& name) const {
    static const QRegularExpression safe(S("^[A-Za-z]{1,40}$"));
    if (!safe.match(name).hasMatch())
        return {};
    const QString path = S(":/qt/qml/RemoteWM/Shell/") + name + S(".qml");
    return QFile::exists(path) ? S("qrc") + path : QString();
}

// ---------------- thumbnails ----------------

void DesktopController::registerContentItem(const QString& windowId, QQuickItem* item) {
    if (item && !windowId.isEmpty())
        m_contentItems.insert(windowId, item);
}

void DesktopController::unregisterContentItem(const QString& windowId, QQuickItem* item) {
    if (m_contentItems.value(windowId) == item)
        m_contentItems.remove(windowId);
}

QVariantMap DesktopController::thumbnailInfo(const QString& windowId) const {
    const QVariantMap row = m_backendRows.value(windowId);
    const D::Window* w = m_model.find(str(windowId));
    if (row.isEmpty() || !w)
        return {};
    const bool own = row.value(S("pixelSource")).toString() == S("surface");
    return {{S("surfaceId"), row.value(S("surfaceId"))},
            {S("sourceRect"), own ? QRectF()
                                  : QRectF(row.value(S("sx")).toInt(), row.value(S("sy")).toInt(),
                                           row.value(S("sw")).toInt(), row.value(S("sh")).toInt())},
            {S("width"), w->shared.size.w},
            {S("height"), w->shared.size.h}};
}

QVariant DesktopController::thumbnailSource(const QString& windowId) const {
    const QVariantMap info = thumbnailInfo(windowId);
    if (info.isEmpty())
        return QString();
    if (QQuickWindow::sceneGraphBackend() != S("software")) {
        QQuickItem* item = m_contentItems.value(windowId).data();
        return item ? QVariant::fromValue(item) : QVariant(QString());
    }
    // Software scene graph: no item textures. Snapshot the latest frame for the image provider.
    auto source = remotewm::render::FrameSourceRegistry::instance()->find(info.value(S("surfaceId")).toString());
    if (!source)
        return QString();
    QImage shot;
    if (const auto view = source->acquireLatest()) {
        if (remotewm::render::validateFrame(*view)) {
            const QImage whole(view->data, static_cast<int>(view->width), static_cast<int>(view->height),
                               static_cast<qsizetype>(view->stride), QImage::Format_RGB32);
            const QRect crop = info.value(S("sourceRect")).toRectF().toRect();
            const QImage part = crop.isEmpty() ? whole : whole.copy(crop.intersected(whole.rect()));
            if (!part.isNull())
                shot =
                    part.scaled(part.size().boundedTo(QSize(640, 400)), Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
        source->release();
    }
    if (shot.isNull())
        return QString();
    {
        QMutexLocker lock(&thumbCache().mutex);
        if (thumbCache().images.size() > 256)
            thumbCache().images.clear();
        thumbCache().images.insert(windowId, shot);
    }
    return S("image://remotewmwindow/%1?%2").arg(windowId).arg(++m_thumbRevision);
}

// ---------------- title-bar menu ----------------

QVariantList DesktopController::windowMenu(const QString& id) const {
    const D::Window* w = m_model.find(str(id));
    if (!w || w->popup)
        return {};
    const auto item = [](const char* action, const QString& label, bool checked = false, bool enabled = true,
                         const QVariant& arg = {}) {
        return QVariantMap{{S("action"), S(action)}, {S("label"), label},     {S("checked"), checked},
                           {S("enabled"), enabled},  {S("separator"), false}, {S("arg"), arg}};
    };
    const QVariantMap sep{{S("separator"), true}, {S("action"), QString()}, {S("label"), QString()},
                          {S("checked"), false},  {S("enabled"), false},    {S("arg"), QVariant()}};
    if (id.startsWith(S("rd:"))) {
        // ADR 0011: an endpoint's whole remote desktop.
        const QString ep = qs(w->endpointId);
        const QString view = endpointView(ep);
        QVariantList out{item("endpointView", S("Show as desktop  (its own virtual desktop)"), view == S("desktop"),
                              true, S("desktop")),
                         item("endpointView", S("Show as window"), view == S("window"), true, S("window"))};
        if (!w->fill) {
            out.push_back(sep);
            out.push_back(item("minimise", S("Minimise")));
            out.push_back(item("alwaysOnTop", S("Always on top"), w->alwaysOnTop));
            out.push_back(item("sticky", S("On all desktops"), w->sticky));
            for (std::size_t i = 0; i < m_model.desktops().size(); ++i)
                if (!m_model.isRemoteDesktop(static_cast<int>(i)))
                    out.push_back(item("toDesktop", S("Move to ") + qs(m_model.desktops()[i].name), false,
                                       w->sticky || w->desktop != static_cast<int>(i), static_cast<int>(i)));
        }
        out.push_back(sep);
        out.push_back(item("close", S("Hide this remote desktop  (stays connected)")));
        return out;
    }
    const bool max = w->shared.maximised;
    QVariantList out{item("maximise", max ? S("Restore  (shared)") : S("Maximise  (shared)")),
                     item("minimise", S("Minimise  (only here)")),
                     item("move", S("Move"), false, !max),
                     item("resize", S("Resize"), false, !max),
                     sep,
                     item("snap", S("Snap left"), w->snap == D::SnapSlot::Left, true, S("left")),
                     item("snap", S("Snap right"), w->snap == D::SnapSlot::Right, true, S("right")),
                     sep,
                     item("alwaysOnTop", S("Always on top"), w->alwaysOnTop),
                     item("sticky", S("On all desktops"), w->sticky)};
    const auto meta = m_meta.value(id);
    if (meta.placed && !meta.appKey.isEmpty())
        out.push_back(item("rule", S("Always open this app here"),
                           m_rules.contains(meta.endpointId + QLatin1Char('|') + meta.appKey)));
    for (std::size_t i = 0; i < m_model.desktops().size(); ++i)
        if (!m_model.isRemoteDesktop(static_cast<int>(i)))
            out.push_back(item("toDesktop", S("Move to ") + qs(m_model.desktops()[i].name), false,
                               w->sticky || w->desktop != static_cast<int>(i), static_cast<int>(i)));
    {
        const QString ep = qs(w->endpointId);
        const QString name = m_backend->endpoint(ep).value(S("name")).toString().left(60);
        out.push_back(sep);
        if (!w->fill && m_backend->endpoint(ep).value(S("appAudio")).toBool()) {
            out.push_back(item("muteApp", S("Mute app on %1").arg(name)));
            out.push_back(item("unmuteApp", S("Unmute app on %1").arg(name)));
        }
        out.push_back(item("endpointDesktop", S("Show the full desktop of %1 as a virtual desktop").arg(name),
                           endpointView(ep) == S("desktop"), !ep.isEmpty(), ep));
    }
    if (m_withheld.contains(id) || m_withheldMaximise.contains(id)) {
        out.push_back(sep);
        out.push_back(item("applyLayout", S("Apply my layout  (resizes for everyone)")));
    }
    out.push_back(sep);
    out.push_back(item("close", S("Close  (shared)")));
    return out;
}

void DesktopController::windowAction(const QString& id, const QString& action, const QVariant& arg) {
    const D::Window* w = m_model.find(str(id));
    if (!w)
        return;
    if (action == S("rule")) {
        const auto meta = m_meta.value(id);
        if (!meta.placed || meta.appKey.isEmpty())
            return;
        const auto key = meta.endpointId + QLatin1Char('|') + meta.appKey;
        if (m_rules.contains(key)) {
            removeRule(key);
            return;
        }
        if (m_rules.size() >= 128)
            return;
        m_rules.insert(key, QVariantMap{{S("app"), meta.appName},
                                        {S("host"), endpointName(meta.endpointId, m_backendRows.value(id))},
                                        {S("desktop"), w->desktop},
                                        {S("display"), w->display},
                                        {S("snap"), S(D::toString(w->snap))},
                                        {S("x"), w->pos.x},
                                        {S("y"), w->pos.y}});
        scheduleStateSave();
        emit settingsChanged();
    } else if (action == S("maximise") || action == S("restore"))
        toggleMaximise(id);
    else if (action == S("minimise"))
        minimise(id);
    else if (action == S("close"))
        close(id);
    else if (action == S("muteApp") || action == S("unmuteApp")) {
        if (!w->fill && m_backend->endpoint(qs(w->endpointId)).value(S("appAudio")).toBool())
            m_backend->windowCommand(id, action);
    } else if (action == S("alwaysOnTop"))
        setAlwaysOnTop(id, !w->alwaysOnTop);
    else if (action == S("sticky"))
        setSticky(id, !w->sticky);
    else if (action == S("toDesktop"))
        moveWindowToDesktop(id, arg.toInt());
    else if (action == S("snap"))
        snap(id, w->snap == D::snapSlotFromString(str(arg.toString())) ? S("none") : arg.toString());
    else if (action == S("applyLayout"))
        applyMyLayout();
    else if (action == S("endpointView"))
        setEndpointView(qs(w->endpointId), arg.toString());
    else if (action == S("endpointDesktop"))
        setEndpointView(arg.toString(), endpointView(arg.toString()) == S("desktop") ? S("off") : S("desktop"));
    else if ((action == S("move") || action == S("resize")) && !w->tile) {
        activate(id);
        setKeyboardMode(action);
    }
}

void DesktopController::applyMyLayout() {
    // Explicit: stored sizes go to the endpoints although another client is attached (every client follows).
    const QHash<QString, QSize> sizes = std::exchange(m_withheld, {});
    const QHash<QString, bool> maximise = std::exchange(m_withheldMaximise, {});
    for (auto it = sizes.constBegin(); it != sizes.constEnd(); ++it) {
        D::Window* w = m_model.find(str(it.key()));
        if (!w || maximise.contains(it.key()))
            continue;
        if (w->snap == D::SnapSlot::None) {
            const D::Size outer = m_model.frameMetrics().outer({it->width(), it->height()});
            const D::GeometryRequest req = m_model.resizeTo(w->id, {w->pos.x, w->pos.y, outer.w, outer.h});
            if (req.ok && req.resize)
                sendSize(it.key(), S("resize"), QSize(req.size.w, req.size.h));
        } else {
            sendSize(it.key(), S("resize"), *it);
        }
    }
    for (auto it = maximise.constBegin(); it != maximise.constEnd(); ++it)
        if (const D::Window* w = m_model.find(str(it.key()))) {
            const D::Size s = m_model.maximisedContentSize(w->display);
            sendSize(it.key(), S("maximise"), QSize(s.w, s.h));
        }
    emit layoutPendingChanged();
    publish();
}

// ---------------- Alt+Tab, overview, keyboard move ----------------

void DesktopController::updateDesktopUi() {
    if (m_active)
        reportTiers();
    m_shell->setDesktopUiActive(m_active &&
                                (m_switcher.active() || m_overview || !m_keyboardMode.isEmpty() || m_panelActive));
}

void DesktopController::updateSwitcherState() {
    QVariantMap state;
    if (m_switcher.active()) {
        QVariantList items;
        for (const D::WindowId& id : m_switcher.candidates())
            if (const D::Window* w = m_model.find(id))
                items.push_back(windowRow(*w, 0));
        const D::Switcher::Mode mode = m_switcher.options().mode;
        state = {{S("open"), true},
                 {S("index"), m_switcher.index()},
                 {S("mode"), mode == D::Switcher::Mode::SameApp ? S("sameapp")
                             : mode == D::Switcher::Mode::Apps  ? S("apps")
                                                                : S("windows")},
                 {S("items"), items}};
    }
    if (state == m_switcherState)
        return;
    m_switcherState = state;
    emit switcherChanged();
    updateDesktopUi();
}

void DesktopController::beginSwitcher(D::Switcher::Mode mode, bool backward, std::uint32_t heldMods) {
    if (m_switcher.active()) {
        m_switcher.step(backward ? -1 : 1);
        updateSwitcherState();
        return;
    }
    if (m_overview)
        closeOverview();
    D::Switcher::Options options;
    options.mode = mode;
    options.currentDesktopOnly = !m_settings.value(S("switcherAllDesktops")).toBool();
    if (!m_switcher.begin(m_model, options, backward))
        return;
    m_switcherMods = heldMods & (in::ModAlt | in::ModSuper | in::ModCtrl);
    updateSwitcherState();
}

void DesktopController::switcherStep(int delta) {
    m_switcher.step(delta);
    updateSwitcherState();
}

void DesktopController::switcherSelect(int index) {
    m_switcher.select(index);
    updateSwitcherState();
}

void DesktopController::switcherCommit() {
    const auto chosen = m_switcher.commit();
    m_switcherMods = 0;
    updateSwitcherState();
    if (chosen)
        activate(qs(*chosen));
}

void DesktopController::switcherCancel() {
    if (!m_switcher.active())
        return;
    m_switcher.cancel();
    m_switcherMods = 0;
    updateSwitcherState();
}

bool DesktopController::overviewMatches(const QVariantMap& row) const {
    return m_overviewFilter.isEmpty() ||
           row.value(S("title")).toString().contains(m_overviewFilter, Qt::CaseInsensitive) ||
           row.value(S("endpointName")).toString().contains(m_overviewFilter, Qt::CaseInsensitive) ||
           row.value(S("appName")).toString().contains(m_overviewFilter, Qt::CaseInsensitive);
}

void DesktopController::showOverview() {
    if (!m_active)
        return;
    if (m_overview) {
        closeOverview();
        return;
    }
    switcherCancel();
    setKeyboardMode({});
    m_overviewFilter.clear();
    m_overview = true;
    m_overviewSelection = activeId();
    emit overviewChanged();
    updateDesktopUi();
}

void DesktopController::closeOverview() {
    if (!m_overview)
        return;
    m_overview = false;
    m_assistSource.clear();
    emit overviewChanged();
    updateDesktopUi();
}

void DesktopController::overviewActivate(const QString& id) {
    const auto* source = m_model.find(str(m_assistSource));
    const auto* target = m_model.find(str(id));
    const bool pair = source && target && source != target && !target->fill && source->desktop == target->desktop &&
                      (source->snap == D::SnapSlot::Left || source->snap == D::SnapSlot::Right);
    if (pair) {
        const auto opposite = source->snap == D::SnapSlot::Left ? D::SnapSlot::Right : D::SnapSlot::Left;
        if (target->shared.maximised)
            sendSize(id, S("restore"), {});
        requestGeometry(id, m_model.snapTo(target->id, opposite, source->display));
        schedulePlacementSave(id);
    }
    closeOverview();
    activate(id);
}

void DesktopController::setKeyboardMode(const QString& mode) {
    const QString next = m_model.active().empty() ? QString() : mode;
    if (next == m_keyboardMode)
        return;
    if (!m_keyboardMode.isEmpty() && !activeId().isEmpty()) {
        if (m_keyboardMode == S("resize"))
            endResize(activeId());
        schedulePlacementSave(activeId());
    }
    m_keyboardMode = next;
    if (next == S("resize"))
        m_keyboardDelta = {};
    emit keyboardModeChanged();
    updateDesktopUi();
}

void DesktopController::keyboardNudge(int qtKey, bool fine) {
    const QString id = activeId();
    const D::Window* w = m_model.find(str(id));
    if (!w)
        return;
    const int step = fine ? 1 : 24;
    const int dx = qtKey == Qt::Key_Left ? -step : qtKey == Qt::Key_Right ? step : 0;
    const int dy = qtKey == Qt::Key_Up ? -step : qtKey == Qt::Key_Down ? step : 0;
    if (m_keyboardMode == S("move")) {
        const D::Rect f = m_model.frameRect(*w);
        const D::Rect c =
            D::clampToReachable({f.x + dx, f.y + dy, f.w, f.h}, m_model.displays(), m_model.frameMetrics().title);
        m_model.moveTo(w->id, c.topLeft());
        publish();
    } else if (m_keyboardMode == S("resize")) {
        if (m_resize.id != id) {
            beginResize(id, D::EdgeRight | D::EdgeBottom);
            m_keyboardDelta = {};
        }
        // Whole increments for windows that only take them (terminals).
        const int ix = std::max(1, w->shared.hints.inc.w), iy = std::max(1, w->shared.hints.inc.h);
        m_keyboardDelta += QPoint(dx == 0 ? 0 : (dx > 0 ? 1 : -1) * std::max(step, ix),
                                  dy == 0 ? 0 : (dy > 0 ? 1 : -1) * std::max(step, iy));
        resizeBy(id, m_keyboardDelta.x(), m_keyboardDelta.y());
    }
}

// ---------------- keys ----------------

void DesktopController::buildKeymap() {
    m_bindings.clear();
    const auto add = [this](const QString& keys, const QString& command, const QString& title, const QVariantMap& args,
                            bool remote = false) {
        const QKeySequence seq = QKeySequence::fromString(keys, QKeySequence::PortableText);
        if (seq.count() != 1 || seq[0].key() == Qt::Key_unknown || !command.startsWith(S("desktop.")))
            return;
        const in::KeyChord chord = remotewm::shell::chordFromQt(seq[0].key(), seq[0].keyboardModifiers());
        if (chord.key == in::kNoUsage || ShellController::reservedChord(chord) || m_bindings.size() >= 256)
            return;
        m_bindings.push_back({chord, keys, command, title, args, remote});
    };
    if (!m_keymapOverride.isEmpty()) {
        for (const QVariant& v : m_keymapOverride) {
            const QVariantMap b = v.toMap();
            add(b.value(S("keys")).toString().left(64), b.value(S("command")).toString().left(64),
                b.value(S("title")).toString().left(80), b.value(S("args")).toMap(), b.value(S("remote")).toBool());
        }
    }
    if (m_bindings.empty())
        for (const DefaultBinding& b : kDefaultKeymap)
            add(S(b.keys), S(b.command), S(b.title), b.argKey ? QVariantMap{{S(b.argKey), b.arg}} : QVariantMap{});
    emit keymapChanged();
}

QVariantList DesktopController::keymap() const {
    QVariantList out;
    for (const Binding& b : m_bindings)
        out.push_back(QVariantMap{{S("keys"), b.keys},
                                  {S("command"), b.command},
                                  {S("args"), b.args},
                                  {S("title"), b.title},
                                  {S("remote"), b.remote}});
    return out;
}

void DesktopController::setRemoteBinding(int index, bool remote) {
    if (index < 0 || index >= static_cast<int>(m_bindings.size()))
        return;
    m_bindings[index].remote = remote;
    m_keymapOverride = keymap();
    emit keymapChanged();
    scheduleStateSave();
}

QString DesktopController::rebind(int index, const QString& sequence) {
    const auto keys = QKeySequence::fromString(sequence.trimmed(), QKeySequence::PortableText);
    if (index < 0 || index >= static_cast<int>(m_bindings.size()) || keys.count() != 1)
        return S("Enter one shortcut.");
    const auto chord = remotewm::shell::chordFromQt(keys[0].key(), keys[0].keyboardModifiers());
    if (chord.key == in::kNoUsage || !chord.mods)
        return S("Choose a key with a modifier.");
    if (ShellController::reservedChord(chord))
        return S("Reserved for fullscreen or returning to the host.");
    const auto leader = m_shell->leaderChord();
    if (chord.key == leader.key && chord.mods == leader.mods)
        return S("This shortcut is the Leader.");
    for (const auto& existing : m_bindings)
        if (&existing != &m_bindings[index] && existing.chord.key == chord.key && existing.chord.mods == chord.mods)
            return S("Already assigned to ") + existing.title;
    m_keymapOverride = keymap();
    auto entry = m_keymapOverride[index].toMap();
    entry.insert(S("keys"), keys.toString(QKeySequence::PortableText));
    m_keymapOverride[index] = entry;
    buildKeymap();
    scheduleStateSave();
    return {};
}

void DesktopController::resetBindings() {
    setSetting(S("remoteMetaTap"), false);
    m_keymapOverride.clear();
    buildKeymap();
    scheduleStateSave();
}

QVariantList DesktopController::desktopSearchItems() const {
    QVariantList items;
    for (const auto& row : m_rows.rows()) {
        if (row.value(S("popup")).toBool())
            continue;
        const auto name = row.value(S("endpointName")).toString();
        const auto number = row.value(S("desktop")).toInt() + 1;
        items.append(QVariantMap{{S("id"), S("desktop.window.activate")},
                                 {S("enabled"), true},
                                 {S("kind"), S("window")},
                                 {S("title"), row.value(S("title"))},
                                 {S("subtitle"), S("Switch to window · %1 · Desktop %2").arg(name).arg(number)},
                                 {S("endpointId"), row.value(S("endpointId"))},
                                 {S("searchName"), row.value(S("appName"))},
                                 {S("args"), QVariantMap{{S("window"), row.value(S("id"))}}}});
    }
    for (const auto& host : m_hosts) {
        const auto h = host.toMap();
        if (!h.value(S("canLaunch")).toBool())
            continue;
        const auto ep = h.value(S("endpointId")).toString();
        for (const auto& app : m_backend->apps(ep)) {
            const auto a = app.toMap();
            int recent = 0;
            for (int i = 0; i < m_recentApps.size(); ++i) {
                const auto entry = m_recentApps.at(i).toMap();
                if (entry.value(S("endpointId")) == ep && entry.value(S("appId")) == a.value(S("id"))) {
                    recent = 12 - i + std::clamp(entry.value(S("uses"), 1).toInt(), 1, 8);
                    break;
                }
            }
            items.append(QVariantMap{{S("recent"), recent},
                                     {S("id"), S("desktop.app.launch")},
                                     {S("enabled"), true},
                                     {S("kind"), S("app")},
                                     {S("title"), a.value(S("name"))},
                                     {S("subtitle"), S("Launch on ") + h.value(S("endpointName")).toString()},
                                     {S("args"), QVariantMap{{S("endpointId"), ep}, {S("appId"), a.value(S("id"))}}}});
        }
    }
    return items;
}

QVariantList DesktopController::desktopCommands() const {
    QVariantList out;
    for (const PaletteCommand& c : kPaletteCommands) {
        QString binding;
        for (const Binding& b : m_bindings)
            if (!b.remote && b.command == S(c.id) && binding.isEmpty())
                binding = b.keys;
        out.push_back(QVariantMap{{S("id"), S(c.id)}, {S("title"), S(c.title)}, {S("binding"), binding}});
    }
    return out;
}

bool DesktopController::desktopChordPrefix(std::uint32_t heldMods) const {
    if (!m_active || heldMods == 0 || m_panelActive)
        return false;
    for (const Binding& b : m_bindings)
        if ((b.chord.mods & heldMods) == heldMods)
            return true;
    return false;
}

bool DesktopController::desktopKey(const in::KeyEvent& ev, int qtKey, int) {
    if (!m_active)
        return false;
    const std::uint32_t own = in::modifierBitFor(ev.usage);
    // Only a binding explicitly assigned to the guest can send the withheld Meta press.
    if (!ev.pressed && m_remoteKeys.remove(ev.usage))
        return false;
    if (own & in::ModSuper) {
        if (ev.pressed) {
            if (!ev.repeat) {
                m_metaPress = ev;
                m_remoteMeta = false;
                m_metaDown = true;
                m_metaUsed = false;
            }
        } else {
            const bool tap = m_metaDown && !m_metaUsed;
            m_metaDown = false;
            if (m_remoteMeta || (tap && m_settings.value(S("remoteMetaTap")).toBool() && !m_shell->localUiActive())) {
                if (!m_remoteMeta)
                    m_shell->forwardMeta(m_metaPress);
                m_remoteMeta = false;
                return false;
            }
            if (m_switcher.active() && (m_switcherMods & in::ModSuper))
                switcherCommit();
            else if (tap && !m_switcher.active() && m_keyboardMode.isEmpty()) {
                if (m_overview)
                    closeOverview();
                emit launcherRequested();
            }
        }
        return true;
    }
    if (m_metaDown && ev.pressed)
        m_metaUsed = true;
    const bool shift = (ev.modifiers & in::ModShift) != 0;

    if (m_switcher.active()) {
        if (!ev.pressed) {
            if (own & m_switcherMods)
                switcherCommit();  // the modifier that held the switcher open was released
            return true;
        }
        if (own)
            return true;
        switch (qtKey) {
            case Qt::Key_Tab:
            case Qt::Key_QuoteLeft:
                switcherStep(shift ? -1 : 1);
                break;
            case Qt::Key_Backtab:
            case Qt::Key_Left:
            case Qt::Key_Up:
                switcherStep(-1);
                break;
            case Qt::Key_Right:
            case Qt::Key_Down:
                switcherStep(1);
                break;
            case Qt::Key_Escape:
                switcherCancel();
                break;
            case Qt::Key_Return:
            case Qt::Key_Enter:
            case Qt::Key_Space:
                switcherCommit();
                break;
            default:
                break;
        }
        return true;
    }
    if (!m_keyboardMode.isEmpty()) {
        if (ev.pressed && !own) {
            if (qtKey == Qt::Key_Left || qtKey == Qt::Key_Right || qtKey == Qt::Key_Up || qtKey == Qt::Key_Down)
                keyboardNudge(qtKey, shift);
            else if (qtKey == Qt::Key_Return || qtKey == Qt::Key_Enter || qtKey == Qt::Key_Escape)
                setKeyboardMode({});
        }
        return true;
    }

    // The window manager's own shortcuts. Physical keys (usages), so that Shift+digit and layouts do not matter.
    if (ev.pressed && !own) {
        const std::uint32_t mods = (ev.modifiers & (in::ModShift | in::ModCtrl | in::ModAlt | in::ModSuper)) |
                                   (m_metaDown ? in::ModSuper : 0u);
        for (const Binding& b : m_bindings) {
            if (b.chord.key != ev.usage || b.chord.mods != mods)
                continue;
            if (b.remote) {
                if (m_shell->localUiActive())
                    return true;
                if (m_metaDown && !m_remoteMeta) {
                    m_shell->forwardMeta(m_metaPress);
                    m_remoteMeta = true;
                }
                m_remoteKeys.insert(ev.usage);
                return false;
            }
            m_consumedKeys.insert(ev.usage);
            if (ev.repeat && !b.command.startsWith(S("desktop.switcher")))
                return true;
            // The remote saw Alt / Ctrl / Shift go down before the chord was complete: let go of them there.
            if (mods & (in::ModShift | in::ModCtrl | in::ModAlt))
                m_shell->releaseHeldInput();
            m_chordMods = mods;
            desktopCommand(b.command, b.args);
            m_chordMods = 0;
            return true;
        }
    }
    if (!ev.pressed && m_consumedKeys.remove(ev.usage))
        return true;

    if (m_overview) {
        if (ev.pressed && !own) {
            const QString previous = m_overviewFilter;
            if (qtKey == Qt::Key_Backspace && !m_overviewFilter.isEmpty()) {
                m_overviewFilter.chop(m_overviewFilter.back().isLowSurrogate() ? 2 : 1);
            } else if (qtKey == Qt::Key_Escape && !m_overviewFilter.isEmpty()) {
                m_overviewFilter.clear();
            } else if (ev.unicode >= 32 && ev.unicode != 127 && m_overviewFilter.size() < 80 &&
                       !(ev.modifiers & (in::ModCtrl | in::ModAlt | in::ModSuper)) &&
                       !(m_overviewFilter.isEmpty() &&
                         (qtKey == Qt::Key_Space || (qtKey >= Qt::Key_1 && qtKey <= Qt::Key_9)))) {
                m_overviewFilter += QString::fromUcs4(&ev.unicode, 1);
            }
            QStringList ids;  // the windows the overview shows, in its order
            for (const D::Window& w : m_model.windows())
                if (!w.popup && m_model.shownOn(w, m_model.currentDesktop()) &&
                    overviewMatches(m_rows.byId(qs(w.id))) && (w.parentId.empty() || !m_model.find(w.parentId)))
                    ids << qs(w.id);
            if (previous != m_overviewFilter) {
                m_overviewSelection = ids.value(0);
                emit overviewChanged();
                return true;
            }
            const int at = static_cast<int>(ids.indexOf(m_overviewSelection));
            const int n = static_cast<int>(ids.size());
            const auto select = [&](int i) {
                if (n > 0) {
                    m_overviewSelection = ids[((i % n) + n) % n];
                    emit overviewChanged();
                }
            };
            switch (qtKey) {
                case Qt::Key_Escape:
                    closeOverview();
                    break;
                case Qt::Key_Return:
                case Qt::Key_Enter:
                case Qt::Key_Space:
                    if (at >= 0)
                        overviewActivate(m_overviewSelection);
                    break;
                case Qt::Key_Right:
                case Qt::Key_Down:
                case Qt::Key_Tab:
                    select(at + 1);
                    break;
                case Qt::Key_Left:
                case Qt::Key_Up:
                case Qt::Key_Backtab:
                    select(at < 0 ? n - 1 : at - 1);
                    break;
                default:
                    if (qtKey >= Qt::Key_1 && qtKey <= Qt::Key_9)
                        switchDesktop(qtKey - Qt::Key_1);
                    break;
            }
        }
        return true;
    }
    // Unassigned Meta combinations stay local. Other modifiers can still form a guest chord.
    if (m_metaDown && !own) {
        if (ev.pressed)
            m_consumedKeys.insert(ev.usage);
        return true;
    }
    return false;
}

QString DesktopController::contextEndpointId() const {
    if (const QString active = activeWindowId(); !active.isEmpty())
        if (const QString ep = m_rows.byId(active).value(S("endpointId")).toString(); !ep.isEmpty())
            return ep;
    const auto& desktops = m_model.desktops();
    const int current = m_model.currentDesktop();
    if (current >= 0 && current < static_cast<int>(desktops.size()))
        return QString::fromStdString(desktops[static_cast<std::size_t>(current)].endpointId);
    return {};
}

bool DesktopController::desktopCommand(const QString& id, const QVariantMap& args) {
    if (!m_active)
        return false;
    const QString win = args.contains(S("window")) ? args.value(S("window")).toString() : activeId();
    const D::Window* w = m_model.find(str(win));
    const int current = m_model.currentDesktop(), count = static_cast<int>(m_model.desktops().size());
    const auto needWindow = [&] { return w != nullptr; };
    if (id == S("desktop.switcher.next") || id == S("desktop.switcher.previous")) {
        beginSwitcher(D::Switcher::Mode::Windows, id.endsWith(S("previous")), m_chordMods);
    } else if (id == S("desktop.switcher.sameapp")) {
        beginSwitcher(D::Switcher::Mode::SameApp, false, m_chordMods);
    } else if (id == S("desktop.switcher.apps")) {
        beginSwitcher(D::Switcher::Mode::Apps, false, m_chordMods);
    } else if (id == S("desktop.settings") || id == S("desktop.notifications") || id == S("desktop.sessions") ||
               id == S("desktop.clipboard") || id == S("desktop.audio") || id == S("desktop.appearance") ||
               id == S("desktop.shortcuts") || id == S("desktop.machines") || id == S("desktop.help")) {
        emit preferencesRequested(id.mid(8));
    } else if (id == S("desktop.performance")) {
        setSetting(S("performance"), !m_settings.value(S("performance")).toBool());
    } else if (id == S("desktop.window.activate")) {
        if (!w)
            return false;
        restore(win);
    } else if (id == S("desktop.app.launch")) {
        const auto endpoint = args.value(S("endpointId")).toString();
        const auto app = args.value(S("appId")).toString();
        const auto catalogue = m_backend->apps(endpoint);
        if (app.isEmpty() || std::none_of(catalogue.begin(), catalogue.end(), [&](const QVariant& entry) {
                return entry.toMap().value(S("id")).toString() == app;
            }))
            return false;
        launch(endpoint, app);
    } else if (id == S("desktop.overview")) {
        showOverview();
    } else if (id == S("desktop.show")) {
        showDesktop();
    } else if (id == S("desktop.files")) {
        // Use only the active machine's published catalogue. Never select a different machine
        // or send an executable path when the active machine has no known file manager.
        const QString ep = m_backendRows.value(win).value(S("endpointId")).toString();
        if (!ep.isEmpty()) {
            const QStringList names{S("File Explorer"), S("Windows Explorer"), S("Dolphin"),
                                    S("Files"),         S("Thunar"),           S("Nemo"),
                                    S("Finder"),        S("File Manager")};
            for (const auto& app : m_backend->apps(ep)) {
                const auto entry = app.toMap();
                if (names.contains(entry.value(S("name")).toString(), Qt::CaseInsensitive))
                    return desktopCommand(S("desktop.app.launch"),
                                          {{S("endpointId"), ep}, {S("appId"), entry.value(S("id"))}});
            }
        }
        emit launcherRequested();
    } else if (id == S("desktop.launcher")) {
        emit launcherRequested();
    } else if (id == S("desktop.layout.apply")) {
        applyMyLayout();
    } else if (id == S("desktop.add")) {
        addDesktop();
        switchDesktop(static_cast<int>(m_model.desktops().size()) - 1);
    } else if (id == S("desktop.remove")) {
        removeDesktop(args.contains(S("index")) ? args.value(S("index")).toInt() - 1 : current);
    } else if (id == S("desktop.switch")) {
        switchDesktop(args.value(S("index")).toInt() - 1);  // 1-based, as on the keys
    } else if (id ==
               S("desktop.endpoint.show")) {  // an endpoint's own desktop (shown if hidden), e.g. to send Ctrl+Alt+Del
        return goToEndpoint(args.value(S("endpointId")).toString());
    } else if (id == S("desktop.switch.next")) {
        switchDesktop(std::min(current + 1, count - 1));
    } else if (id == S("desktop.switch.previous")) {
        switchDesktop(std::max(current - 1, 0));
    } else if (id == S("desktop.window.close")) {
        if (!needWindow())
            return false;
        close(win);
    } else if (id == S("desktop.window.maximise")) {
        if (!needWindow())
            return false;
        toggleMaximise(win);
    } else if (id == S("desktop.window.minimise")) {
        if (!needWindow())
            return false;
        minimise(win);
    } else if (id == S("desktop.window.menu")) {
        if (!needWindow())
            return false;
        emit windowMenuRequested(win);
    } else if (id == S("desktop.window.move") || id == S("desktop.window.resize")) {
        if (!needWindow() || w->shared.maximised || w->tile)
            return false;
        activate(win);
        setKeyboardMode(id.endsWith(S("move")) ? S("move") : S("resize"));
    } else if (id == S("desktop.window.ontop")) {
        if (!needWindow())
            return false;
        setAlwaysOnTop(win, !w->alwaysOnTop);
    } else if (id == S("desktop.window.sticky")) {
        if (!needWindow())
            return false;
        setSticky(win, !w->sticky);
    } else if (id.startsWith(S("desktop.window.snap."))) {
        if (!needWindow())
            return false;
        const QString what = id.mid(20);
        if (what == S("left") || what == S("right") || what == S("up") || what == S("down"))
            snapKey(win, what);
        else
            snap(win, what);
    } else if (id == S("desktop.window.to_desktop")) {
        if (!needWindow())
            return false;
        moveWindowToDesktop(win, args.value(S("index")).toInt() - 1);
    } else if (id == S("desktop.window.to_desktop.next") || id == S("desktop.window.to_desktop.previous")) {
        if (!needWindow())
            return false;
        const int target = std::clamp(w->desktop + (id.endsWith(S("next")) ? 1 : -1), 0, count - 1);
        moveWindowToDesktop(win, target);
        switchDesktop(target);  // follow the window
        activate(win);
    } else if (id == S("desktop.window.to_display.next") || id == S("desktop.window.to_display.previous") ||
               id == S("desktop.window.to_display")) {
        const int n = static_cast<int>(m_model.displays().size());
        if (!needWindow() || n < 2)
            return false;
        int at = 0;
        for (int i = 0; i < n; ++i)
            if (m_model.displays()[static_cast<std::size_t>(i)].id == w->display)
                at = i;
        const int index = id == S("desktop.window.to_display") ? args.value(S("display"), -1).toInt()
                                                               : (at + (id.endsWith(S("next")) ? 1 : n - 1)) % n;
        if (index < 0 || index >= n || w->popup || w->fill)
            return false;
        const D::Display& to = m_model.displays()[static_cast<std::size_t>(index)];
        if (w->tile) {
            m_model.find(w->id)->display = to.id;
        } else if (w->snap != D::SnapSlot::None) {
            requestGeometry(win, m_model.snapTo(w->id, w->snap, to.id));
        } else if (w->shared.maximised) {
            m_model.find(w->id)->display = to.id;
            maximise(win, true);  // the other display's work area
        } else {
            // Same relative place on the other display.
            const D::Rect from = m_model.workArea(w->display), f = m_model.frameRect(*w), ta = to.workArea();
            const D::Rect moved{ta.x + (f.x - from.x) * ta.w / std::max(1, from.w),
                                ta.y + (f.y - from.y) * ta.h / std::max(1, from.h), f.w, f.h};
            m_model.moveTo(w->id, D::clampToReachable(moved, {to}, m_model.frameMetrics().title).topLeft());
        }
        schedulePlacementSave(win);
        publish();
    } else {
        return false;
    }
    return true;
}

void DesktopController::noteSharedTyping(const QString& windowId) {
    // ADR 0010 decision 4: typing into a window another client is focused on is allowed, and said once.
    const QVariantMap row = m_backendRows.value(windowId);
    m_launchFocus.invalidate();  // the user has resumed typing before a launch completed
    const bool other = row.value(S("focusedByOther")).toBool();
    if ((!other && !m_sharedWith.contains(windowId)) || m_sharedNoticeShown.contains(windowId))
        return;
    m_sharedNoticeShown.insert(windowId);
    const QString name = other ? row.value(S("focusClientName")).toString().left(64) : m_sharedWith.take(windowId);
    emit m_backend->notification(S("info"), S("Shared with ") + (name.isEmpty() ? S("another client") : name),
                                 S("“%1” also has their focus. You are both typing into it; the last key wins.")
                                     .arg(row.value(S("title")).toString().left(80)));
    emit sharedTypingNoticed(windowId, name);
}

// ---------------- agentless endpoints as virtual desktops (ADR 0011) ----------------

QString DesktopController::defaultEndpointView(const QVariantMap& e) const {
    if (e.isEmpty() || e.value(S("kind")).toString() == S("projection"))
        return S("off");
    const QString hostView = e.value(S("hostView")).toString();
    if (hostView == S("both") || hostView == S("desktop"))
        return S("desktop");
    if (hostView == S("apps"))
        return S("off");
    // Configuration-derived first (no reshuffling while a session connects), then what is live.
    const QString tier = e.value(S("tier")).toString();
    // ADR 0013: a remotewm-host that grants the native stream but not the seamless windows shows its desktop.
    if (tier == S("remotewm_host") && e.value(S("streamAvailable")).toBool() &&
        !e.value(S("companionScopes")).toStringList().contains(S("seamless")))
        return S("desktop");
    if (tier == S("remotewm_host") || tier == S("agentless_rdp_remoteapp"))
        return S("off");
    if (!e.value(S("seamlessSource")).toString().isEmpty())
        return S("off");
    const QString mode = e.value(S("seamlessMode")).toString();
    if (tier.isEmpty() && (mode == S("region_carved") || mode == S("per_window_capture")))
        return S("off");
    return S("desktop");
}

QString DesktopController::endpointView(const QString& endpointId) const {
    const auto it = m_endpointViews.constFind(endpointId);
    const QVariantMap e = m_backend->endpoint(endpointId);
    const QString view = it != m_endpointViews.constEnd() ? *it : defaultEndpointView(e);
    // ADR 0014: while the endpoint shows its lock / sign-in screen or a secure desktop (in the stream), its desktop is
    // shown as its RemoteWM desktop even if the user hid it: that is where it is unlocked. Back at the user's desktop
    // the user's choice applies again.
    if (view == S("off") && consoleNeedsDesktop(e))
        return S("desktop");
    return view;
}

bool DesktopController::consoleNeedsDesktop(const QVariantMap& e) {
    const QString c = e.value(S("consoleState")).toString();
    return !c.isEmpty() && c != S("user") && e.value(S("displayTransport")).toString() == S("remotewm_stream");
}

void DesktopController::setEndpointView(const QString& endpointId, const QString& view) {
    if (endpointId.isEmpty() || (view != S("desktop") && view != S("window") && view != S("off")))
        return;
    if (endpointView(endpointId) == view && m_endpointViews.contains(endpointId))
        return;
    m_endpointViews.insert(endpointId, view);
    m_rdResizeSent.remove(endpointId);
    scheduleStateSave();
    if (m_active) {
        syncWindows();
        if (view == S("desktop"))
            goToEndpoint(endpointId);
        else if (view == S("window"))
            activate(S("rd:") + endpointId);
    }
}

bool DesktopController::goToEndpoint(const QString& endpointId) {
    if (!m_active)
        return false;
    if (endpointView(endpointId) == S("off")) {
        setEndpointView(endpointId, S("desktop"));
        return m_model.endpointDesktop(str(endpointId)) >= 0;
    }
    const int idx = m_model.endpointDesktop(str(endpointId));
    if (idx >= 0)
        m_model.setCurrentDesktop(idx);
    if (m_model.find(str(S("rd:") + endpointId)))
        activate(S("rd:") + endpointId);
    else
        publish();
    return idx >= 0 || m_model.find(str(S("rd:") + endpointId));
}

QVariantList DesktopController::remoteDesktopRows() const {
    QVariantList out;
    const D::Rect wa =
        m_model.displays().empty() ? D::Rect{0, 0, 1280, 800} : m_model.workArea(m_model.primaryDisplay());
    for (const QVariantMap& e : m_backend->endpoints()->rows()) {
        const QString id = e.value(S("id")).toString();
        if (id.isEmpty() || e.value(S("kind")).toString() == S("projection") || endpointView(id) == S("off"))
            continue;
        const QString sid = e.value(S("sessionId")).toString();
        const QString surface = sid.isEmpty() ? QString() : e.value(S("surfaceId")).toString();
        int rw = e.value(S("remoteWidth")).toInt(), rh = e.value(S("remoteHeight")).toInt();
        if (rw < 64 || rh < 64 || surface.isEmpty()) {  // offline / connecting: a placeholder of the work area
            rw = std::max(320, wa.w);
            rh = std::max(200, wa.h);
        }
        const QString name = e.value(S("name")).toString().left(80);
        out.push_back(QVariantMap{{S("id"), S("rd:") + id},
                                  {S("endpointId"), id},
                                  {S("endpointName"), name},
                                  {S("hostColor"), hostColor(id, {})},
                                  {S("sessionId"), surface.isEmpty() ? QString() : sid},
                                  {S("windowId"), static_cast<qulonglong>(0)},
                                  {S("title"), name},
                                  {S("app"), S("Remote desktop")},
                                  {S("wmClass"), S("remotewm-remote-desktop")},
                                  {S("state"), S("normal")},
                                  {S("pixelSource"), S("crop")},
                                  {S("surfaceId"), surface},
                                  {S("popup"), false},
                                  {S("parentId"), QString()},
                                  {S("z"), 0},
                                  {S("sx"), 0},
                                  {S("sy"), 0},
                                  {S("sw"), rw},
                                  {S("sh"), rh},
                                  {S("rx"), 0},
                                  {S("ry"), 0},
                                  {S("rw"), rw},
                                  {S("rh"), rh},
                                  {S("remoteDesktop"), true},
                                  {S("stateLabel"), e.value(S("state")).toString().left(40)},
                                  {S("inputRole"), QString()},
                                  {S("viewOnly"), false}});
    }
    return out;
}

void DesktopController::syncRemoteDesktops() {
    const QVariantList rows = remoteDesktopRows();
    bool changed = false;
    const bool endpointsKnown = !m_backend->endpoints()->rows().isEmpty();
    for (int i = static_cast<int>(m_model.desktops().size()) - 1; i >= 0; --i) {
        const QString ep = qs(m_model.desktops()[static_cast<std::size_t>(i)].endpointId);
        if (ep.isEmpty())
            continue;
        const QVariantMap e = m_backend->endpoint(ep);
        // An endpoint that is offline keeps its slot (no reshuffling); one that was deleted, or whose desktop the
        // user switched off / to a window, gives it up.
        if ((endpointsKnown && e.isEmpty()) || (!e.isEmpty() && endpointView(ep) != S("desktop"))) {
            if (m_model.desktops().size() <= 1)
                m_model.addDesktop();
            m_model.removeDesktop(i);
            changed = true;
        }
    }
    for (const QVariant& v : rows) {
        const QVariantMap r = v.toMap();
        const QString ep = r.value(S("endpointId")).toString();
        if (endpointView(ep) == S("desktop") && m_model.endpointDesktop(str(ep)) < 0) {
            if (m_model.addDesktop(str(r.value(S("endpointName")).toString().left(64)), str(ep)) >= 0)
                changed = true;
        }
    }
    if (changed) {
        scheduleStateSave();
        ++m_displayRevision;
    }
    m_backend->setExtraWindowRows(rows);
}

void DesktopController::applyEndpointView(D::Window* w, const QVariantMap& row) {
    if (!w)
        return;
    const QString ep = row.value(S("endpointId")).toString();
    const int idx = m_model.endpointDesktop(str(ep));
    if (endpointView(ep) == S("desktop") && idx >= 0) {
        w->fill = true;
        w->desktop = idx;
        w->sticky = false;
        w->snap = D::SnapSlot::None;
        if (!m_model.display(w->display))
            w->display = m_model.primaryDisplay();
    } else if (w->fill) {
        w->fill = false;
        w->desktop = m_model.isRemoteDesktop(m_model.currentDesktop()) ? 0 : m_model.currentDesktop();
        const D::Rect wa = m_model.workArea(w->display);
        w->pos = {wa.x + 40, wa.y + 40};
    }
}

void DesktopController::fitRemoteDesktops() {
    const auto& displays = m_workspace->topology().displays;
    for (const D::Window& w : m_model.windows()) {
        if (!w.fill)
            continue;
        const QString id = qs(w.id), ep = qs(w.endpointId);
        const QVariantMap row = m_backendRows.value(id), e = m_backend->endpoint(ep);
        const QString sid = row.value(S("sessionId")).toString();
        if (sid.isEmpty() || !e.value(S("dynamicResolution")).toBool())
            continue;
        const double scale = w.display >= 0 && w.display < static_cast<int>(displays.size())
                                 ? std::max(1.0, displays[static_cast<std::size_t>(w.display)].scale)
                                 : 1.0;
        const D::Rect wa = m_model.workArea(w.display);
        const QSize want(static_cast<int>(std::lround(wa.w * scale)) & ~1, static_cast<int>(std::lround(wa.h * scale)));
        if (want.width() < 200 || want.height() < 200)
            continue;
        if (want == QSize(e.value(S("remoteWidth")).toInt(), e.value(S("remoteHeight")).toInt()) ||
            m_rdResizeSent.value(ep) == want) {
            m_rdResizeSent.insert(ep, want);
            continue;
        }
        m_rdResizeSent.insert(ep, want);
        m_backend->requestRemoteResize(remotewm::shell::idFrom<remotewm::SessionId>(sid), want);
    }
}

QVariantList DesktopController::mergedHosts() const {
    QVariantList out = m_backend->hostStats();
    QSet<QString> seen;
    for (QVariant& v : out) {
        QVariantMap h = v.toMap();
        const QString ep = h.value(S("endpointId")).toString();
        seen.insert(ep);
        h.insert(S("desktopIndex"), m_model.endpointDesktop(str(ep)));
        v = h;
    }
    for (const QVariantMap& e : m_backend->endpoints()->rows()) {
        const QString ep = e.value(S("id")).toString();
        if (ep.isEmpty() || seen.contains(ep) || e.value(S("kind")).toString() == S("projection"))
            continue;
        if (e.value(S("seamlessSource")).toString() != S("rail") && endpointView(ep) == S("off"))
            continue;  // a seamless host without statistics: nothing to show or do here
        const bool online = !e.value(S("sessionId")).toString().isEmpty();
        QVariantMap h{{S("endpointId"), ep},
                      {S("endpointName"), e.value(S("name")).toString().left(80)},
                      {S("hostColor"), hostColor(ep, {})},
                      {S("hostname"), e.value(S("name")).toString().left(80)},
                      {S("online"), online},
                      {S("tierLabel"), e.value(S("tierLabel")).toString()},
                      {S("desktopIndex"), m_model.endpointDesktop(str(ep))}};
        if (e.value(S("seamlessSource")).toString() == S("rail")) {
            // RemoteApp: launches the pinned programs; no load figures (RDP has none).
            h.insert(S("canLaunch"), true);
            h.insert(S("remoteApp"), true);
        } else {
            h.insert(S("canLaunch"), false);
            h.insert(S("remoteDesktop"), true);
            h.insert(S("reason"), online ? S("Remote desktop · click to switch to it") : S("Remote desktop · offline"));
        }
        out.push_back(h);
    }
    return out;
}

void DesktopController::refuse(const QString& title, const QString& body) {
    emit m_backend->notification(S("warn"), title, body);
}
