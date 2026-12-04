// Synthetic backend: fake endpoints, workspaces and animated test-pattern surfaces so every part of the UI can
// be exercised with `rws-shell --demo`. Nothing here touches the network or stores secrets.
#pragma once
#include <QHash>
#include <QTimer>
#include <memory>

#include "rws/render/test_pattern_source.h"
#include "shell_backend.h"

class DemoBackend : public ShellBackend {
    Q_OBJECT
public:
    explicit DemoBackend(QObject* parent = nullptr);
    ~DemoBackend() override;

    bool invokeCommand(const QString& id, const QVariantMap& args = {}) override;
    void sendKey(const QString& target, int qtKey, quint32 nativeScanCode, int modifiers, bool pressed, quint32 unicode = 0) override;
    void sendPointer(const QString& target, int kind, double x, double y, int buttons, int button, double wheelDx, double wheelDy) override;
    void releaseAllInput(const QString& target) override;
    QString addEndpoint(const QVariantMap& spec) override;
    void submitSecret(const QString& requestId, const QString& secret) override;
    void windowMoveRequested(const QString& windowId, int x, int y) override;
    void windowResizeRequested(const QString& windowId, int width, int height) override;
    void windowCloseRequested(const QString& windowId) override;
    void windowActivateRequested(const QString& windowId) override;

    // Test/diagnostic counters (no key contents are retained).
    int forwardedKeyEvents() const { return m_keyEvents; }
    int forwardedPointerEvents() const { return m_pointerEvents; }
    QPointF lastPointer() const { return m_lastPointer; }
    QString lastInputTarget() const { return m_lastTarget; }
    int releaseAllCount() const { return m_releaseAll; }

private:
    struct Endpoint {
        QString id, name, alias, os, protocol, sessionMode, state, detail, freshness, trustZone, colour, address;
        int slot = 0, latencyMs = -1, frameAgeSec = 0;
        bool canWake = false, suppressed = false;
        QSize size;
        std::shared_ptr<rws::render::TestPatternFrameSource> source;
        QVariantList desktops;
    };
    struct TileDef {
        QString id, endpointId, fit = QStringLiteral("contain");
        double x = 0, y = 0, w = 1, h = 1;
        int zone = 0;
    };
    struct Workspace {
        QString id, name, trustZone, banner, templateName;
        int slot = 0;
        QVector<TileDef> tiles;
        QString focused, previous;
    };
    struct Win {
        QString id, endpointId, sourceWindow, title, app;
        QRect src;
        QRect local;
    };

    Endpoint* ep(const QString& id);
    Workspace& ws() { return m_ws[m_active]; }
    Endpoint* focusedEp();
    void addDemoEndpoint(Endpoint e, int variant);
    QVariantMap endpointRow(const Endpoint& e) const;
    void publishEndpoints();
    void publishWorkspace();
    void publishWindows();
    void publishAudio();
    void publishProjections();
    void buildCommands();
    void focusTile(const QString& tileId);
    bool focusEndpoint(const QString& endpointId);
    bool focusDirection(const QString& dir, bool swap);
    void activateWorkspace(int index);
    void applyTemplate(const QVariantList& columns, const QString& name);
    void setState(Endpoint& e, const QString& state, const QString& freshness, const QString& detail = {});
    void tickAnimation();
    void tickSecond();
    bool unsupported(const QString& title, const QString& reason);
    Win* win(const QString& id);

    QVector<Endpoint> m_eps;
    QVector<Workspace> m_ws;
    int m_active = 0;
    QVector<Win> m_wins;
    QHash<QString, QString> m_unsupported;  // command id -> reason
    QVariantList m_projectionRows;
    QTimer m_anim, m_second;
    int m_seconds = 0;
    bool m_followFocus = true, m_muted = false;
    QString m_pinnedAudio;
    int m_keyEvents = 0, m_pointerEvents = 0, m_releaseAll = 0, m_requestCounter = 0;
    QPointF m_lastPointer;
    QString m_lastTarget;
    QSet<QString> m_pendingSecrets;
};
