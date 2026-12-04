// Synthetic backend: fake endpoints, workspaces and animated test-pattern surfaces so every part of the UI can
// be exercised with `rws-shell --demo`. Nothing here touches the network or stores secrets; workspaces and
// topology profiles are kept in memory only.
#pragma once
#include <QHash>
#include <QSet>
#include <QTimer>
#include <memory>

#include "rws/render/test_pattern_source.h"
#include "shell_backend.h"

class DemoBackend : public ShellBackend {
    Q_OBJECT
public:
    // `desk`: the display arrangement the demo workspaces are "saved for" (their home topology). With several
    // displays the workspaces spread across them, so removing displays later shows the remap (§11.5).
    explicit DemoBackend(const rws::layout::Topology& desk = {}, QObject* parent = nullptr);
    ~DemoBackend() override;

    QString persistenceLabel() const override { return QStringLiteral("memory only (demo backend)"); }
    void saveWorkspace(const rws::layout::WorkspaceLayout& layout, bool activate) override;
    void saveTopologyProfile(const rws::layout::TopologyProfile& profile) override;
    bool setWorkspaceProtected(const QString& workspaceId, bool protect) override;
    bool invokeCommand(const QString& id, const QVariantMap& args = {}) override;
    QString commandUnavailableReason(const QString& id) const override { return m_unsupported.value(id); }
    void sendKey(const rws::SessionId& session, const rws::input::KeyEvent& ev, quint64 windowId) override;
    void sendPointer(const rws::SessionId& session, const rws::input::PointerEvent& ev, quint32 buttons,
                     quint64 windowId, const QString& surfaceId) override;
    void releaseAllInput(const rws::SessionId& session) override;
    void reportFocus(const FocusReport& focus) override;
    bool requestRemoteResize(const rws::SessionId& session, const QSize& pixels) override;
    QString addEndpoint(const QVariantMap& spec) override;
    void submitSecret(const QString& requestId, const QString& secret) override;
    void windowCommand(const QString& windowId, const QString& action, const QRect& rect = {}) override;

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
    struct Endpoint {
        QString id, name, alias, os, protocol, sessionMode, state, detail, freshness, trustZone, colour, address;
        int slot = 0, latencyMs = -1, frameAgeSec = 0;
        bool canWake = false, suppressed = false;
        QSize size;
        std::shared_ptr<rws::render::TestPatternFrameSource> source;
        QVariantList desktops;
    };
    struct Win {
        QString id, endpointId, sourceWindow, title, app, state = QStringLiteral("normal");
        quint64 number = 0;
        QRect src;
        QRect hint;
    };

    Endpoint* ep(const QString& idOrAlias);
    Endpoint* epForSession(const QString& sessionId);
    QString sessionId(const Endpoint& e) const;
    void addDemoEndpoint(Endpoint e, int variant);
    void buildWorkspaces(const rws::layout::Topology& desk);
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
};
