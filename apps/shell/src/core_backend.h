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
    void decideIdentity(const QString& sessionId, bool accept, bool pin) override;
    void reviewIdentity(const QString& endpointId) override;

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
    bool coreCommand(const std::string& id, const std::map<std::string, std::string>& args, const QString& what, Reply extra = {});
    void scheduleRebuild();
    void rebuild();
    void syncSurface(const rws::v1::SurfaceInfo& s, bool removed);
    void dropSessionSurfaces(const std::string& sessionId, const rws::v1::Session* keep);
    void reportFocus();
    void applyCoreFocus(const rws::v1::FocusState& f);
    bool focusDirectionLocal(const QString& dir);
    void reportTopology();
    void setLocalFocus(const QString& tileId);
    void finishEndpointCredential(const QString& requestId);
    const rws::v1::Session* sessionForEndpoint(const std::string& endpointId) const;
    const rws::v1::Workspace* activeWorkspace() const;
    // target -> session id bytes (+ window id); empty when unknown.
    std::string resolveTarget(const QString& target, quint64* windowId = nullptr) const;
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
    std::map<std::string, rws::v1::Projection> m_projectionsById;
    std::map<std::string, rws::v1::RemoteWindow> m_windows;  // key: session bytes + ':' + window id
    std::map<std::string, rws::v1::IdentityDecisionRequested> m_identity;  // by session id
    std::map<std::string, Surface> m_surfaces;  // by surface id bytes
    std::string m_activeWorkspace, m_focusSession;
    QString m_focusId, m_prevId;  // tile model ids ("auto:<endpoint>" for the default grid)
    bool m_localMax = false;
    QHash<QString, QString> m_fitOverride;
    QHash<QString, int> m_reportedTier;
    QHash<QString, QRect> m_windowGeometry;  // local overrides after the user moved/resized a seamless window
    QHash<QString, PendingEndpoint> m_pendingEndpoints;
    rws::v1::ClipboardOffer m_lastOffer;
    QTimer m_rebuildTimer, m_pollTimer;
    bool m_seamlessLocal = false;
    std::string m_reviewEndpoint;      // endpoint whose identity the user asked to review
    bool m_reviewAwaitingCore = false;  // reconnect issued; waiting for core to present the identity
};
