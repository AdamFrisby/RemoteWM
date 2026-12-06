// Synthetic backend: fake endpoints, workspaces and animated test-pattern surfaces so every part of the UI can
// be exercised with `remotewm-shell --demo`. Nothing here touches the network or stores secrets; workspaces and
// topology profiles are kept in memory only.
#pragma once
#include <QHash>
#include <QSet>
#include <QTimer>
#include <memory>

#include "remotewm/render/test_pattern_source.h"
#include "shell_backend.h"

class DemoAppSource;  // painted application window with its own surface (demo_desktop.cpp)

class DemoBackend : public ShellBackend {
    Q_OBJECT
public:
    // `desk`: the display arrangement the demo workspaces are "saved for" (their home topology). With several
    // displays the workspaces spread across them, so removing displays later shows the remap (§11.5).
    explicit DemoBackend(const remotewm::layout::Topology& desk = {}, QObject* parent = nullptr);
    ~DemoBackend() override;

    QString persistenceLabel() const override { return QStringLiteral("memory only (demo backend)"); }
    void saveWorkspace(const remotewm::layout::WorkspaceLayout& layout, bool activate) override;
    void saveTopologyProfile(const remotewm::layout::TopologyProfile& profile) override;
    bool setWorkspaceProtected(const QString& workspaceId, bool protect) override;
    bool invokeCommand(const QString& id, const QVariantMap& args = {}) override;
    QString commandUnavailableReason(const QString& id) const override { return m_unsupported.value(id); }
    void sendKey(const remotewm::SessionId& session, const remotewm::input::KeyEvent& ev, quint64 windowId) override;
    void sendPointer(const remotewm::SessionId& session, const remotewm::input::PointerEvent& ev, quint32 buttons,
                     quint64 windowId, const QString& surfaceId) override;
    void releaseAllInput(const remotewm::SessionId& session) override;
    void reportFocus(const FocusReport& focus) override;
    bool requestRemoteResize(const remotewm::SessionId& session, const QSize& pixels) override;
    QString addEndpoint(const QVariantMap& spec) override;
    void submitSecret(const QString& requestId, const QString& secret) override;
    void windowCommand(const QString& windowId, const QString& action, const QRect& rect = {}) override;

    // ---- Desktop mode (ADR 0010): synthetic application windows with their own surfaces, a simulated second
    // client, host stats, application catalogues, launch, and placement / desktop state kept in memory. ----
    // While on, remoteWindows holds the desktop demo's windows instead of the seamless test-pattern crops.
    void setDesktopDemo(bool on);
    bool desktopDemo() const { return m_desktopDemo; }
    void reportWindowVisibility(const QString& windowId, const QString& tier) override;
    QVariantMap clientIdentity() const override;
    QVariantList hostStats() const override;
    QVariantList presence(const QString& endpointId) const override;
    QVariantList apps(const QString& endpointId) const override;
    void requestApps(const QString& endpointId) override;
    void launchApp(const QString& endpointId, const QString& appId) override;
    QVariantList windowPlacements(const QString& topology) const override;
    void saveWindowPlacement(const QVariantMap& placement) override;
    void deleteWindowPlacement(const QString& id) override;
    QVariantMap desktopState(const QString& topology) const override;
    void saveDesktopState(const QString& topology, const QVariantMap& state) override;
    void windowSizeCommand(const QString& windowId, const QString& action, const QSize& size = {}) override;
    // The simulated second client ("Studio desktop") focuses a window ("" = it lets go). It also does so on its
    // own every few seconds unless autonomous behaviour is switched off (tests, screenshots).
    void simulateOtherClientFocus(const QString& windowId);
    void setOtherClientAttached(bool attached);
    // The second client maximises a window for ITS (larger) work area: this client shows it scaled to fit.
    void simulateOtherClientMaximise(const QString& windowId);
    // A lived-in starting point for `remotewm-shell --demo --mode desktop`: three named desktops, pinned applications
    // and a placement history written for a 1920x1080 display (other arrangements get it scaled). Not used by
    // tests, which start from an empty history.
    void seedDesktopDemo();
    void setAutonomous(bool on) { m_autonomous = on; }
    // Delay before a size command takes effect, as an endpoint would need (0 = at once).
    void setResponseDelayMs(int ms) { m_responseDelayMs = ms; }
    QString windowTier(const QString& windowId) const { return m_tiers.value(windowId); }
    QStringList sizeCommandLog() const { return m_sizeLog; }  // "<window>:<action>:<w>x<h>"
    QString lastKeyWindow() const { return m_lastKeyWindow; }

    // Endpoint id for a demo alias ("forge", "winbox", …).
    static QString endpointId(const QString& alias);
    // Test/diagnostic counters (no key contents are retained).
    int forwardedKeyEvents() const { return m_keyEvents; }
    int forwardedPointerEvents() const { return m_pointerEvents; }
    QPointF lastPointer() const { return m_lastPointer; }
    QString lastInputSession() const { return m_lastSession; }
    int releaseAllCount() const { return m_releaseAll; }
    QSize lastResizeRequest() const { return m_lastResize; }

private:
    static bool seamlessHost(const QString& alias);  // demo hosts with seamless windows (remotewm-host tier)
    struct Endpoint {
        QString id, name, alias, os, protocol, sessionMode, state, detail, freshness, trustZone, colour, address;
        int slot = 0, latencyMs = -1, frameAgeSec = 0;
        bool canWake = false, suppressed = false;
        QSize size;
        std::shared_ptr<remotewm::render::TestPatternFrameSource> source;
        QVariantList desktops;
    };
    struct Win {
        QString id, endpointId, sourceWindow, title, app, state = QStringLiteral("normal");
        quint64 number = 0;
        QRect src;
        QRect hint;
    };

    struct DeskWin {
        QString id, endpointId, kind, title, wmClass, desktopFile, role, parent, focusClient, typed;
        quint64 number = 0;
        QSize size, restoreSize, minSize{160, 120}, incSize;
        bool maximised = false, urgent = false, modal = false;
        std::shared_ptr<DemoAppSource> source;
    };
    DeskWin* deskWin(const QString& id);
    QString addDeskWin(const QString& alias, const QString& kind, const QString& title, QSize size,
                       const QString& fixedId = {});
    void renderDeskWin(DeskWin& w);
    void removeDeskWin(const QString& id);
    void publishDeskWindows();
    void applySize(const QString& id, const QString& action, QSize size);
    void tickDesktop();

    Endpoint* ep(const QString& idOrAlias);
    const Endpoint* ep(const QString& idOrAlias) const { return const_cast<DemoBackend*>(this)->ep(idOrAlias); }
    Endpoint* epForSession(const QString& sessionId);
    QString sessionId(const Endpoint& e) const;
    void addDemoEndpoint(Endpoint e, int variant);
    void buildWorkspaces(const remotewm::layout::Topology& desk);
    QVariantMap endpointRow(const Endpoint& e) const;
    void publishEndpoints();
    void publishWorkspaces();
    void publishWindows();
    void publishAudio();
    void setState(Endpoint& e, const QString& state, const QString& freshness, const QString& detail = {});
    void tickAnimation();
    void tickSecond();
    bool unsupported(const QString& title, const QString& reason);
    Win* win(const QString& id);

    QVector<Endpoint> m_eps;
    std::vector<WorkspaceInfo> m_ws;
    QString m_active;
    QVector<Win> m_wins;
    QHash<QString, QString> m_unsupported;  // command id -> reason
    QVariantList m_projectionRows;
    QTimer m_anim, m_second;
    int m_seconds = 0;
    bool m_followFocus = true, m_muted = false;
    QString m_pinnedAudio, m_focusSession;
    int m_keyEvents = 0, m_pointerEvents = 0, m_releaseAll = 0, m_requestCounter = 0;
    QPointF m_lastPointer;
    QString m_lastSession;
    QSize m_lastResize;
    QSet<QString> m_pendingSecrets;
    // desktop demo
    std::vector<DeskWin> m_desk;
    bool m_desktopDemo = false, m_otherAttached = true, m_autonomous = true;
    int m_responseDelayMs = 90, m_deskCounter = 0;
    quint64 m_deskNumber = 500;
    QHash<QString, QString> m_tiers;
    QHash<QString, QVariantMap> m_placements, m_desktopStates;
    QVariantMap m_seedState;
    QStringList m_sizeLog;
    QString m_lastKeyWindow;
};
