// ShellBackend over the rws-core local API (schemas/proto/core_api.proto). Hello -> Subscribe(snapshot, frame
// notifications) -> Snapshot + StateEvents mirrored into the QML models. Never blocks: every request is async
// and failures surface as notification(). Secrets pass through once (SetCredential) and are wiped.
#pragma once
#include <QHash>
#include <QTimer>
#include <functional>
#include <map>
#include <memory>
#include <string>

#include "core_api.pb.h"
#include "rws/ipc/client.h"
#include "rws/render/shm_frame_source.h"
#include "shell_backend.h"

class CoreBackend : public ShellBackend {
    Q_OBJECT
public:
    explicit CoreBackend(const QString& socketPath = {}, QObject* parent = nullptr);
    ~CoreBackend() override;

    QString persistenceLabel() const override { return QStringLiteral("rws-core"); }
    void saveWorkspace(const rws::layout::WorkspaceLayout& layout, bool activate) override;
    void saveTopologyProfile(const rws::layout::TopologyProfile& profile) override;
    bool setWorkspaceProtected(const QString& workspaceId, bool protect) override;
    bool invokeCommand(const QString& id, const QVariantMap& args = {}) override;
    void sendKey(const rws::SessionId& session, const rws::input::KeyEvent& ev, quint64 windowId) override;
    void sendPointer(const rws::SessionId& session, const rws::input::PointerEvent& ev, quint32 buttons,
                     quint64 windowId, const QString& surfaceId) override;
    void releaseAllInput(const rws::SessionId& session) override;
    void reportFocus(const FocusReport& focus) override;
    void reportTileGeometry(const TileReport& tile) override;
    void reportTopology(const rws::layout::Topology& topology) override;
    void reportLockState(bool locked) override;
    bool requestRemoteResize(const rws::SessionId& session, const QSize& pixels) override;
    QString addEndpoint(const QVariantMap& spec) override;
    void submitSecret(const QString& requestId, const QString& secret) override;
    void windowCommand(const QString& windowId, const QString& action, const QRect& rect = {}) override;
    void decideIdentity(const QString& sessionId, bool accept, bool pin) override;
    void reviewIdentity(const QString& endpointId) override;

    quint64 inputEnvelopesSent() const { return m_inputSequence; }

private:
    using Reply = std::function<void(const rws::v1::Response&)>;
    struct Surface {
        std::string shmName;
        quint64 generation = 0;
        std::shared_ptr<rws::render::ShmFrameSource> source;
    };
    struct PendingEndpoint {
        std::string secret;  // wiped as soon as SetCredential is sent
        bool haveSecret = false;
        std::string endpointId, username;
        rws::v1::Endpoint endpoint;
        bool vnc = false;
    };

    void onConnected();
    void onDisconnected();
    void onMessage(const QByteArray& payload);
    void onEvent(const rws::v1::StateEvent& ev);
    void applySnapshot(const rws::v1::Snapshot& snap);
    void request(rws::v1::ClientToCore& msg, Reply reply = {});
    void fire(rws::v1::ClientToCore& msg);
    bool coreCommand(const std::string& id, const std::map<std::string, std::string>& args, const QString& what,
                     Reply extra = {});
    void scheduleRebuild();
    void rebuild();
    void syncSurface(const rws::v1::SurfaceInfo& s, bool removed);
    void dropSessionSurfaces(const std::string& sessionId, const rws::v1::Session* keep);
    void applyCoreFocus(const rws::v1::FocusState& f);
    void finishEndpointCredential(const QString& requestId);
    const rws::v1::Session* sessionForEndpoint(const std::string& endpointId) const;
    const rws::v1::Workspace* activeWorkspace() const;
    // "<session uuid>:<window number>" -> session id bytes (+ window number); empty when unknown.
    std::string resolveWindow(const QString& windowId, quint64* number = nullptr) const;
    QVariantMap endpointRow(const rws::v1::Endpoint& e) const;
    void refreshIdentityPrompt();
    bool identityChanged(const rws::v1::Session& s) const;

    rws::ipc::Client m_client;
    bool m_ready = false;
    quint64 m_nextRequest = 1, m_inputSequence = 0;
    QHash<quint64, Reply> m_replies;
    std::map<std::string, rws::v1::Endpoint> m_epMap;
    std::map<std::string, rws::v1::Session> m_sessions;
    std::map<std::string, rws::v1::Workspace> m_wsMap;
    std::map<std::string, rws::v1::TopologyProfile> m_topologies;
    std::map<std::string, rws::v1::Projection> m_projectionsById;
    std::map<std::string, rws::v1::RemoteWindow> m_windows;                // key: session bytes + ':' + window id
    std::map<std::string, rws::v1::IdentityDecisionRequested> m_identity;  // by session id
    std::map<std::string, Surface> m_surfaces;                             // by surface id bytes
    std::string m_activeWorkspace, m_focusSession;
    std::string m_workspaceStamp, m_topologyStamp;  // change detection for the converted models
    bool m_topologiesPublished = false;
    rws::v1::FocusState m_coreFocus, m_reportedFocus;
    int m_focusReportsInFlight = 0;
    QHash<QString, PendingEndpoint> m_pendingEndpoints;
    rws::v1::ClipboardOffer m_lastOffer;
    QTimer m_rebuildTimer, m_pollTimer;
    std::string m_reviewEndpoint;       // endpoint whose identity the user asked to review
    bool m_reviewAwaitingCore = false;  // reconnect issued; waiting for core to present the identity
};
