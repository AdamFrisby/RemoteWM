// rws-core (design §20.2): local API server, session manager / worker supervisor, focus and
// input routing, shield / controller lock, wake, clipboard brokerage.
// Single-threaded on the Qt event loop; blocking work (WoL bursts, TCP probes) runs on the
// global thread pool and reports back through queued calls.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <QElapsedTimer>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QTimer>

#include "core_api.pb.h"
#include "rws/base/ids.h"
#include "rws/base/result.h"
#include "rws/clipboard/broker.h"
#include "rws/domain/commands.h"
#include "rws/ipc/server.h"
#include "rws/seamless/host_color.h"
#include "rws/session/reconnect.h"
#include "rws/session/state_machine.h"
#include "rws/storage/store.h"
#include "rws/vault/vault.h"

namespace rws::seamless {
class AgentClient;
}

namespace rws::core {

inline constexpr const char* kCoreVersion = "0.1.0";

struct Options {
    QString dataDir;                              // empty: $XDG_DATA_HOME/rws (or ~/.local/share/rws)
    QString workerDir;                            // empty: directory of the running executable
    QString socketPath;                           // empty: rws::ipc::coreSocketPath()
    QString vaultSealer = "secret-service";       // secret-service | passphrase-stdin | insecure-dev-file
    std::string passphrase;                       // passphrase-stdin: read by main before start()
    int wakeProbeIntervalMs = 2000;
    int defaultWakeTimeoutS = 120;
    bool watchDesktopLock = true;                 // subscribe to logind / ScreenSaver signals when built with QtDBus
    int attemptTimeoutMs = 40000;                 // connect attempt watchdog (worker gets 15 s itself)
};

struct ClientState {
    ipc::Connection* conn = nullptr;
    bool helloDone = false;
    bool subscribed = false;
    bool frames = false;
    bool audit = false;
    v1::ClientKind kind = v1::CLIENT_KIND_UNSPECIFIED;
};

struct SessionRt {
    SessionId id;
    std::string key;          // id as 16 raw bytes
    std::string endpointKey;  // endpoint id bytes
    v1::ConnectionProfile profile;
    session::SessionStateMachine sm;
    session::ReconnectScheduler sched;

    ipc::Server* server = nullptr;
    ipc::Connection* worker = nullptr;
    QProcess* proc = nullptr;
    std::string token;
    bool helloOk = false;
    bool workerLive = false;      // a launched worker has not yet been declared gone
    bool userStopped = false;     // explicit disconnect: no reconnect
    std::uint64_t txSeq = 0;
    std::uint64_t rxSeq = 0;
    QTimer* reconnectTimer = nullptr;
    QTimer* wakeTimer = nullptr;
    QTimer* attemptWatchdog = nullptr;  // bounds every connect attempt (no silent hang in Authenticating)
    qint64 wakeDeadlineMs = 0;
    bool probeInFlight = false;

    v1::Capabilities caps;
    bool haveCaps = false;
    std::map<std::string, v1::SurfaceInfo> surfaces;
    std::map<std::uint64_t, v1::RemoteWindow> windows;
    v1::PeerIdentity identity;
    bool haveIdentity = false;
    v1::MetricsUpdated metrics;
    v1::Error lastError;
    bool remoteLocked = false;
    std::uint32_t reconnectAttempt = 0;
    std::int64_t connectedSinceMs = 0;
    bool everConnected = false;

    v1::VisibilityTier requestedTier = v1::VISIBILITY_TIER_VISIBLE;
    v1::VisibilityTier appliedTier = v1::VISIBILITY_TIER_UNSPECIFIED;
    bool outputSuppressedByUser = false;
    int audioSent = -1;  // -1 unknown, 0 muted, 1 playing

    v1::AuthenticationRequested pendingAuth;      // request_id != 0 while AUTH_REQUIRED
    v1::PeerIdentityObserved pendingIdentity;     // request_id/identity while IDENTITY_BLOCKED
    bool identityPending = false;
    bool identityChanged = false;                 // true: pinned fingerprint mismatch; false: first-seen, unverified
    std::string identityPin;                      // pin the observation was compared against ("" = none)
    bool workerAwaitsIdentity = false;
    std::string acceptedFingerprint;              // accepted for this run without pinning
    std::string attemptFingerprint;               // identity observed during the current connect attempt
    bool attemptIdentityTrusted = false;          // ...and it matched the pin / was explicitly accepted
    bool credentialReleased = false;              // at most one vault release per connect attempt

    std::shared_ptr<seamless::AgentClient> agent;  // optional seamless-window agent (seamless_agent.cpp)
    QTimer* agentTimer = nullptr;

    std::uint64_t inputForwarded = 0;
    std::uint64_t inputDropped = 0;
};

class Core : public QObject {
public:
    explicit Core(Options options, QObject* parent = nullptr);
    ~Core() override;

    Status start();
    void stop();
    QString socketPath() const { return socketPath_; }

    // Desktop lock / sleep events (D-Bus watcher, or tests calling directly). Same path as ReportLockState.
    void handleControllerLock(bool locked);
    // sleeping=true: shield before suspend. false (resume): retry dropped sessions now; the
    // shield and the input target (none) are left for the user / the Unlock signal.
    void handlePrepareForSleep(bool sleeping);

private:
    using Args = std::map<std::string, std::string>;
    using ResultMap = google::protobuf::Map<std::string, std::string>;
    using CmdHandler = std::function<Status(const Args&, ResultMap*)>;

    // ---- API server (core.cpp)
    void onClient(ipc::Connection* conn);
    void handleRequest(ClientState& c, const v1::ClientToCore& msg);
    void sendError(ClientState& c, std::uint64_t requestId, const Error& e);
    void sendOk(ClientState& c, std::uint64_t requestId);
    void sendResponse(ClientState& c, v1::Response&& r);
    enum class Audience { All, Frames, Audit };
    void broadcast(v1::StateEvent ev, Audience audience = Audience::All);
    void fillStatus(v1::GetStatusResponse* out) const;
    void fillSnapshot(v1::Snapshot* out);
    v1::Endpoint decorated(const v1::Endpoint& e) const;
    v1::Workspace decorated(const v1::Workspace& w) const;
    v1::FocusState focusState() const;
    void publishEndpoint(const std::string& endpointKey, bool removed = false);
    void notify(const std::string& severity, const std::string& text, const std::string& endpointKey = {});
    void audit(storage::AuditEventType type, const std::string& action, const std::string& endpointKey,
               const std::string& sessionKey, const std::map<std::string, std::string>& detail = {});
    Status reloadFromStore();
    Status openVault();
    Result<v1::Endpoint> upsertEndpoint(v1::Endpoint e);
    Status deleteEndpoint(const std::string& key);
    void bindCredential(const std::string& credentialKey, const std::string& endpointKey);
    Result<v1::Workspace> upsertWorkspace(v1::Workspace w);
    Result<v1::CredentialInfo> setCredential(const v1::SetCredentialRequest& req);
    const v1::Endpoint* resolveEndpoint(const std::string& ref) const;
    void registerCommands();
    Status invokeCommand(const v1::InvokeCommandRequest& req, v1::InvokeCommandResponse* out);
    Status forwardUiCommand(const std::string& id, const Args& args);
    void count(const std::string& counter, std::int64_t delta = 1) { counters_[counter] += delta; }

    // ---- sessions (sessions.cpp)
    SessionRt* sessionByKey(const std::string& key);
    SessionRt* sessionForEndpoint(const std::string& endpointKey);
    v1::Session toProto(const SessionRt& s) const;
    void publishSession(SessionRt& s, bool removed = false);
    bool applyEvent(SessionRt& s, session::SessionEvent e);
    void forceOffline(SessionRt& s);
    Result<SessionRt*> ensureSession(const v1::Endpoint& e);
    Status connectEndpoint(const v1::Endpoint& e, bool wakeFirst);
    void beginAttempt(SessionRt& s);
    Status launchWorker(SessionRt& s);
    void teardownWorker(SessionRt& s, bool graceful);
    void sendConnect(SessionRt& s);
    bool sendToWorker(SessionRt& s, v1::CoreToWorker& msg);
    void onWorkerConnection(SessionRt& s, ipc::Connection* conn);
    void onWorkerMessage(SessionRt& s, const v1::WorkerToCore& msg);
    void onWorkerGone(SessionRt& s, bool crashed);
    void onTransportConnected(SessionRt& s);
    void onTransportDown(SessionRt& s, const v1::Error& err, bool retryable, bool crashed);
    void onAuthRequested(SessionRt& s, const v1::AuthenticationRequested& req);
    void onIdentityObserved(SessionRt& s, const v1::PeerIdentityObserved& obs);
    Status decideIdentity(const v1::CertificateDecisionRequest& req);
    v1::StateEvent identityRequestEvent(const SessionRt& s) const;
    v1::StateEvent credentialPromptEvent(const SessionRt& s) const;
    void sendPendingPrompts(ClientState& c);
    void enterAuthRequired(SessionRt& s);
    void enterIdentityBlocked(SessionRt& s);
    void dropSurfaces(SessionRt& s);
    Status disconnectSession(SessionRt& s, v1::DisconnectReason reason);
    void removeSession(const std::string& key);
    v1::VisibilityTier effectiveTier(const SessionRt& s) const;
    void applyVisibility(SessionRt& s, bool force = false);
    void applyAudio();
    void setFocus(const std::string& sessionKey, const v1::FocusState* reported = nullptr);
    void releaseInput(SessionRt& s);
    void routeInput(const v1::InputEnvelope& input);
    bool inputEligible(const SessionRt& s) const;
    void setShield(bool manual, bool controllerLocked);
    bool shieldActive() const { return shieldManual_ || controllerLocked_; }
    Status wake(const v1::Endpoint& e, ResultMap* result);
    void probeTick(SessionRt& s);
    static std::pair<std::string, std::uint16_t> targetOf(const v1::Endpoint& e, const v1::ConnectionProfile& p);
    // seamless agent (seamless_agent.cpp)
    void startAgent(SessionRt& s);
    void stopAgent(SessionRt& s);
    void pollAgent(SessionRt& s);
    Status agentWindowCommand(SessionRt& s, const v1::WindowCommand& cmd);
    // clipboard
    void onWorkerClipboardOffer(SessionRt& s, const v1::ClipboardOffer& offer);
    void onWorkerClipboardData(SessionRt& s, const v1::ClipboardData& data);
    void onWorkerClipboardRequest(SessionRt& s, const v1::ClipboardRequest& req);
    Status clipboardPaste(const Args& args, ResultMap* result);
    void clipboardClear();
    clipboard::TrustZone zoneOf(const std::string& endpointKey) const;

    Options options_;
    QString socketPath_;
    QString dataDir_;
    QElapsedTimer uptime_;
    ControllerId controllerId_;
    ipc::Server* server_ = nullptr;
    std::map<ipc::Connection*, ClientState> clients_;
    std::uint64_t eventSeq_ = 0;
    bool stopped_ = false;

    std::unique_ptr<storage::Store> store_;
    std::unique_ptr<vault::Vault> vault_;
    std::string vaultError_;
    std::shared_ptr<std::string> passphrase_ = std::make_shared<std::string>();

    std::map<std::string, v1::Endpoint> endpoints_;      // by id bytes
    std::map<std::string, v1::Workspace> workspaces_;
    std::map<std::string, v1::TopologyProfile> topologies_;
    std::string activeWorkspace_;
    v1::DisplayTopology displayTopology_;
    seamless::HostColorAssigner colors_;

    std::map<std::string, std::unique_ptr<SessionRt>> sessions_;  // by session id bytes
    std::map<std::string, v1::VisibilityTier> tierByEndpoint_;
    std::string focused_;   // session key, empty = controller
    v1::FocusState reportedFocus_;
    bool shieldManual_ = false;
    bool controllerLocked_ = false;
    bool muteAll_ = false;
    std::string audioPinned_;

    domain::CommandRegistry registry_;
    std::map<std::string, CmdHandler, std::less<>> handlers_;
    std::map<std::string, std::int64_t> counters_;

    clipboard::ClipboardBroker broker_;
    struct OfferRef { clipboard::EntryId entry = 0; std::string sessionKey; std::string workerOfferId; };
    std::map<clipboard::EntryId, OfferRef> offers_;           // broker entry -> origin worker offer
    struct Delivery { clipboard::SecureText text; std::string targetSession; };
    std::map<std::string, Delivery> deliveries_;              // offer id (bytes) -> pending text for target worker
};

}  // namespace rws::core
