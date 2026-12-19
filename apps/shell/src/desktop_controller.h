// Desktop mode (ADR 0010): the single QML-facing object of the window manager, context property `desktop`.
// It binds remotewm::desktop (window model, snapping, placement matching, Alt+Tab, task bar grouping) to the shell:
// remote windows come from backend.remoteWindows, input goes through ShellController (the same path seamless
// windows use), shared-size requests go to backend.windowSizeCommand, and local state (position, virtual desktop,
// stacking, minimised, …) never leaves this client except as placement history.
//
// Coordinates are the controller's logical desktop space (the display topology's coordinates). A desktop surface
// for display N draws a window at (row.x - displayRect(N).x, row.y - displayRect(N).y).
#pragma once
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QQuickItem>
#include <QRect>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <memory>

#include "remotewm/desktop/placement.h"
#include "remotewm/desktop/switcher.h"
#include "remotewm/desktop/taskbar.h"
#include "remotewm/desktop/window_model.h"
#include "shell_backend.h"
#include "shell_controller.h"
#include "variant_list_model.h"
#include "workspace_controller.h"

class QQmlEngine;

class DesktopController : public QObject, public DesktopHooks {
    Q_OBJECT
    // window row: id, endpointId, endpointName, hostColor, title, appKey, iconUrl, desktop(int), minimised,
    //   maximised, active (locally focused), urgent, focusedByOther, focusClientName, focusClientColor, surfaceId,
    //   x, y, w, h (frame rectangle in desktop coordinates), z (higher = nearer), sticky, alwaysOnTop.
    // Additions: appName, displayId, visible (on the current desktop and not minimised), popup, parentId, modal,
    //   decorated, fullscreen, snap ("" | left | top-left | …), pending (a local resize awaits the endpoint),
    //   sizeWithheld (history wants another size; see applyMyLayout), contentX/Y/W/H (where the pixels are drawn),
    //   areaX/Y/W/H (the frame's content area), scale, letterboxed, remoteW, remoteH, ownSurface, sourceX/Y/W/H
    //   (crop of surfaceId when !ownSurface), live (endpoint pixels are live), minW/minH.
    Q_PROPERTY(VariantListModel* windows READ windows CONSTANT)
    // [{key, endpointId, endpointName, hostColor, appKey, appId, name, iconUrl, pinned, running, active, urgent,
    //   windowIds[]}]
    Q_PROPERTY(QVariantList taskbarEntries READ taskbarEntries NOTIFY taskbarEntriesChanged)
    Q_PROPERTY(QVariantList desktops READ desktops NOTIFY desktopsChanged)  // [{index, name, windowCount}]
    Q_PROPERTY(int currentDesktop READ currentDesktop WRITE switchDesktop NOTIFY currentDesktopChanged)
    Q_PROPERTY(QVariantList hosts READ hosts NOTIFY hostsChanged)  // backend.hostStats() rows
    Q_PROPERTY(
        QVariantList recentApps READ recentApps NOTIFY recentAppsChanged)  // [{endpointId, appId, name, iconUrl}]
    // {taskbarPosition("bottom"|"top"), taskbarHeight(int), groupTaskbar(bool), showHostLabels(bool),
    //  switcherAllDesktops(bool)}
    Q_PROPERTY(QVariantList notices READ notices NOTIFY noticesChanged)
    Q_PROPERTY(QString startupSession READ startupSession NOTIFY settingsChanged)
    Q_PROPERTY(QString restoreStatus READ restoreStatus NOTIFY restoreStatusChanged)
    Q_PROPERTY(QString undoRemovalLabel READ undoRemovalLabel NOTIFY settingsChanged)
    Q_PROPERTY(QVariantMap sessions READ sessions NOTIFY settingsChanged)
    Q_PROPERTY(QVariantMap rules READ rules NOTIFY settingsChanged)
    Q_PROPERTY(QVariantMap settings READ settings NOTIFY settingsChanged)
    // ---- additions to the contract ----
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)  // desktop mode is the current display mode
    Q_PROPERTY(QString activeWindowId READ activeWindowId NOTIFY activeWindowChanged)
    Q_PROPERTY(QString peekId READ peekId WRITE setPeekId NOTIFY peekChanged)
    // {open, index, mode("windows"|"sameapp"|"apps"), items:[window rows]}
    Q_PROPERTY(QVariantMap switcher READ switcher NOTIFY switcherChanged)
    Q_PROPERTY(QString overviewFilter READ overviewFilter NOTIFY overviewChanged)
    Q_PROPERTY(bool overviewOpen READ overviewOpen NOTIFY overviewChanged)
    Q_PROPERTY(QString overviewSelection READ overviewSelection NOTIFY overviewChanged)
    Q_PROPERTY(bool showingDesktop READ showingDesktop NOTIFY desktopsChanged)
    // {visible, displayId, slot, x, y, w, h} while a title bar is dragged against a screen edge
    Q_PROPERTY(QVariantMap snapPreview READ snapPreview NOTIFY snapPreviewChanged)
    // "" | "move" | "resize": the active window is being moved / resized with the arrow keys
    Q_PROPERTY(QString keyboardMode READ keyboardMode NOTIFY keyboardModeChanged)
    // Stored sizes were not sent to the endpoints because another client is attached ("Apply my layout").
    Q_PROPERTY(bool layoutPending READ layoutPending NOTIFY layoutPendingChanged)
    Q_PROPERTY(QVariantList keymap READ keymap NOTIFY keymapChanged)               // [{keys, command, args, title}]
    Q_PROPERTY(QVariantMap frameMetrics READ frameMetrics NOTIFY settingsChanged)  // {title, border}
    Q_PROPERTY(QVariantMap clientIdentity READ clientIdentity NOTIFY hostsChanged)
    // -1 / +1: direction of the last desktop switch (for the transition), with a counter that changes every time
    Q_PROPERTY(int switchDirection READ switchDirection NOTIFY currentDesktopChanged)
    // A panel popup or the launcher holds the keyboard (set by the desktop surface).
    Q_PROPERTY(bool panelActive READ panelActive WRITE setPanelActive NOTIFY panelActiveChanged)
    Q_PROPERTY(int displayRevision READ displayRevision NOTIFY displaysChanged)

public:
    DesktopController(ShellBackend* backend, WorkspaceController* workspace, ShellController* shell,
                      QObject* parent = nullptr);
    ~DesktopController() override;

    VariantListModel* windows() { return &m_rows; }
    QVariantList taskbarEntries() const { return m_taskbarRows; }
    QVariantList desktops() const { return m_desktopRows; }
    int currentDesktop() const { return m_model.currentDesktop(); }
    QVariantList hosts() const { return m_hosts; }
    QVariantList recentApps() const { return m_recentApps; }
    QVariantMap settings() const { return m_settings; }
    bool active() const { return m_active; }
    QString activeWindowId() const { return QString::fromStdString(m_model.active()); }
    QString peekId() const { return m_peekId; }
    void setPeekId(const QString& id);
    QVariantMap switcher() const { return m_switcherState; }
    bool overviewOpen() const { return m_overview; }
    QString overviewFilter() const { return m_overviewFilter; }
    Q_INVOKABLE bool overviewMatches(const QVariantMap& row) const;
    QString overviewSelection() const { return m_overviewSelection; }
    bool showingDesktop() const { return m_model.showingDesktop(); }
    QVariantMap snapPreview() const { return m_snapPreview; }
    QString keyboardMode() const { return m_keyboardMode; }
    bool layoutPending() const { return !m_withheld.isEmpty(); }
    QVariantList keymap() const;
    QVariantList notices() const { return m_notices; }
    QVariantMap sessions() const { return m_sessions; }
    QVariantMap rules() const { return m_rules; }
    Q_INVOKABLE void clearNotices();
    Q_INVOKABLE bool saveSession(const QString& name) { return saveSessionWithFeedback(name).isEmpty(); }
    Q_INVOKABLE QString saveSessionWithFeedback(const QString& name);
    QString undoRemovalLabel() const;
    Q_INVOKABLE QString undoRemoval();
    Q_INVOKABLE void restoreSession(const QString& name);
    QString startupSession() const { return m_startupSession; }
    QString restoreStatus() const { return m_restoreStatus; }
    Q_INVOKABLE void setStartupSession(const QString& name);
    Q_INVOKABLE void cancelRestore();
    Q_INVOKABLE void removeSession(const QString& name);
    Q_INVOKABLE void removeRule(const QString& key);
    Q_INVOKABLE QVariantMap performance() const;
    QVariantMap frameMetrics() const;
    QVariantMap clientIdentity() const { return m_backend->clientIdentity(); }
    int switchDirection() const { return m_switchDirection; }
    bool panelActive() const { return m_panelActive; }
    void setPanelActive(bool active);
    int displayRevision() const { return m_displayRevision; }

    // ---- contract: windows ----
    Q_INVOKABLE void activate(const QString& id);
    Q_INVOKABLE void toggleMinimise(const QString& id);  // task bar click: active -> minimise, else activate
    Q_INVOKABLE void minimise(const QString& id);        // local only: the stream pauses, the endpoint is not told
    Q_INVOKABLE void close(const QString& id);           // shared
    Q_INVOKABLE void toggleMaximise(const QString& id);  // shared
    Q_INVOKABLE void showDesktop();
    Q_INVOKABLE void showOverview();  // toggles
    // ---- contract: desktops ----
    Q_INVOKABLE void switchDesktop(int index);
    Q_INVOKABLE void addDesktop();
    Q_INVOKABLE void removeDesktop(int index);
    Q_INVOKABLE void renameDesktop(int index, const QString& name);
    Q_INVOKABLE void setDesktopTiled(int index, bool enabled);
    Q_INVOKABLE void moveWindowToDesktop(const QString& id, int index);
    // ---- contract: task bar, launcher ----
    Q_INVOKABLE void pin(const QString& endpointId, const QString& appId);
    Q_INVOKABLE void unpin(const QString& endpointId, const QString& appId);
    Q_INVOKABLE bool createShortcut(const QString& endpointId, const QString& appId);
    Q_INVOKABLE void launch(const QString& endpointId, const QString& appId);
    Q_INVOKABLE void reorderTaskbar(const QString& key, int toIndex);
    Q_INVOKABLE QVariantList apps(const QString& endpointId);
    Q_INVOKABLE void setSetting(const QString& key, const QVariant& value);
    // Work area (display minus the task bar strut) and whole rectangle of a display, desktop coordinates.
    Q_INVOKABLE QRectF workArea(int displayId) const;
    // Live thumbnail of a window for a QML item: the window's live content Item (use it as the sourceItem of a
    // ShaderEffectSource), or — with the software scene graph, where that is unavailable — an image:// URL of
    // its latest frame. "" when there is none. A RemoteSurface-based alternative: thumbnailInfo().
    Q_INVOKABLE QVariant thumbnailSource(const QString& windowId) const;

    // ---- additions ----
    Q_INVOKABLE QRectF displayRect(int displayId) const;
    // {surfaceId, sourceRect, width, height}: feed a RemoteSurface (see qml/desktop/WindowThumbnail.qml).
    Q_INVOKABLE QVariantMap thumbnailInfo(const QString& windowId) const;
    Q_INVOKABLE QVariantList presence(const QString& endpointId) const { return m_backend->presence(endpointId); }
    Q_INVOKABLE void restore(const QString& id);  // un-minimise and activate
    Q_INVOKABLE void setAlwaysOnTop(const QString& id, bool on);
    Q_INVOKABLE void setSticky(const QString& id, bool on);  // on all desktops
    Q_INVOKABLE void moveDesktop(int from, int to);
    // slot: left | right | top-left | … | third-left | … | maximised | none (restore)
    Q_INVOKABLE void snap(const QString& id, const QString& slot);
    Q_INVOKABLE void snapKey(const QString& id, const QString& direction);  // left | right | up | down
    // Title-bar drag (pointer in desktop coordinates). A snapped or maximised window is released first.
    Q_INVOKABLE void beginDrag(const QString& id, qreal pointerX, qreal pointerY);
    Q_INVOKABLE void dragTo(const QString& id, qreal pointerX, qreal pointerY);
    Q_INVOKABLE void endDrag(const QString& id, qreal pointerX, qreal pointerY);
    // Edge / corner resize. edges: 1 left | 2 right | 4 top | 8 bottom. The frame follows at once (pending size),
    // the endpoint is asked for the content size (shared) and every client follows when it reports it.
    Q_INVOKABLE void beginResize(const QString& id, int edges);
    Q_INVOKABLE void resizeBy(const QString& id, qreal dx, qreal dy);
    Q_INVOKABLE void endResize(const QString& id);
    Q_INVOKABLE void moveWindow(const QString& id, qreal x, qreal y);  // frame top-left
    // Title-bar context menu: [{action, label, checked, enabled, separator, arg}] and its dispatcher.
    Q_INVOKABLE QVariantList windowMenu(const QString& id) const;
    Q_INVOKABLE void windowAction(const QString& id, const QString& action, const QVariant& arg = {});
    Q_INVOKABLE void applyMyLayout();  // send the stored sizes although another client is attached
    // Alt+Tab from the pointer / tests.
    Q_INVOKABLE void switcherStep(int delta);
    Q_INVOKABLE void switcherSelect(int index);
    Q_INVOKABLE void switcherCommit();
    Q_INVOKABLE void switcherCancel();
    Q_INVOKABLE void closeOverview();
    Q_INVOKABLE void overviewActivate(const QString& id);
    // The desktop surface of a display reports its size (a windowed surface is smaller than its display) and the
    // live content item of each window it draws.
    Q_INVOKABLE void setSurfaceSize(int displayId, qreal width, qreal height);
    Q_INVOKABLE void registerContentItem(const QString& windowId, QQuickItem* item);
    Q_INVOKABLE void unregisterContentItem(const QString& windowId, QQuickItem* item);
    // qrc URL of a panel component ("Taskbar", "StartMenu") when the panel stream's files are built in, else "".
    Q_INVOKABLE QString panelUrl(const QString& name) const;
    Q_INVOKABLE void syncNow();  // read backend.remoteWindows now (it is otherwise read once it has settled)
    Q_INVOKABLE bool runCommand(const QString& id, const QVariantMap& args = {}) { return desktopCommand(id, args); }
    // ---- agentless endpoints (ADR 0011) ----
    // How an endpoint's whole remote desktop is shown: "desktop" (its own virtual desktop, filling the work area),
    // "window" (a framed window on any desktop) or "off". Default: "desktop" for an endpoint without seamless
    // windows (no agent, no RemoteApp), "off" for the others. Persisted per topology.
    Q_INVOKABLE QString endpointView(const QString& endpointId) const;
    static bool consoleNeedsDesktop(const QVariantMap& endpoint);  // ADR 0014: lock / sign-in screen in the stream
    Q_INVOKABLE void setEndpointView(const QString& endpointId, const QString& view);
    // Switches to the endpoint's remote desktop (or activates its window). False when it has neither.
    Q_INVOKABLE bool goToEndpoint(const QString& endpointId);

    // DesktopHooks
    bool desktopKey(const remotewm::input::KeyEvent& ev, int qtKey, int qtModifiers) override;
    bool desktopCommand(const QString& id, const QVariantMap& args) override;
    QVariantList desktopCommands() const override;
    QVariantList desktopSearchItems() const override;
    Q_INVOKABLE void setRemoteBinding(int index, bool remote);
    Q_INVOKABLE QString rebind(int index, const QString& sequence);
    Q_INVOKABLE void resetBindings();
    bool desktopChordPrefix(std::uint32_t heldMods) const override;
    QString contextEndpointId() const override;

    // Registers the image provider behind thumbnailSource()'s URL form.
    static void installImageProvider(QQmlEngine* engine);
    const remotewm::desktop::WindowModel& model() const { return m_model; }
    QString topologyFingerprint() const { return m_topology; }
    void flushPersistence();  // write pending placement / desktop-state saves now (tests, shutdown)
    void setSaveDelayMs(int ms) { m_saveTimer.setInterval(ms); }
    void setSaveDeadlineMs(int ms) { m_saveDeadline.setInterval(ms); }

signals:
    void taskbarEntriesChanged();
    void desktopsChanged();
    void currentDesktopChanged();
    void hostsChanged();
    void appsChanged(const QString& endpointId);
    void recentAppsChanged();
    void restoreStatusChanged();
    void settingsChanged();
    void noticesChanged();
    void preferencesRequested(const QString& page);
    void launcherRequested();  // Meta tapped on its own (or the launcher shortcut)
    void activeChanged();
    void activeWindowChanged();
    void switcherChanged();
    void peekChanged();
    void overviewChanged();
    void snapPreviewChanged();
    void keyboardModeChanged();
    void layoutPendingChanged();
    void keymapChanged();
    void panelActiveChanged();
    void displaysChanged();
    void windowMenuRequested(const QString& id);  // keyboard shortcut for the title-bar menu
    void sharedTypingNoticed(const QString& windowId, const QString& clientName);  // the one-off "shared with" notice

private:
    struct Meta {
        QString endpointId, appKey, titleKey, appName, appId;
        QString placementId;  // history row of this topology the window was restored from (updated in place)
        QSize normalSize;     // content size while neither maximised nor snapped
        int ordinal = 0;
        bool placed = false;  // a top-level window with placement history (not a popup or a dialog)
        bool initialUrgency = false;
    };
    struct Binding {
        remotewm::input::KeyChord chord;
        QString keys, command, title;
        QVariantMap args;
        bool remote = false;
    };
    struct Drag {
        QString id;
        QPointF grab;  // pointer offset inside the frame
        bool moved = false;
    };
    struct Resize {
        QString id;
        remotewm::desktop::Rect start;
        unsigned edges = 0;
        QSize lastSent;
    };

    void setActive(bool active);
    void syncDisplays();
    void syncWindows();
    void placeNew(remotewm::desktop::Window& w, Meta& meta, const QVariantMap& row, bool explicitApply);
    void publish(bool stackOnly = false);
    void publishGeometry(const QString& id);
    QVariantMap windowRow(const remotewm::desktop::Window& w, int z) const;
    void applyActivation();
    void reportTiers();
    void loadState();
    void scheduleSave() {
        m_saveTimer.start();
        if (!m_saveDeadline.isActive())
            m_saveDeadline.start();
    }
    void scheduleStateSave() {
        m_stateDirty = true;
        scheduleSave();
    }
    void schedulePlacementSave(const QString& id);
    void savePlacement(const QString& id);
    QVariantMap stateDocument() const;
    void sendSize(const QString& id, const QString& action, const QSize& size);
    void requestGeometry(const QString& id, const remotewm::desktop::GeometryRequest& req);
    void maximise(const QString& id, bool on);
    void beginSwitcher(remotewm::desktop::Switcher::Mode mode, bool backward, std::uint32_t heldMods);
    void updateSwitcherState();
    void updateDesktopUi();
    void setKeyboardMode(const QString& mode);
    void keyboardNudge(int qtKey, bool fine);
    void setSnapPreview(const QVariantMap& p);
    bool applySetting(const QString& key, const QVariant& value);
    void buildKeymap();
    bool onlyClient(const QString& endpointId) const;
    QString endpointName(const QString& endpointId, const QVariantMap& row) const;
    QString hostColor(const QString& endpointId, const QVariantMap& row) const;
    QString appIconUrl(const QString& endpointId, const QString& appId) const;
    QString taskbarName(const QString& endpointId, const remotewm::desktop::TaskbarEntry& entry);
    QString windowIconUrl(const QString& id, const QString& endpointId, const QString& appId) const;
    void noteSharedTyping(const QString& windowId);
    QString defaultEndpointView(const QVariantMap& endpoint) const;
    QVariantList remoteDesktopRows() const;
    void syncRemoteDesktops();  // desktops of agentless endpoints + their window rows (backend extra rows)
    void applyEndpointView(remotewm::desktop::Window* w, const QVariantMap& row);
    void fitRemoteDesktops();  // ask dynamic resolution for the work area of fill windows
    QVariantList mergedHosts() const;
    void refuse(const QString& title, const QString& body);
    QString activeId() const { return QString::fromStdString(m_model.active()); }

    ShellBackend* m_backend;
    WorkspaceController* m_workspace;
    ShellController* m_shell;
    remotewm::desktop::WindowModel m_model;
    remotewm::desktop::Switcher m_switcher;
    remotewm::desktop::Taskbar m_taskbar;
    VariantListModel m_rows;
    QHash<QString, Meta> m_meta;
    QHash<QString, QVariantMap> m_backendRows;  // last backend row per window
    QHash<QString, QSize> m_withheld;           // stored size not applied: another client is attached
    QHash<QString, bool> m_withheldMaximise;
    QHash<QString, QString> m_tiers;
    QElapsedTimer m_launchFocus;
    QString m_launchEndpoint, m_launchAppKey;
    QString m_peekId;
    QSet<QString> m_pendingAttention;
    QHash<QString, QString> m_sharedWith;  // active window -> the client whose remote focus our activation took
    QHash<QString, QPointer<QQuickItem>> m_contentItems;
    QHash<int, QSizeF> m_surfaceSizes;
    QSet<QString> m_dirtyPlacements, m_sharedNoticeShown, m_appsRequested, m_onlineHosts;
    QHash<QString, QHash<QString, QString>> m_taskNames;  // endpoint -> normalized catalogue id -> display name
    QHash<QString, QString> m_pinnedIcons;                // "endpoint|appId" -> iconUrl
    QHash<QString, QString> m_endpointViews;  // explicit choice per endpoint: desktop | window | off (this topology)
    QHash<QString, QSize> m_rdResizeSent;     // last dynamic-resolution request per remote desktop window
    QVariantList m_taskbarRows, m_desktopRows, m_hosts, m_recentApps;
    QVariantMap m_defaults, m_settings, m_switcherState, m_snapPreview;
    std::vector<Binding> m_bindings;
    QString m_overviewFilter, m_assistSource;
    QString m_topology, m_overviewSelection, m_keyboardMode, m_reportedWindow;
    QTimer m_saveTimer, m_saveDeadline, m_resizeTimer;
    Drag m_drag;
    Resize m_resize;
    QSet<quint32> m_remoteKeys;
    remotewm::input::KeyEvent m_metaPress;
    bool m_remoteMeta = false;
    QSet<quint32> m_consumedKeys;  // usages whose press the window manager consumed (their release is too)
    std::uint32_t m_switcherMods = 0;
    int m_switchDirection = 0, m_cascade = 0, m_displayRevision = 0;
    bool m_storeReady = false;  // the backend's placement history and desktop state are loaded
    bool m_active = false, m_overview = false, m_panelActive = false, m_stateDirty = false, m_initialSync = true;
    bool m_metaDown = false, m_metaUsed = false, m_syncQueued = false, m_lastShowing = false, m_dragReleases = false;
    int m_lastDesktop = 0;
    double m_dragFraction = 0.5;
    QPoint m_keyboardDelta;
    std::uint32_t m_chordMods = 0;
    QVariantList m_keymapOverride, m_notices;
    QVariantMap m_sessions, m_rules;
    struct Removal {
        QString key;
        QVariant value;
        bool session, startup;
    };
    QList<Removal> m_removals;
    void rememberRemoval(Removal removed);
    void advanceRestore();
    QTimer m_restoreTimer;
    QHash<QString, QElapsedTimer> m_reconnecting;
    QElapsedTimer m_restoreAge;
    QString m_startupSession, m_restoreName, m_restoreStatus, m_restoreFocus;
    QVariantList m_restoreJobs;
    QSet<QString> m_restoreConnected, m_restoreCatalogues, m_restoreClaimed;
    QHash<QString, qint64> m_restoreReady;
    bool m_startupChecked = false;
    mutable quint64 m_thumbRevision = 0;
};
