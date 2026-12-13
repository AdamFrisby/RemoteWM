// ShellBackend over the remotewm-core local API (schemas/proto/core_api.proto; apps/core/README.md "Shell contract").
// Hello -> Subscribe(snapshot, frame notifications, accepts_fd_rings, window_surfaces) -> Snapshot + StateEvents
// mirrored into the QML models. Never blocks: every request is async and failures surface as notification().
// Frame rings arrive as sealed memfds attached to surface_changed (one descriptor, owned by the ShmFrameSource it
// is opened into); named rings are only a fallback for peers that still publish them. Secrets (credentials,
// enrolment codes, clipboard text) pass through once with sendSensitive and are wiped.
#pragma once
#include <QHash>
#include <QTimer>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "core_api.pb.h"
#include "remotewm/ipc/client.h"
#include "remotewm/render/shm_frame_source.h"
#include "shell_backend.h"
#include "platform/microphone.h"
#include <QElapsedTimer>
#include <QPointer>
#include <QWindow>

class CoreBackend : public ShellBackend {
    Q_OBJECT
public:
    explicit CoreBackend(const QString& socketPath = {}, QObject* parent = nullptr);
    ~CoreBackend() override;

    QString persistenceLabel() const override { return QStringLiteral("remotewm-core"); }
    void saveWorkspace(const remotewm::layout::WorkspaceLayout& layout, bool activate) override;
    void saveTopologyProfile(const remotewm::layout::TopologyProfile& profile) override;
    void saveWorkspaceVariant(const remotewm::layout::WorkspaceLayout& layout, const QString& baseId,
                              std::function<void(bool)> done = {}) override;
    void deleteWorkspace(const QString& workspaceId) override;
    bool variantsDurable() const override { return true; }
    bool setWorkspaceProtected(const QString& workspaceId, bool protect) override;
    bool invokeCommand(const QString& id, const QVariantMap& args = {}) override;
    void sendKey(const remotewm::SessionId& session, const remotewm::input::KeyEvent& ev, quint64 windowId) override;
    void sendPointer(const remotewm::SessionId& session, const remotewm::input::PointerEvent& ev, quint32 buttons,
                     quint64 windowId, const QString& surfaceId) override;
    void releaseAllInput(const remotewm::SessionId& session) override;
    void reportFocus(const FocusReport& focus) override;
    void reportTileGeometry(const TileReport& tile) override;
    void reportTopology(const remotewm::layout::Topology& topology) override;
    void reportLockState(bool locked) override;
    bool requestRemoteResize(const remotewm::SessionId& session, const QSize& pixels) override;
    QString addEndpoint(const QVariantMap& spec) override;
    void submitSecret(const QString& requestId, const QString& secret) override;
    bool openWebLink(const QString& sessionId, const QByteArray& url) override;
    QString microphoneEndpoint() const override { return m_microphoneEndpoint; }
    void startMicrophone(const QString& endpointId, QObject* indicatorWindow) override;
    void stopMicrophone() override;
    void setAppVolume(const QString& windowId, int percent) override;
    void windowCommand(const QString& windowId, const QString& action, const QRect& rect = {}) override;
    void decideIdentity(const QString& sessionId, bool accept, bool pin) override;
    void reviewIdentity(const QString& endpointId) override;
    QVariantMap endpointSpec(const QString& endpointId) const override;
    void refreshVirtualDesktops(const QString& endpointId, bool refresh) override;
    void enrolCompanion(const QVariantMap& spec, const QString& code) override;
    void prepareVault() override;
    void refreshCompanions() override;
    void reportWindowVisibility(const QString& windowId, const QString& tier) override;
    void setSeamlessActive(bool active) override;
    bool focusOnActivate() const override { return false; }  // core leaves focus at none (§11.1)

    // ---- Desktop mode (ADR 0010) ----
    QVariantMap clientIdentity() const override;
    QVariantList hostStats() const override;
    QVariantList presence(const QString& endpointId) const override;
    QVariantList apps(const QString& endpointId) const override;
    void requestApps(const QString& endpointId) override;
    void launchApp(const QString& endpointId, const QString& appId) override;
    QString windowIconUrl(const QString& windowId) const override;
    QVariantList windowPlacements(const QString& topology) const override;
    void saveWindowPlacement(const QVariantMap& placement) override;
    void deleteWindowPlacement(const QString& id) override;
    QVariantMap desktopState(const QString& topology) const override;
    void saveDesktopState(const QString& topology, const QVariantMap& state) override;
    void windowSizeCommand(const QString& windowId, const QString& action, const QSize& size = {}) override;
    // ---- file drag and drop (ADR 0012; core_backend_transfers.cpp) ----
    bool transfersSupported() const override { return m_ready; }
    QVariantList transferRows() const override;
    void startTransfer(const QVariantMap& request, const QString& tag) override;
    void cancelTransfer(const QString& id) override;
    void confirmTransfer(const QString& id, bool allow) override;
    void dragOut(const QString& sessionId, quint64 windowId, int x, int y, int buttons, const QString& tag) override;
    void endDragOut(const QString& id, bool dropped) override;
    // The shell presents remote windows as a window manager (ADR 0010 section 2): every windowCommand() is then
    // sent as a desktop-mode command - "minimise" is LOCAL (core only pauses this controller's stream of that
    // window; un-minimise with reportWindowVisibility(id, "visible")), "move" is refused and "moveResize" is
    // size only. Off (the default): the seamless-mode semantics, where minimise acts on the endpoint.
    Q_INVOKABLE void setDesktopMode(bool on) { m_desktopMode = on; }
    bool desktopMode() const { return m_desktopMode; }
    // True once placements, desktop states and presence of this connection are loaded (windowPlacementsChanged()
    // fires then).
    bool desktopStoreLoaded() const { return m_placementsLoaded && m_desktopStatesLoaded && m_presenceLoaded; }
    bool desktopStoreReady() const override { return m_storeEverLoaded; }

signals:
    void desktopStateChanged(const QString& topology);  // loaded from core, or saved here
    void clientIdentityChanged();

public:
    // Controller-local clipboard bridge (§16): when on, a local copy is announced to core's broker as a
    // content-free offer. The text itself only leaves this process on an explicit paste.
    void setLaunchLightTheme(std::optional<bool> light) { m_launchLightTheme = light; }
    void setLocalClipboardOffers(bool on) { m_offerLocalCopies = on; }
    // Clipboard channel of endpoints added from now on (ShellSettings::newEndpointClipboard): "zone" | "off" | "on".
    void setNewEndpointClipboard(const QString& policy) { m_newEndpointClipboard = policy; }
    // The direction a new endpoint in `zone` ("personal" | "work" | "production") gets under `policy`.
    static int newEndpointClipboardDirection(const QString& policy, const QString& zone);

    quint64 inputEnvelopesSent() const { return m_inputSequence; }
    // Diagnostics / tests: rings currently mapped, and how many were opened from a descriptor so far.
    int openSurfaceCount() const;
    quint64 ringsOpenedFromFd() const { return m_ringsFromFd; }
    bool ready() const { return m_ready; }

private:
    using Reply = std::function<void(const remotewm::v1::Response&)>;
    struct Surface {
        quint64 generation = 0;
        std::string sessionId;  // owner; per-window surfaces are not listed in Session.surfaces
        quint64 windowId = 0;   // non-zero: backs that RemoteWindow
        std::string projectionId;
        quint32 width = 0, height = 0;
        std::shared_ptr<remotewm::render::ShmFrameSource> source;
    };
    struct PendingEndpoint {
        std::string secret, gatewaySecret;  // wiped as soon as SetCredential is sent
        bool haveSecret = false;
        std::string endpointId, username, gatewayUsername;
        remotewm::v1::Endpoint endpoint;
        bool vnc = false, edit = false;
    };
    struct Desktops {  // last ListVirtualDesktops answer for one endpoint
        bool queried = false, pending = false;
        remotewm::v1::EndpointVirtualDesktops status;
        std::vector<remotewm::v1::VirtualDesktop> desktops;
    };

    void onConnected();
    void onDisconnected();
    void onMessage(const QByteArray& payload);
    void onEvent(const remotewm::v1::StateEvent& ev, remotewm::ipc::ReceivedFds& fds);
    void applySnapshot(const remotewm::v1::Snapshot& snap);
    void request(remotewm::v1::ClientToCore& msg, Reply reply = {});
    void fire(remotewm::v1::ClientToCore& msg);
    bool coreCommand(const std::string& id, const std::map<std::string, std::string>& args, const QString& what,
                     Reply extra = {});
    void upsertWorkspace(const remotewm::layout::WorkspaceLayout& layout, const std::string& variantOf, bool activate,
                         std::function<void(bool)> done);
    void scheduleRebuild();
    void rebuild();
    // `fds`: descriptors that arrived with the message carrying `s` (nullptr: a copy inside a snapshot / session).
    void syncSurface(const remotewm::v1::SurfaceInfo& s, bool removed, remotewm::ipc::ReceivedFds* fds);
    void dropSurface(const std::string& surfaceId);
    void dropAllSurfaces();
    void dropSessionSurfaces(const std::string& sessionId);
    QVariantMap projectionRow(const remotewm::v1::Projection& p, int slot) const;
    QVariantList desktopRows(const remotewm::v1::Endpoint& e, QVariantMap* status) const;
    void publishAudio();
    const remotewm::v1::Session* sessionById(const std::string& id) const;
    bool tileKnownToCore(const std::string& tileId) const;
    std::string windowSurface(const std::string& sessionId, quint64 windowId) const;
    void sendWindowVisibility(const std::string& sessionId, quint64 windowId, remotewm::v1::VisibilityTier tier);
    void applyWindowVisibilityDefaults();
    // clipboard bridge
    void onLocalClipboardChanged();
    void answerClipboardRequest(std::function<void(bool)> then);
    void pasteRichClipboard(const QString& window);
    void fetchToLocalClipboard(bool confirmed, const std::string& offerId = {});
    void pasteToFocused(const QString& window = {});
    bool pasteLocalOffer(const QString& window) override;
    void resolveClipboardConfirmation(bool allow);
    void applyCoreFocus(const remotewm::v1::FocusState& f);
    void finishEndpointCredential(const QString& requestId);
    const remotewm::v1::Session* sessionForEndpoint(const std::string& endpointId) const;
    const remotewm::v1::Workspace* activeWorkspace() const;
    // "<session uuid>:<window number>" -> session id bytes (+ window number); empty when unknown.
    std::string resolveWindow(const QString& windowId, quint64* number = nullptr) const;
    QVariantMap endpointRow(const remotewm::v1::Endpoint& e) const;
    void refreshIdentityPrompt();
    bool identityChanged(const remotewm::v1::Session& s) const;
    // desktop mode
    void loadDesktopStore();
    void loadPlacements();
    void requestAppsPage(const std::string& endpointId, quint32 offset, bool refresh);
    void syncWindowIcon(const std::string& key, const remotewm::v1::RemoteWindow& w);
    static QVariantMap placementRow(const remotewm::v1::WindowPlacement& p);

    remotewm::ipc::Client m_client;
    bool m_presenceLoaded = false;
    bool m_storeEverLoaded = false;  // placements and desktop states were loaded at least once (kept across reconnects)
    bool m_ready = false;
    quint64 m_nextRequest = 1, m_inputSequence = 0;
    QHash<quint64, Reply> m_replies;
    std::map<std::string, remotewm::v1::Endpoint> m_epMap;
    std::map<std::string, remotewm::v1::Session> m_sessions;
    std::map<std::string, remotewm::v1::Workspace> m_wsMap;
    std::map<std::string, remotewm::v1::TopologyProfile> m_topologies;
    std::map<std::string, remotewm::v1::Projection> m_projectionsById;
    std::map<std::string, remotewm::v1::RemoteWindow> m_windows;                // key: session bytes + ':' + window id
    std::map<std::string, remotewm::v1::IdentityDecisionRequested> m_identity;  // by session id
    std::map<std::string, Surface> m_surfaces;                                  // by surface id bytes
    std::map<std::string, remotewm::v1::CursorChanged> m_agentCursor;           // seamless agent cursor, by session
    std::map<std::string, Desktops> m_desktops;                                 // by endpoint id bytes
    std::vector<remotewm::v1::RelayInfo> m_relays;
    quint64 m_ringsFromFd = 0;
    mutable std::map<std::string, qint64> m_lastFrameAt;  // session -> wall clock of its last frame (debounced)
    bool m_seamlessActive = false;
    std::map<std::string, remotewm::v1::VisibilityTier> m_windowTiers;  // last tier sent, by window key
    std::map<std::pair<std::string, remotewm::input::Usage>, std::uint32_t>
        m_windowKeysyms;  // keysym sent per held key
    std::string m_audioMode = "follow_focus";
    // clipboard
    std::optional<bool> m_launchLightTheme;
    bool m_offerLocalCopies = true, m_settingClipboard = false;
    QString m_newEndpointClipboard = QStringLiteral("zone");
    std::string m_localOfferId;         // offer announced for the current local clipboard content ("" = none)
    remotewm::v1::ClipboardFormat m_localFormat = remotewm::v1::CLIPBOARD_FORMAT_UNSPECIFIED;
    bool m_localContentWanted = false;  // core asked for that offer's text; answered only on an explicit paste
    remotewm::v1::ClipboardConfirmationRequested m_confirmation;  // request_id 0 = none pending
    QTimer m_confirmationTimer;
    std::string m_activeWorkspace, m_focusSession;
    std::string m_workspaceStamp, m_topologyStamp;  // change detection for the converted models
    bool m_topologiesPublished = false;
    remotewm::v1::FocusState m_coreFocus, m_reportedFocus;
    int m_focusReportsInFlight = 0;
    QHash<QString, PendingEndpoint> m_pendingEndpoints;
    remotewm::v1::ClipboardOffer m_lastOffer;  // newest broker item (content-free)
    void sendMicrophone();
    std::unique_ptr<Microphone> m_microphone;
    QPointer<QWindow> m_microphoneWindow;
    QString m_microphoneEndpoint;
    std::string m_microphoneSession;
    QElapsedTimer m_microphoneActivity;
    QTimer m_microphoneTimer;
    QTimer m_rebuildTimer, m_pollTimer;
    std::string m_reviewEndpoint;       // endpoint whose identity the user asked to review
    bool m_reviewAwaitingCore = false;  // reconnect issued; waiting for core to present the identity
    // desktop mode (ADR 0010)
    bool m_desktopMode = false;
    remotewm::v1::ClientIdentity m_clientIdentity;
    std::map<std::string, remotewm::v1::HostStats> m_hostStats;                   // by endpoint id bytes
    std::map<std::string, std::vector<remotewm::v1::PresenceClient>> m_presence;  // by endpoint id bytes
    struct AppCatalogue {
        QVariantList rows;     // published
        QVariantList loading;  // pages of the listing in flight
        bool pending = false;
    };
    std::map<std::string, AppCatalogue> m_apps;  // by endpoint id bytes
    struct WindowIconEntry {
        quint32 serial = 0;  // serial the url belongs to
        quint32 wanted = 0;  // serial being fetched (0 = none)
        QString url;
    };
    std::map<std::string, WindowIconEntry> m_windowIcons;               // by window key
    std::map<std::string, remotewm::v1::WindowPlacement> m_placements;  // by placement id bytes
    std::map<std::string, QVariantMap> m_desktopStates;                 // by topology fingerprint
    bool m_placementsLoaded = false, m_desktopStatesLoaded = false;
    // file drag and drop (core_backend_transfers.cpp)
    void loadTransfers();
    void onTransferEvent(const remotewm::v1::StateEvent& ev);
    void storeTransfer(const remotewm::v1::Transfer& t, bool removed);
    std::map<std::string, QVariantMap> m_transfers;  // by 32-hex id
};
