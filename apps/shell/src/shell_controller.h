// Local UI state, Leader handling and input routing for one shell window set (design §12, §20.2).
// Owns the single global input-ownership state; talks to the rest of the system only through ShellBackend.
#pragma once
#include <QElapsedTimer>
#include <QObject>
#include <QTimer>
#include <QVariantList>

#include "leader_machine.h"
#include "shell_backend.h"

class QKeyEvent;

class ShellController : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString view READ view NOTIFY uiChanged)  // "workspace" | "overview"
    Q_PROPERTY(bool paletteOpen READ paletteOpen NOTIFY uiChanged)
    Q_PROPERTY(bool inspectorOpen READ inspectorOpen NOTIFY uiChanged)
    Q_PROPERTY(QString inspectorEndpointId READ inspectorEndpointId NOTIFY uiChanged)
    Q_PROPERTY(bool zoneEditOpen READ zoneEditOpen NOTIFY uiChanged)
    Q_PROPERTY(bool workspacesOpen READ workspacesOpen NOTIFY uiChanged)
    Q_PROPERTY(bool addEndpointOpen READ addEndpointOpen NOTIFY uiChanged)
    Q_PROPERTY(bool identityOpen READ identityOpen NOTIFY uiChanged)
    Q_PROPERTY(bool localUiActive READ localUiActive NOTIFY uiChanged)
    Q_PROPERTY(bool leaderPending READ leaderPending NOTIFY leaderChanged)
    Q_PROPERTY(bool hudVisible READ hudVisible NOTIFY leaderChanged)
    Q_PROPERTY(QString leaderLabel READ leaderLabel NOTIFY leaderConfigChanged)
    Q_PROPERTY(QVariantList leaderHints READ leaderHints NOTIFY leaderConfigChanged)
    // LocalCommand | RemoteFocused | RemoteExclusive | NoTarget | Shielded  (§12.4)
    Q_PROPERTY(QString inputOwner READ inputOwner NOTIFY inputOwnerChanged)
    // Native text entry (add-endpoint dialog) is active: keys go to the focused QML text field.
    Q_PROPERTY(bool textEntryActive READ textEntryActive WRITE setTextEntryActive NOTIFY uiChanged)

public:
    explicit ShellController(ShellBackend* backend, QObject* parent = nullptr);

    QString view() const { return m_view; }
    bool paletteOpen() const { return m_palette; }
    bool inspectorOpen() const { return m_inspector; }
    QString inspectorEndpointId() const { return m_inspectorEndpoint; }
    bool zoneEditOpen() const { return m_zoneEdit; }
    bool workspacesOpen() const { return m_workspaces; }
    bool addEndpointOpen() const { return m_addEndpoint; }
    bool identityOpen() const { return m_identity; }
    bool localUiActive() const { return m_view != QLatin1String("workspace") || m_palette || m_inspector || m_zoneEdit || m_workspaces || m_addEndpoint || m_identity; }
    bool leaderPending() const { return m_leader.pending(); }
    bool hudVisible() const { return m_hud; }
    QString leaderLabel() const { return m_leader.leaderLabel(); }
    QVariantList leaderHints() const;
    QString inputOwner() const { return m_inputOwner; }
    bool textEntryActive() const { return m_textEntry; }
    void setTextEntryActive(bool a);

    void setLeaderChord(int key, int mods);
    void setHudDelayMs(int ms) { m_hudDelayMs = ms; }
    rws::shell::LeaderMachine& leaderMachine() { return m_leader; }

    // Run a command by stable id: view.* and input.escape are handled here, everything else by the backend.
    Q_INVOKABLE bool invoke(const QString& id, const QVariantMap& args = {});
    // Ranked palette entries {id,args,title,subtitle,binding,enabled,reason,kind}.
    Q_INVOKABLE QVariantList paletteSearch(const QString& query, int limit = 12) const;
    Q_INVOKABLE void closeTransient();  // close palette/switcher/zone editor/dialog/inspector/overview
    Q_INVOKABLE void openInspector(const QString& endpointId);
    // Pointer over a tile's surface, already mapped to remote framebuffer pixels by RemoteSurface.mapToRemote
    // (x<0 => outside the image). kind: 0 move, 1 press, 2 release, 3 wheel.
    Q_INVOKABLE void tilePointer(const QString& tileId, int kind, double rx, double ry, int buttons, int button, double wheelDx, double wheelDy);
    Q_INVOKABLE void windowPointer(const QString& windowId, int kind, double rx, double ry, int buttons, int button, double wheelDx, double wheelDy);
    Q_INVOKABLE void enterLeader();  // programmatic leader (scripts, on-screen affordance)

    // Returns true when the event was consumed (not to be delivered to QML). windowId: seamless window or empty.
    bool handleKey(QKeyEvent* ev, const QString& windowId = {});
    bool eventFilter(QObject* watched, QEvent* event) override;

signals:
    void uiChanged();
    void leaderChanged();
    void leaderConfigChanged();
    void inputOwnerChanged();
    // Key for local UI (palette, overview, zone editor, switcher, shield) — delivered regardless of QML focus.
    void localKey(int key, int modifiers, const QString& text);
    void leaderCancelled(const QString& reason);

private:
    void setFlag(bool& flag, bool value);
    void closeAllExcept(bool* keep);
    void updateInputOwner();
    void leaderStateMaybeChanged();
    void runLeaderResult(const rws::shell::LeaderResult& r);

    ShellBackend* m_backend;
    rws::shell::LeaderMachine m_leader;
    QElapsedTimer m_clock;
    QTimer m_hudTimer, m_timeoutTimer;
    int m_hudDelayMs = 350;
    bool m_hud = false, m_wasPending = false;
    QString m_view = QStringLiteral("workspace");
    bool m_palette = false, m_inspector = false, m_zoneEdit = false, m_workspaces = false, m_addEndpoint = false, m_textEntry = false, m_identity = false;
    QString m_inspectorEndpoint;
    QString m_inputOwner = QStringLiteral("NoTarget");
    QString m_ownerTile;
};
