// remotewm-core (design §20.2): local API server, session manager / worker supervisor, focus and
// input routing, shield / controller lock, wake, clipboard brokerage.
// Single-threaded on the Qt event loop; blocking work (WoL bursts, TCP probes) runs on the
// global thread pool and reports back through queued calls.
#pragma once
#include <QElapsedTimer>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QTimer>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core_api.pb.h"
#include "remotewm/audio/policy.h"
#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"
#include "remotewm/clipboard/broker.h"
#include "remotewm/companion_client/client.h"
#include "remotewm/domain/commands.h"
#include "remotewm/ipc/server.h"
#include "remotewm/network/async_runner.h"
#include "remotewm/projection/types.h"
#include "remotewm/seamless/host_color.h"
#include "remotewm/session/policy.h"
#include "remotewm/session/reconnect.h"
#include "remotewm/session/state_machine.h"
#include "remotewm/storage/store.h"
#include "remotewm/vault/one_shot_channel.h"
#include "remotewm/vault/secure_buffer.h"
#include "remotewm/vault/vault.h"

namespace remotewm::rdp { class AudioPlayer; }
namespace remotewm::seamless {
struct DesktopPacket;
class AgentClient;
struct AgentEndpoint;
}  // namespace remotewm::seamless

namespace remotewm::core {
// Quotes arguments into one Windows command line (CommandLineToArgvW rules; agentless.cpp).
std::string windowsCommandLine(const std::vector<std::string>& args);

inline constexpr const char* kCoreVersion = "0.1.0";

struct Options {
    QString dataDir;                         // empty: $XDG_DATA_HOME/remotewm (or ~/.local/share/remotewm)
    QString workerDir;                       // empty: directory of the running executable
    QString socketPath;                      // empty: remotewm::ipc::coreSocketPath()
    QString vaultSealer = "secret-service";  // secret-service | passphrase-stdin | insecure-dev-file
    std::string passphrase;                  // passphrase-stdin: read by main before start()
    int wakeProbeIntervalMs = 2000;
    int defaultWakeTimeoutS = 120;
    bool watchDesktopLock = true;           // subscribe to logind / ScreenSaver signals when built with QtDBus
    int attemptTimeoutMs = 40000;           // connect attempt watchdog (worker gets 15 s itself)
    bool restoreOnStart = true;             // §38.1: re-activate the last workspace at start (setting can veto)
    int relayTimeoutMs = 5000;              // one relay RPC (enrol / wake)
    int autoWakeProbeMs = 800;              // reachability pre-check before an automatic wake
    int clipboardConfirmTimeoutMs = 60000;  // how long a cross-zone paste waits for the user's answer
    // TEST ONLY (`--allow-inline-worker-credentials`): deliver secrets inline to a worker that did not
    // declare WorkerHello.accepts_fd_credentials. Without it such a worker is refused at its hello.
    bool allowInlineWorkerCredentials = false;
    // A projection whose transport was lost (STALE) is revalidated and re-attached automatically:
    // at most this many attempts per round (0 = never), delays base, 2*base, 4*base ... capped at 30 s.
    int projectionReattachAttempts = 6;
    int projectionReattachBaseMs = 2000;
    int shutdownDetachTimeoutMs = 2500;  // stop(): how long core waits for companions to confirm the detach
    // A connection that lasted this long proves the endpoint works with this profile: a later refusal while
    // reconnecting (e.g. a VNC server that refuses until its owner answers a consent prompt after a reboot) is
    // retried slowly instead of stopping. Shorter connections that end in a refusal stop (a server that refuses
    // this client's capabilities right after connecting).
    int stableConnectionMs = 30000;
    int slowRetryFloorMs = 30000;  // such refusals (and busy servers) are retried no faster than this
    // File drag and drop (ADR 0012): local staging of remote files (empty: $XDG_CACHE_HOME/remotewm/drops), how long
    // staged transfers are kept, and how long a cross-zone transfer waits for the user's confirmation.
    QString dropsDir;
    int dropsMaxAgeS = 24 * 3600;
    int transferConfirmTimeoutMs = 60000;
    // ADR 0013: how long a native-stream attempt may take (companion call + handshake) before core falls back to
    // the profile's RDP/VNC transport.
    int streamConnectTimeoutMs = 12000;
};

class WindowRingSink;  // seamless_agent.cpp: IWindowFrameSink on remotewm::frame rings
struct TransferHub;    // transfers.h: file drag and drop (ADR 0012 phase 2)

struct ClientState {
    ipc::Connection* conn = nullptr;
    std::uint64_t serial = 0;  // never reused: identifies the client in deferred replies
    bool helloDone = false;
    bool subscribed = false;
    bool frames = false;
    bool audit = false;
    bool fdRings = false;              // SubscribeRequest.accepts_fd_rings
    bool windowSurfaces = false;       // SubscribeRequest.window_surfaces
    bool hostStats = false;            // SubscribeRequest.host_stats (ADR 0010)
    bool warnedFdOnly = false;         // told once (log + notification) that fd-only surfaces are withheld from it
    std::uint64_t subscribeOrder = 0;  // larger = subscribed later (ring reader election)
    v1::ClientKind kind = v1::CLIENT_KIND_UNSPECIFIED;
};

// An enrolled companion as core presents it: the store record plus the user's name for it.
struct CompanionView {
    companion_client::CompanionRecord record;
    std::string name;     // user-chosen ("relay name") or the companion's own name
    std::string idBytes;  // 16 bytes: RelayInfo.id, Endpoint.companion_id, WakeOnLanConfig.relay_id
};

// A Desktop Projection (design 8.13): the persisted definition plus its runtime transport.
struct ProjectionRt {
    std::string key;         // projection id bytes
    v1::Projection p;        // API form; session/surface ids are filled when published
    std::string sessionKey;  // transport session ("" until the first start)
    std::unique_ptr<companion_client::Tunnel> tunnel;
    std::uint64_t epoch = 0;     // bumped by every start / stop: stale async completions are dropped
    bool remoteStarted = false;  // the companion holds an attached projection for this id
    bool firstFrame = false;
    std::uint32_t reattachAttempt = 0;  // automatic re-attach round: attempts made (0 = none in progress)
    std::uint64_t reattachSeq = 0;      // invalidates scheduled re-attach attempts
    bool reattaching = false;           // an automatic re-attach round is in progress (timer, start or attach)
};
struct DesktopCacheEntry {  // last enumeration of one endpoint's companion
    v1::EndpointVirtualDesktops summary;
    std::vector<v1::VirtualDesktop> desktops;
    std::vector<projection::VirtualDesktopDescriptor> descriptors;
};

// A surface core itself produces (per-window seamless stream) or relays with its descriptor.
struct SurfaceRt {
    v1::SurfaceInfo info;  // stored form: shm.ring_fd_attached == false
    vault::UniqueFd fd;    // sealed ring memfd; invalid for named rings
};

struct SessionRt {
    SessionId id;
    std::string key;            // id as 16 raw bytes
    std::string endpointKey;    // endpoint id bytes
    std::string projectionKey;  // non-empty: transport session of that Desktop Projection (projection.cpp)
    v1::ConnectionProfile profile;
    session::SessionStateMachine sm;
    session::ReconnectScheduler sched;

    ipc::Server* server = nullptr;
    ipc::Connection* worker = nullptr;
    QProcess* proc = nullptr;
    std::string token;
    bool helloOk = false;
    bool workerLive = false;         // a launched worker has not yet been declared gone
    bool userStopped = false;        // explicit / policy disconnect: no reconnect
    bool userRequested = false;      // explicit connect during this run (persistence context)
    bool userDisconnected = false;   // explicit disconnect, latched until the next explicit connect
    bool endOfDay = false;           // closed by session.end_of_day; cleared by the next workspace activation / connect
    bool everNeeded = false;         // referenced by an activated workspace during this run (latched)
    bool hiddenByWorkspace = false;  // no tile in the active workspace
    bool autoProbe = false;          // reachability pre-check before an automatic wake is in flight
    qint64 lastAutoConnectMs = -1;   // core uptime of the last policy-driven connect (cooldown)
    std::uint64_t txSeq = 0;
    std::uint64_t rxSeq = 0;
    QTimer* reconnectTimer = nullptr;
    QTimer* wakeTimer = nullptr;
    QTimer* attemptWatchdog = nullptr;  // bounds every connect attempt (no silent hang in Authenticating)
    qint64 wakeDeadlineMs = 0;
    bool probeInFlight = false;

    v1::Capabilities caps;
    bool haveCaps = false;
    std::map<std::string, v1::SurfaceInfo> surfaces;    // desktop surfaces announced by the worker
    std::map<std::string, vault::UniqueFd> surfaceFds;  // sealed ring memfd per surface id (subset of `surfaces`)
    std::map<std::string, SurfaceRt> windowSurfaces;    // per-window seamless surfaces (by surface id)
    bool workerFdCredentials = false;                   // WorkerHello.accepts_fd_credentials
    bool workerFdRings = false;                         // WorkerHello.publishes_fd_rings
    bool warnedInlineCredential = false;
    std::map<std::uint64_t, v1::RemoteWindow> windows;
    v1::PeerIdentity identity;
    bool haveIdentity = false;
    v1::MetricsUpdated metrics;
    v1::Error lastError;
    bool remoteLocked = false;
    std::string remoteConsole;  // ADR 0014: user | locked | logon | secure_desktop | withheld | "" (unknown)
    std::uint32_t reconnectAttempt = 0;
    std::int64_t connectedSinceMs = 0;
    bool everConnected = false;

    v1::VisibilityTier requestedTier = v1::VISIBILITY_TIER_VISIBLE;
    v1::VisibilityTier appliedTier = v1::VISIBILITY_TIER_UNSPECIFIED;
    bool outputSuppressedByUser = false;
    std::string audioSent;         // serialized AudioPolicy last sent to this worker ("" = none)
    int playbackPercent = 100;
    bool audioRegistered = false;  // known to the audio policy coordinator
    v1::SessionAudioState audio;
    std::uint32_t targetFpsSent = 0;

    v1::AuthenticationRequested pendingAuth;   // request_id != 0 while AUTH_REQUIRED
    v1::PeerIdentityObserved pendingIdentity;  // request_id/identity while IDENTITY_BLOCKED
    bool identityPending = false;
    bool identityChanged = false;  // true: pinned fingerprint mismatch; false: first-seen, unverified
    std::string identityPin;       // pin the observation was compared against ("" = none)
    bool workerAwaitsIdentity = false;
    std::string acceptedFingerprint;      // accepted for this run without pinning
    std::string attemptFingerprint;       // identity observed during the current connect attempt
    bool attemptIdentityTrusted = false;  // ...and it matched the pin / was explicitly accepted
    bool credentialReleased = false;      // at most one vault release per connect attempt
    // RDP Gateway (UC-110): its certificate is reviewed and pinned separately from the target's.
    bool identityGateway = false;    // the pending identity decision is about the gateway
    std::string gatewayFingerprint;  // gateway identity observed during the current attempt
    bool gatewayTrusted = false;
    std::string acceptedGatewayFingerprint;  // accepted for this run without pinning
    bool gatewayCredentialReleased = false;
    std::string driveDirectory;  // broker directory redirected into this session ("" = none)
    bool driveReadOnly = false;
    v1::AudioFormatChanged audioOutput;  // last worker report (output_state / muted / volume)
    bool haveAudioOutput = false;
    v1::RemoteMonitorLayoutChanged monitorLayout;
    bool haveMonitorLayout = false;
    v1::DisplayRequestResult displayResult;
    bool haveDisplayResult = false;
    std::optional<vault::SecureBuffer> oneTimeSecret;  // projection transport: the one-time RFB password of this attach
    bool agentViaCompanion = false;                    // seamless agent reached through the companion tunnel
    // ADR 0011 tier 1 without a desktop session: the session's only transport is the companion's seamless
    // tunnel (no worker). Decided at each connect (agentOnlyFor); `desktopRequested` = the user explicitly
    // asked for the RDP/VNC desktop next to a tier-1 host (session.connect desktop=true), latched until an
    // explicit disconnect.
    bool agentOnly = false;
    bool desktopRequested = false;
    bool hadStableConnection = false;  // connected >= Options::stableConnectionMs since the last explicit connect
    // seamless_mode "pending": the agent offers per-window capture, no frame decoded yet and no window to judge by.
    bool agentOffersPerWindow = false;
    bool perWindowSettled = false;  // a frame arrived, or the first window had its chance: the mode is known

    std::shared_ptr<seamless::AgentClient> agent;  // optional seamless-window agent (seamless_agent.cpp)
    std::string seamlessMode;  // effective: unsupported | region_carved | per_window_capture ("" = not probed)
    std::string seamlessDetail;
    bool seamlessInput = false;  // window-targeted input is injected by the agent
    // Core's role on the agent (several controllers, ONE input owner): owner | observer | unavailable
    // ("" = not probed), and why. Published in EndpointStatus.seamless_detail as "; input=<state>[: reason]".
    std::string seamlessInputState;
    std::string seamlessInputReason;
    qint64 agentObserverNotifiedMs = 0;          // last "window input dropped: observer" notification (rate limit)
    std::shared_ptr<WindowRingSink> windowSink;  // outlives `agent`'s worker thread
    std::unique_ptr<companion_client::Tunnel> agentTunnel;  // companion path
    std::uint64_t agentEpoch = 0;  // invalidates tunnel jobs / retries of an earlier agent attempt
    int agentRetry = 0;
    int agentStateEvents = 0;  // agent connection changes since it was last connected (log noise control)
    std::map<std::uint64_t, std::string> windowSurfaceIds;    // remote window id -> its surface id
    std::map<std::uint64_t, v1::VisibilityTier> windowTiers;  // reported by the shell (ReportWindowVisibility)
    std::map<std::uint64_t, int> windowTiersApplied;          // seamless::StreamTier last sent to the agent
    std::set<std::uint64_t> agentInputReqs;                   // acknowledged input requests in flight
    struct AgentHeldKey {
        std::uint64_t window = 0;
        std::uint32_t keysym = 0, code = 0;
    };
    std::map<std::uint64_t, AgentHeldKey>
        agentKeysDown;               // key identity (physical code, else keysym) -> what was pressed
    std::uint32_t agentButtons = 0;  // PointerButtonMask held through the agent
    std::uint64_t agentPointerWindow = 0;
    std::int32_t agentPointerX = 0, agentPointerY = 0, agentWheelX = 0, agentWheelY = 0;
    QTimer* agentTimer = nullptr;
    // ---- desktop mode (ADR 0010, desktop.cpp): what a protocol v3 agent adds
    int agentProtocol = 0;         // negotiated seamless protocol version (0 = not connected)
    bool agentMultiInput = false;  // every input-capable controller injects: there is no observer role
    bool agentAppAudio = false;
    std::set<std::pair<std::string, std::uint8_t>> desktopReads;
    bool desktopChannel = false;
    bool microphoneSink = false;
    bool webLinks = false;
    bool processPlayback = false, playbackPending = false, playbackFailed = false;
    bool processPlaybackOnly = false;
    std::uint64_t playbackWindow = 0;
    int desktopSubscription = -1;
    std::string pasteToken;
    std::uint64_t pasteWindow = 0;
    qint64 pasteDeadline = 0;
    std::uint8_t desktopAllowed = 0;
    std::shared_ptr<rdp::AudioPlayer> desktopAudio;
    qint64 lastInputNotice = -3000;
    bool agentApps = false, agentStats = false, agentIcons = false, agentPresence = false, agentWindowStates = false;
    v1::HostStats hostStats;    // last sample (sampled_unix_ms == 0: none yet)
    int statsIntervalSent = 0;  // stats subscription currently asked of the agent (ms, 0 = none)
    std::vector<v1::PresenceClient> presence;
    struct IconRt {
        std::uint32_t serial = 0, width = 0, height = 0;
        std::string argb;
    };
    std::map<std::uint64_t, IconRt> windowIcons;  // by window id; bounded by the window count
    // Requests to the agent that a core client is waiting on (by agent request id).
    struct AgentPending {
        enum class Kind { Launch, Apps, Icon } kind = Kind::Launch;
        std::uint64_t clientSerial = 0, requestId = 0;
        std::uint64_t window = 0;
        bool withoutIcons = false;
        std::uint32_t offset = 0;
        qint64 deadlineMs = 0;
    };
    std::map<std::uint64_t, AgentPending> agentPending;

    // ---- agentless tier, ADR 0011 (agentless.cpp): RDP RemoteApp
    std::string railState;  // "" (not RDP) | off | negotiating | active | refused | fallback
    std::string railDetail;
    std::string connectDetail;  // ConnectionStateChanged.detail while connecting (e.g. waiting_for_remote_approval)
    struct RailLaunch {
        std::uint64_t clientSerial = 0, requestId = 0;
    };
    std::map<std::uint64_t, RailLaunch> railLaunches;  // worker request id -> waiting client

    // ---- RemoteWM native stream, ADR 0013 (stream.cpp). Decided at every explicit connect: when the endpoint's
    // companion grants scope `stream`, attempts first arm a stream session on the companion and run
    // remotewm-stream-worker; any failure before the stream is up falls back to the profile's own transport (RDP / VNC
    // / agent only) for the rest of this connection, without user action.
    bool streamWanted = false;
    bool streamActive = false;  // the current worker is remotewm-stream-worker (profile.protocol() == REMOTEWM_STREAM)
    std::string streamState;    // "" | starting | connecting | connected | fallback
    std::string streamDetail;   // transport description, or why it fell back
    v1::Protocol streamFallbackProtocol = v1::PROTOCOL_UNSPECIFIED;  // the profile's own protocol
    std::optional<vault::SecureBuffer> streamSecret;  // TLS-exporter session secret for this attempt (one use)
    std::string streamHost;
    std::uint16_t streamPort = 0;
    std::uint64_t streamEpoch = 0;  // invalidates companion calls / deadlines of earlier attempts
    std::uint32_t streamFallbacks = 0;
    bool streamEverUp = false;  // ADR 0014: the stream was connected in this session (since the last explicit connect)

    std::uint64_t inputForwarded = 0;
    std::uint64_t inputDropped = 0;
    // diagnostics (§34.1)
    std::uint32_t reconnectCount = 0;
    std::uint32_t workerRestarts = 0;
    std::uint64_t framesRelayed = 0;
    qint64 lastFrameMs = -1;  // core uptime of the last relayed frame
    qint64 fpsWindowStartMs = 0;
    std::uint64_t fpsWindowFrames = 0;
    std::uint32_t relayFpsX10 = 0;
    std::uint64_t routeLatencySumUs = 0, routeLatencySamples = 0;
    std::uint32_t routeLatencyMaxUs = 0;
    qint64 stateSinceMs = 0;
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

    // Ring of recent structured log lines for the diagnostics bundle. Only remotewm-core's main
    // installs it (tests keep their own sink); lines are redacted again on export.
    static void installLogRing(std::size_t maxLines = 2000);
    // A line produced elsewhere (a worker's stderr): to stderr and the ring, as core's own lines.
    static void appendLogLine(const std::string& line);
    static std::vector<std::string> recentLogLines();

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
    // ---- surfaces and ring descriptors (surfaces.cpp)
    enum class SurfaceDelivery { None, Plain, WithFd };
    SurfaceDelivery surfaceDelivery(const ClientState& c, const v1::SurfaceInfo& info, bool hasFd) const;
    void sendSurface(ClientState& c, const v1::SurfaceInfo& info, int ringFd, bool removed);
    void announceSurface(const v1::SurfaceInfo& info, int ringFd, bool removed = false);
    void sendLiveSurfaces(ClientState& c, bool withFd);
    // seamless_agent.cpp: pause per-window streams nobody presents. newPresenter: a client was just handed
    // the window rings (new subscriber / new ring reader): windows whose tier did not change are resent in full.
    void updateWindowStreamDemand(bool newPresenter = false);
    static std::string seamlessDetailText(const SessionRt& s);  // seamlessDetail + "; input=<state>[: reason]"
    void retractFdSurfaces(ClientState& c);
    void electRingReader(ClientState* preferred);
    void clientUnsubscribed(std::uint64_t serial);
    void fillStatus(v1::GetStatusResponse* out) const;
    void fillSnapshot(v1::Snapshot* out, const ClientState* viewer = nullptr);
    void sendSnapshot(ClientState& c);
    // A subscribed shell without accepts_fd_rings: fd-only surfaces are neither announced to it
    // nor listed in the Session.surfaces it is sent.
    static bool hidesFdSurfaces(const ClientState* c) {
        return c && c->subscribed && !c->fdRings && c->kind == v1::CLIENT_KIND_SHELL;
    }
    void warnLegacyClient(ClientState& c, const char* why);
    std::string resolveWorkspaceVariant(const std::string& workspaceKey) const;
    Status deleteWorkspace(const std::string& key);
    void sanitizeWorkspaceVariants();
    void followTopologyVariant();
    v1::Endpoint decorated(const v1::Endpoint& e) const;
    v1::Workspace decorated(const v1::Workspace& w) const;
    v1::FocusState focusState() const;
    void publishEndpoint(const std::string& endpointKey, bool removed = false);
    void notify(const std::string& severity, const std::string& text, const std::string& endpointKey = {});
    void audit(storage::AuditEventType type, const std::string& action, const std::string& endpointKey,
               const std::string& sessionKey, const std::map<std::string, std::string>& detail = {});
    Status reloadFromStore();
    Status openVault();
    // Secret Service sealer: the keyring daemon may show a dialog (KWallet's "create a wallet" wizard, an unlock
    // prompt) and block for as long as the user takes, so the vault is opened on a helper thread. Requests that need
    // it (SetCredential with a secret, UnlockVault) and sessions asking for their saved credential wait meanwhile.
    void startVaultOpen(const char* why);
    void finishVaultOpen(std::unique_ptr<vault::Vault> vault, const std::string& error);
    bool vaultOpening() const { return vaultOpening_; }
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
    void registerCommand(const char* id, const char* title, domain::CommandCategory cat,
                         std::initializer_list<const char*> args, CmdHandler handler);
    ClientState* clientBySerial(std::uint64_t serial);
    // Runs `work` on the network runner and `done` back on the core loop (dropped if core is gone).
    Status runAsync(std::function<void()> work, std::function<void()> done);

    // ---- enrolled companions / relays (companions.cpp)
    void openCompanionStore();
    void relayEnrol(ClientState& c, std::uint64_t requestId, const v1::RelayEnrolRequest& req);
    void fillRelays(v1::ListRelaysResponse* out) const;
    Status deleteRelay(const v1::DeleteRelayRequest& req);
    std::optional<CompanionView> relayFor(const v1::WakeOnLanConfig& w, std::string* why) const;
    static v1::RelayInfo toProto(const CompanionView& v);
    std::vector<CompanionView> companionViews() const;
    std::optional<CompanionView> companionById(const std::string& idBytes) const;
    std::optional<CompanionView> companionForEndpoint(const std::string& endpointKey) const;
    std::optional<CompanionView> resolveCompanion(const std::string& ref) const;  // name, id, companion name or address
    companion_client::Client companionClient(const CompanionView& v, int timeoutMs = 0) const;
    std::map<std::string, std::string> companionAliases() const;
    void saveCompanionAliases(const std::map<std::string, std::string>& aliases);
    void companionRemovedFromEndpoint(const std::string& endpointKey);

    // ---- virtual desktop projection (projection.cpp)
    void loadProjections();
    Status saveProjection(const ProjectionRt& pr);
    ProjectionRt* projectionByKey(const std::string& key);
    ProjectionRt* projectionByRef(const std::string& ref);
    v1::Projection toProto(const ProjectionRt& pr) const;
    void publishProjection(const ProjectionRt& pr, bool removed = false);
    void setProjectionState(ProjectionRt& pr, v1::ProjectionState state, const std::string& detail,
                            const Error* error = nullptr, bool readyButInactive = false);
    void fillDesktopSummary(const std::string& endpointKey, v1::EndpointVirtualDesktops* out) const;
    void listVirtualDesktops(ClientState& c, std::uint64_t requestId, const v1::ListVirtualDesktopsRequest& req);
    void adoptEnumeration(const std::string& endpointKey,
                          const Result<companion_client::ProjectionCapabilityReport>& report,
                          const Result<std::vector<projection::VirtualDesktopDescriptor>>& desktops);
    Result<v1::Projection> upsertProjection(v1::Projection p);
    Status deleteProjection(const std::string& key);
    Status startProjection(ProjectionRt& pr, bool confirm, ResultMap* result, bool reattach = false);
    void projectionAttach(ProjectionRt& pr, companion_client::StartedProjection started,
                          std::unique_ptr<companion_client::Tunnel> tunnel);
    void projectionAuth(SessionRt& s, const v1::AuthenticationRequested& req);
    void projectionSessionDown(SessionRt& s, const v1::Error& err);
    void projectionSessionClosed(SessionRt& s);
    void projectionFrame(SessionRt& s);
    void projectionRemoteLock(SessionRt& s);
    void projectionTunnelClosed(const std::string& key, std::uint64_t epoch, const std::string& reason);
    void releaseProjectionTransport(ProjectionRt& pr, bool destroyOutput);
    void stopProjection(ProjectionRt& pr, bool destroyOutput, const std::string& why);
    void closeProjectionTunnels();
    void scheduleProjectionReattach(ProjectionRt& pr, bool newRound);
    void tryProjectionReattach(const std::string& key, std::uint64_t seq);
    void projectionReattachFailed(ProjectionRt& pr, const Error& error);
    void kickStaleProjections(const std::string& endpointKey);
    void detachProjectionsAtShutdown();
    void registerProjectionCommands();

    // ---- session policy (policy.cpp)
    void loadPolicySettings();
    Status setPolicy(const std::string& key, const std::string& value);
    void fillPolicy(ResultMap* out) const;
    domain::PersistencePolicy persistenceOf(const v1::Endpoint& e, const v1::ConnectionProfile& p) const;
    session::PersistenceDecision persistenceDecision(const v1::Endpoint& e, const SessionRt* s) const;
    void evaluatePersistence(const char* why, bool deliberate = false);
    bool inActiveWorkspace(const std::string& endpointKey) const;
    bool isSensitive(const std::string& endpointKey, const v1::ConnectionProfile& p) const;
    Status activateWorkspace(const std::string& workspaceKey, bool explicitByUser, ResultMap* result);
    Status endOfDay(const Args& args, ResultMap* result);
    void restoreAtStart();
    // Endpoints with a session the user wants up (not stopped by the user), saved shortly after each change so a
    // core that crashed and was restarted (systemd Restart=on-failure) reconnects them (soak finding).
    void scheduleSaveWantedSessions();
    QTimer* wantedSaveTimer_ = nullptr;
    std::string wantedSaved_;
    void activeWorkspaceEdited();
    void applyLockPolicy();
    std::uint32_t targetFpsFor(const SessionRt& s, v1::VisibilityTier tier) const;
    void autoConnect(const v1::Endpoint& e);

    // ---- audio (audio.cpp)
    audio::SessionAudioCapability audioCapability(const SessionRt& s) const;
    void audioSessionUp(SessionRt& s);
    void audioSessionDown(SessionRt& s);
    void syncAudio();
    void registerAudioCommands();

    // ---- topology (topology.cpp)
    Result<v1::TopologyProfile> upsertTopology(v1::TopologyProfile t);
    Status deleteTopology(const std::string& key);
    void onDisplayTopology(const v1::DisplayTopology& t);
    void setActiveTopology(const std::string& key);
    v1::TopologyProfile decorated(const v1::TopologyProfile& t) const;

    // ---- diagnostics (diagnostics.cpp)
    void fillDiagnostics(const v1::GetDiagnosticsRequest& req, v1::GetDiagnosticsResponse* out);
    void noteFrame(SessionRt& s);
    void noteState(SessionRt& s);

    // ---- sessions (sessions.cpp)
    SessionRt* sessionByKey(const std::string& key);
    SessionRt* sessionForEndpoint(const std::string& endpointKey);
    // `viewer`: the client the copy is for (nullptr = neutral form). It decides whether fd-only
    // surfaces are listed and whether RemoteWindow.surface_id is filled (window_surfaces clients).
    v1::Session toProto(const SessionRt& s, const ClientState* viewer = nullptr) const;
    void publishSession(SessionRt& s, bool removed = false);
    bool applyEvent(SessionRt& s, session::SessionEvent e);
    void forceOffline(SessionRt& s);
    Result<SessionRt*> ensureSession(const v1::Endpoint& e);
    SessionRt* createSession(const std::string& endpointKey, const v1::ConnectionProfile& profile);
    bool hiddenByActiveWorkspace(const SessionRt& s) const;
    Status connectEndpoint(const v1::Endpoint& e, bool wakeFirst);
    void beginAttempt(SessionRt& s);
    Status launchWorker(SessionRt& s);
    void teardownWorker(SessionRt& s, bool graceful);
    void sendConnect(SessionRt& s);
    bool webLinksAllowed(const SessionRt& session) const;
    void openWebLink(const v1::OpenWebLinkRequest& request);
    bool microphoneAllowed(const SessionRt& session) const;
    void routeMicrophone(const v1::MicrophoneSamples& samples);
    void syncDesktopChannel(SessionRt& s);
    void onDesktopPacket(SessionRt& s, const seamless::DesktopPacket& packet);
    bool sendClipboard(SessionRt& s, v1::CoreToWorker& msg, bool sensitive = false);
    bool sendToWorker(SessionRt& s, v1::CoreToWorker& msg,
                      bool sensitive = false);  // sensitive: frame wiped once written
    void onWorkerConnection(SessionRt& s, ipc::Connection* conn);
    void onWorkerMessage(SessionRt& s, const v1::WorkerToCore& msg, ipc::ReceivedFds& fds);
    // Delivers a secret to the session's worker: one-shot descriptor when the worker declared
    // support, otherwise the deprecated inline path (sendSensitive). Consumes `secret`.
    bool sendCredentialToWorker(SessionRt& s, v1::CoreToWorker& msg, vault::SecureBuffer secret);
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
    void setFocus(const std::string& sessionKey, const v1::FocusState* reported = nullptr);
    void releaseInput(SessionRt& s);
    void routeInput(const v1::InputEnvelope& input);
    bool inputEligible(const SessionRt& s) const;
    void setShield(bool manual, bool controllerLocked) { setShieldState(manual, controllerLocked, sleepShield_); }
    void setShieldState(bool manual, bool controllerLocked, bool sleepShield);
    bool shieldActive() const { return shieldManual_ || controllerLocked_ || sleepShield_; }
    Status wake(const v1::Endpoint& e, ResultMap* result);
    void wakeFailed(const std::string& sessionKey, v1::ErrorCode code, const std::string& message);
    void wakeEmitted(const std::string& sessionKey, const char* mechanism, int packets, int timeoutS);
    bool probeTarget(const v1::Endpoint& e, const v1::ConnectionProfile& p, std::string* host,
                     std::uint16_t* port) const;
    void probeTick(SessionRt& s);
    static std::pair<std::string, std::uint16_t> targetOf(const v1::Endpoint& e, const v1::ConnectionProfile& p);
    // seamless agent (seamless_agent.cpp)
    void startAgent(SessionRt& s);
    // Tier 1 (ADR 0011): true when the endpoint's session should be the companion seamless tunnel alone.
    // `warn` (optional) is set when an RDP desktop session is opened although a tier-1 host is present.
    bool agentOnlyFor(const v1::Endpoint& e, const v1::ConnectionProfile& p, bool desktopRequested,
                      bool* warn = nullptr) const;
    void beginAgentOnlyAttempt(SessionRt& s);
    void agentOnlyDown(SessionRt& s, v1::ErrorCode code, const std::string& why, bool retryable);
    void stopAgent(SessionRt& s);
    void pollAgent(SessionRt& s);
    Status agentWindowCommand(SessionRt& s, const v1::WindowCommand& cmd);
    void openAgentTunnel(SessionRt& s);
    void launchAgent(SessionRt& s, const seamless::AgentEndpoint& ep, bool reconnect);
    void agentLost(SessionRt& s, const std::string& why);
    void broadcastWindow(const SessionRt& s, const v1::RemoteWindow& w, bool isNew);
    bool windowRingsNamed() const;
    bool applyWindowTier(SessionRt& s, std::uint64_t windowId);  // true when a keyframe was requested with it
    Status reportWindowVisibility(const v1::ReportWindowVisibility& r);
    bool routeWindowInput(SessionRt& s, const v1::InputEnvelope& input);
    void agentReleaseInput(SessionRt& s);
    // ---- desktop mode, ADR 0010 (desktop.cpp)
    void loadClientIdentity();
    v1::ClientIdentity clientIdentity() const;
    Result<v1::ClientIdentity> setClientIdentity(const v1::SetClientIdentityRequest& req);
    bool handleDesktopRequest(ClientState& c, std::uint64_t id, const v1::ClientToCore& msg);  // false: not one of ours
    void broadcastExcept(v1::StateEvent ev, const ClientState* except);
    void stampWindow(const SessionRt& s, v1::RemoteWindow* w) const;  // focus client name / colour / focused_by_other
    void agentCapabilities(SessionRt& s);  // (re)read the v3 capabilities of a connected agent
    bool agentDesktopEvent(SessionRt& s, const void* agentClientEvent);  // true when the event was consumed
    void agentRequestCompleted(SessionRt& s, std::uint64_t req, bool ok, const std::string& error);
    void agentDesktopReset(SessionRt& s, const std::string& why);  // agent gone: fail waiters, drop caches
    void publishPresence(const SessionRt& s);
    void publishHostStats(const SessionRt& s);
    v1::HostStats hostStatsOf(const SessionRt& s) const;
    void updateStatsDemand();
    void desktopTick();
    void armDesktopTimer();
    void fillAppsPage(const std::string& endpointKey, std::uint32_t offset, bool withoutIcons, bool fromCache,
                      v1::ListAppsResponse* out) const;
    void restampWindows(SessionRt& s);  // presence changed: names / colours of the focus owners
    Status windowGate(
        const SessionRt& s) const;  // shield / lock / connected / view-only gate of endpoint-changing commands
    Status launchApp(ClientState& c, std::uint64_t id, const v1::LaunchAppRequest& req);
    Status listApps(ClientState& c, std::uint64_t id, const v1::ListAppsRequest& req, bool* deferred);
    Status getWindowIcon(ClientState& c, std::uint64_t id, const v1::GetWindowIconRequest& req, bool* deferred);
    // ---- agentless tier, ADR 0011 (agentless.cpp)
    Status normaliseRemoteApps(v1::ConnectionProfile& p) const;
    std::string effectiveRailMode(const SessionRt& s) const;
    void adjustConnectForRail(SessionRt& s, v1::Connect* c);
    bool railActive(const SessionRt& s) const;
    void applyRailSeamless(SessionRt& s);
    void onRailStatus(SessionRt& s, const v1::RailStatus& st);
    void onRemoteAppLaunchResult(SessionRt& s, const v1::RemoteAppLaunchResult& r);
    void onWorkerWindowIcon(SessionRt& s, const v1::WindowIconData& ic);
    Status railWindowCommand(SessionRt& s, const v1::WindowCommand& wc);
    const v1::ConnectionProfile* remoteAppProfile(const std::string& endpointKey) const;
    bool listRemoteApps(const v1::ListAppsRequest& req,
                        v1::ListAppsResponse* out) const;  // false: not a RemoteApp endpoint
    Status launchRemoteApp(ClientState& c, std::uint64_t id, const v1::LaunchAppRequest& req, bool* handled);
    void railSessionReset(SessionRt& s, const std::string& why);
    void fillTier(const v1::Endpoint& e, v1::EndpointStatus* st) const;
    // ---- RemoteWM native stream, ADR 0013 (stream.cpp)
    bool streamWantedFor(const v1::Endpoint& e, const v1::ConnectionProfile& p, std::string* why = nullptr) const;
    // ADR 0014 (stream.cpp): console state reported by the stream worker -> audit, notification, seamless re-open.
    static std::string consoleStateOf(const v1::RemoteSessionLocked& m);
    void remoteConsoleChanged(SessionRt& s, const std::string& before);
    void beginStreamAttempt(SessionRt& s);
    bool streamKeepsRetrying(const SessionRt& s) const;
    // The stream did not come up: switch this connection to the profile's transport and retry now. False when the
    // session was not attempting the stream (the caller handles the failure as usual).
    bool streamFallback(SessionRt& s, const std::string& why);
    void streamAuth(SessionRt& s, const v1::AuthenticationRequested& req);
    void streamConnected(SessionRt& s);
    void adjustConnectForStream(SessionRt& s, v1::Connect* c);
    void fillStreamStatus(const v1::Endpoint& e, v1::EndpointStatus* st) const;
    // RDP feature wiring (rdp_features.cpp): gateway pins, drive redirection, displays
    std::string gatewayPin(const std::string& profileId) const;
    Status setGatewayPin(const std::string& profileId, const std::string& fingerprint);
    void fillDriveRedirection(SessionRt& s, v1::Connect* c);
    void applyZoneClipboardPolicy(const SessionRt& s, v1::ClipboardPolicy* policy) const;
    bool zoneAllowsRichClipboard(const std::string& endpointKey) const;
    void onMonitorLayout(SessionRt& s, const v1::RemoteMonitorLayoutChanged& layout);
    void onDisplayResult(SessionRt& s, const v1::DisplayRequestResult& result);
    void onAudioFormat(SessionRt& s, const v1::AudioFormatChanged& fmt);
    void registerDisplayCommands();
    void autoResizeForTile(SessionRt& s, const v1::Tile* tile, const v1::ReportTileGeometry& g);
    // clipboard
    void onWorkerClipboardOffer(SessionRt& s, const v1::ClipboardOffer& offer);
    void onWorkerClipboardData(SessionRt& s, const v1::ClipboardData& data);
    void onWorkerClipboardRequest(SessionRt& s, const v1::ClipboardRequest& req);
    Status clipboardPaste(const Args& args, ResultMap* result);
    Status clipboardConfirm(const Args& args, ResultMap* result);
    Status pasteToSession(SessionRt& s, clipboard::EntryId entry, bool confirmed, ResultMap* result,
                          const v1::ClipboardData* localRich = nullptr);
    void clipboardClear();
    clipboard::TrustZone zoneOf(const std::string& endpointKey) const;
    void controllerClipboardOffer(ClientState& c, std::uint64_t requestId, const v1::ClipboardOffer& offer);
    void controllerClipboardData(ClientState& c, std::uint64_t requestId, const v1::ClipboardData& data);
    bool liveRichOffer(clipboard::EntryId entry, clipboard::TrustZone zone) const;
    void fetchForController(ClientState& c, std::uint64_t requestId, const v1::ClipboardRequest& req,
                            clipboard::EntryId entry, SessionRt& origin, const std::string& offerId);
    void controllerClipboardRequest(ClientState& c, std::uint64_t requestId, const v1::ClipboardRequest& req);
    std::uint64_t askClipboardConfirmation(const clipboard::PasteOutcome& out, clipboard::EntryId entry,
                                           const std::string& targetSessionKey, const std::string& targetEndpointKey,
                                           clipboard::TrustZone targetZone);

    // ---- file drag and drop, ADR 0012 phase 2 (transfers.cpp; helpers live in TransferOps there)
    friend struct TransferOps;
    static void describeTransferRoutes(const SessionRt& s, v1::Session& out);
    void initTransfers();
    void stopTransfers();
    bool handleTransferRequest(ClientState& c, std::uint64_t id,
                               const v1::ClientToCore& msg);              // false: not one of ours
    bool agentTransferEvent(SessionRt& s, const void* agentClientEvent);  // true when the event was consumed
    void onWorkerFileMessage(SessionRt& s, const v1::WorkerToCore& msg);
    void transfersSessionGone(SessionRt& s, bool agentOnly, const std::string& why);  // agent / worker connection ended
    void transfersShieldChanged();

    Options options_;
    QString socketPath_;
    QString dataDir_;
    QElapsedTimer uptime_;
    ControllerId controllerId_;
    ipc::Server* server_ = nullptr;
    std::map<ipc::Connection*, ClientState> clients_;
    std::uint64_t eventSeq_ = 0;
    std::uint64_t ringReader_ = 0;  // serial of the one client that receives ring descriptors (0 = none)
    std::uint64_t subscribeSeq_ = 0;
    bool stopped_ = false;

    std::unique_ptr<storage::Store> store_;
    std::unique_ptr<vault::Vault> vault_;
    std::string vaultError_;
    bool vaultOpening_ = false;
    bool vaultOpenRedispatch_ = false;  // re-running requests that waited for an open: no second attempt
    struct VaultWaiter {
        std::uint64_t clientSerial = 0;
        v1::ClientToCore request;  // holds a secret until replayed; wiped then
    };
    std::vector<VaultWaiter> vaultWaiters_;
    // Sessions whose credential request waits for the vault to open: session key -> the request to answer then.
    std::vector<std::pair<std::string, v1::AuthenticationRequested>> vaultWaitingSessions_;
    std::shared_ptr<std::string> passphrase_ = std::make_shared<std::string>();

    std::map<std::string, v1::Endpoint> endpoints_;  // by id bytes
    std::map<std::string, v1::Workspace> workspaces_;
    std::map<std::string, v1::TopologyProfile> topologies_;
    std::string activeWorkspace_;
    v1::DisplayTopology displayTopology_;
    seamless::HostColorAssigner colors_;

    std::map<std::string, std::unique_ptr<SessionRt>> sessions_;  // by session id bytes
    std::map<std::string, v1::VisibilityTier> tierByEndpoint_;
    std::string focused_;  // session key, empty = controller
    v1::FocusState reportedFocus_;
    bool shieldManual_ = false;
    bool controllerLocked_ = false;
    bool sleepShield_ = false;  // engaged by PrepareForSleep(true), lifted on resume
    bool sleeping_ = false;
    std::uint64_t clientSerial_ = 0;
    std::string activeTopology_;

    std::unique_ptr<network::AsyncRunner> runner_;
    std::unique_ptr<companion_client::CompanionStore> companions_;
    std::string companionsError_;
    std::map<std::string, std::unique_ptr<ProjectionRt>> projections_;  // by projection id bytes
    std::map<std::string, DesktopCacheEntry> desktopCache_;             // by endpoint id bytes
    audio::AudioPolicyCoordinator audio_;
    audio::AudioMode audioModeBeforeMute_ = audio::AudioMode::FollowFocus;
    std::set<std::string> audioMix_;  // session keys in the mix set

    // policy settings (persisted under "policy.*")
    domain::ControllerLockPolicy lockPolicy_ = domain::ControllerLockPolicy::ShieldedPersistence;
    std::set<int> sensitiveZones_{v1::TRUST_ZONE_RESTRICTED};
    std::string endOfDayPolicy_ = "keep";
    bool restoreSetting_ = true;
    clipboard::TrustZone controllerZone_ = clipboard::TrustZone::Personal;

    domain::CommandRegistry registry_;
    std::map<std::string, CmdHandler, std::less<>> handlers_;
    std::map<std::string, std::int64_t> counters_;

    clipboard::ClipboardBroker broker_;
    // sessionKey empty = controller-local clipboard offered by the client with `clientSerial`.
    struct OfferRef {
        clipboard::EntryId entry = 0;
        std::string sessionKey;
        std::string workerOfferId;
        std::uint64_t clientSerial = 0;
        bool lazy = false;  // size unknown at offer time: content is fetched only on paste
        bool hasText = true;
        std::set<int> richFormats{};  // v1::ClipboardFormat values other than text that the origin offers
    };
    std::map<clipboard::EntryId, OfferRef> offers_;  // broker entry -> origin worker offer
    struct Delivery {
        clipboard::SecureText text;  // wiped bytes for a single local format, or broker text
        std::string targetSession;
        bool hasText = true;
        std::string originSession, originOfferId;  // rich formats are fetched from the origin on demand
        std::set<int> richFormats;
    };
    struct PendingPaste {
        std::string targetSession;
        bool confirmed = false;
    };  // waiting for a lazy text fetch
    std::map<clipboard::EntryId, PendingPaste> pendingPastes_;
    // A controller paste (remote -> this computer) waiting for a lazy origin to deliver the text.
    struct PendingControllerPaste {
        std::uint64_t clientSerial = 0, requestId = 0;
        v1::ClipboardRequest req;
    };
    std::map<clipboard::EntryId, PendingControllerPaste> pendingControllerPastes_;
    struct RichFetch {
        std::string originSession, originOfferId;
        int format = 0;
        std::string targetSession, deliveryId;
    };
    std::vector<RichFetch> richFetches_;
    std::map<std::string, Delivery> deliveries_;  // offer id (bytes) -> pending text for target worker
    struct PendingConfirm {
        clipboard::EntryId entry = 0;
        std::string targetSession;
        qint64 deadlineMs = 0;
    };  // "" = controller
    std::map<std::uint64_t, PendingConfirm> confirms_;
    std::uint64_t confirmSeq_ = 0;

    // desktop mode (ADR 0010)
    v1::ClientIdentity client_;  // this controller towards seamless agents (settings client.*)
    bool clientColorIsDefault_ = true;
    std::map<std::string, std::vector<v1::AppInfo>> appsCache_;
    std::map<std::string, std::string> railFallback_;  // endpoint id -> why RemoteApp was refused (auto: full desktop)
    std::uint64_t railLaunchSeq_ = 0;
    struct RailPendingLaunch {
        std::string appId;
        std::uint64_t clientSerial = 0, requestId = 0;
    };
    std::map<std::string, RailPendingLaunch>
        railPendingLaunch_;  // endpoint -> launch that is connecting it  // launcher catalogue by endpoint id bytes
    qint64 statsLeaseUntilMs_ = 0;            // GetHostStats keeps the agents' stats subscriptions alive until then
    QTimer* desktopTimer_ = nullptr;          // pending agent replies / stats lease
    std::shared_ptr<TransferHub> transfers_;  // file drag and drop (transfers.cpp)
};

}  // namespace remotewm::core
