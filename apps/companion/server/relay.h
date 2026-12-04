// rws-companion relay internals: configuration, persistent state, request handling.
// Built as a static library so the integration test can run the relay in-process.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rws/base/ids.h"
#include "rws/base/result.h"
#include "rws/projection/provider.h"
#include "rws/wol/sender.h"
#include "tls.h"

namespace rws::companion {

inline constexpr const char* kVersion = "0.1.0";
inline constexpr std::uint16_t kDefaultPort = 47810;

struct AllowedEndpoint {
    wol::MacAddress mac;
    std::string name;
};

struct RelayConfig {
    std::string name = "rws-companion";
    std::string listenAddress = "0.0.0.0";
    std::uint16_t port = kDefaultPort;
    std::vector<AllowedEndpoint> allowed;  // ONLY these MACs may ever be woken

    // Emission policy is fixed by the relay operator; requests cannot choose addresses or
    // payloads ("no arbitrary packet forwarding", §18.3).
    std::vector<std::uint16_t> wakePorts{9, 7};
    std::string wakeInterface;
    bool interfaceBroadcasts = true;
    bool limitedBroadcast = false;
    std::vector<std::string> wakeAddresses;
    std::vector<wol::UdpTarget> explicitTargets;
    wol::BurstPolicy burst;

    int maxWakesPerMinute = 6;         // per enrolled controller
    int maxWakesPerMinuteGlobal = 30;  // across all controllers
    std::chrono::milliseconds freshnessWindow{30'000};
    std::chrono::milliseconds ioTimeout{5'000};
    int maxConnections = 32;  // includes long-lived tunnel connections
    int maxTunnels = 8;       // concurrent stream tunnels (all controllers)
    int maxProjectionStartsPerMinute = 20;  // per enrolled controller

    // Dedicated virtual outputs offered for projection (Linux: one loopback-only Xvnc each).
    // Empty: projection capabilities honestly report Unsupported.
    struct ProjectionOutput {
        std::string name;
        std::vector<std::string> sessionCommand;
    };
    std::vector<ProjectionOutput> projectionOutputs;
    std::string xvncPath = "Xvnc", vncpasswdPath = "vncpasswd", vncconfigPath = "vncconfig";
    std::string projectionRuntimeDir;

    // The local rws-seamless-agent socket (the only non-projection tunnel target). Both unset:
    // seamless tunnels answer Unsupported.
    std::string seamlessAgentUnixSocket;
    std::uint16_t seamlessAgentTcpPort = 0;  // always 127.0.0.1

    Status validate() const;
    static Result<RelayConfig> fromJson(const std::string& text);
    static Result<RelayConfig> loadFile(const std::filesystem::path& path);
    static std::string exampleJson();
};

std::filesystem::path defaultConfigPath();  // $XDG_CONFIG_HOME/rws-companion/config.json
std::filesystem::path defaultStateDir();    // $XDG_STATE_HOME/rws-companion

// Scope names used in the CLI/state files; numeric values are companion.proto Scope.
inline constexpr int kScopeCount = 12;
const char* scopeName(int scope) noexcept;
int scopeFromName(std::string_view name) noexcept;  // 0 if unknown
// Parses a comma separated scope list. Besides the canonical names it accepts the group
// alias "projection" = vdesktop.enumerate + vdesktop.project + voutput.manage.
Result<std::vector<int>> parseScopeList(std::string_view list);
bool scopeImplemented(int scope) noexcept;

struct Controller {
    std::string fingerprint;
    std::string name;
    std::vector<int> scopes;
    std::int64_t enrolledAtUnixMs = 0;
    bool has(int scope) const;
};

// Files (all 0600 inside a 0700 directory): cert.pem, key.pem, companion_id,
// controllers.json, pending_enrolments.json, audit.log. Cross-process safe via flock.
class StateStore {
public:
    explicit StateStore(std::filesystem::path dir);
    Status init(const std::string& companionName);

    const tls::Identity& identity() const noexcept { return identity_; }
    const std::string& companionId() const noexcept { return companionId_; }
    const std::string& fingerprint() const noexcept { return fingerprint_; }
    const std::filesystem::path& dir() const noexcept { return dir_; }

    Result<std::vector<Controller>> controllers() const;
    Result<Controller> findController(const std::string& fingerprint) const;  // NotFound
    Status revokeController(const std::string& fingerprintPrefix);

    // Returns the one-time code to show to the user (never stored: only its derived key is).
    Result<std::string> createEnrolmentCode(const std::vector<int>& scopes, std::chrono::seconds ttl, std::int64_t nowUnixMs);
    // Consumes a pending enrolment whose proof matches. Unauthenticated otherwise (and the
    // failure is counted against all pending codes; 5 failures invalidate a code).
    Result<Controller> completeEnrolment(const tls::Bytes32& exporter, std::string_view clientProof,
                                         const std::string& controllerFingerprint, const std::string& controllerName,
                                         std::int64_t nowUnixMs, tls::Bytes32& serverProofOut);

    void audit(const std::string& jsonLine) const;

private:
    std::filesystem::path dir_;
    tls::Identity identity_;
    std::string companionId_;
    std::string fingerprint_;
};

// Message prefix of the PermissionDenied error ProjectionService::start() returns when the
// controller must confirm console impact first (wire: STATUS_CONFIRMATION_REQUIRED).
inline constexpr std::string_view kConfirmationRequired = "confirmation required";

// Hosts the endpoint's IVirtualDesktopProvider for enrolled controllers: ownership (a
// projection belongs to the controller that started it), lifecycle events, and the liveness
// flag that tears tunnels down when a projection stops. Thread-safe; provider calls are
// serialised (providers are not thread-safe and may block for seconds while an output starts).
class ProjectionService {
public:
    using NowFn = std::function<std::int64_t()>;
    enum class Lifecycle { Live = 1, Stopped = 2, Destroyed = 3, PermissionRequired = 4, Error = 5 };
    enum class EventKind { Started = 1, Stopped, Destroyed, TunnelOpened, TunnelClosed, PermissionRevoked, TransportFailed };

    struct Started {
        ProjectionId id;
        projection::DesktopProjectionMode negotiatedMode = projection::DesktopProjectionMode::Unsupported;
        projection::PixelSize actualSize;
        std::string oneTimePassword;  // SECRET: goes to the controller only; never logged
        bool changesPhysicalConsole = false;
    };
    struct StartArgs {
        ProjectionId id;  // nil: generated
        VirtualDesktopId source;
        projection::PixelSize canonicalSize;
        projection::DesktopProjectionMode requestedMode = projection::DesktopProjectionMode::Unsupported;
        bool confirmConsoleImpact = false;
        bool viewOnly = false;
    };
    struct Info {
        ProjectionId id;
        VirtualDesktopId source;
        Lifecycle state = Lifecycle::Stopped;
        std::string reason;
        projection::DesktopProjectionMode mode = projection::DesktopProjectionMode::Unsupported;
        projection::PixelSize size;
        std::uint32_t openTunnels = 0;
    };
    struct Event {
        std::uint64_t seq = 0;
        std::int64_t unixMs = 0;
        ProjectionId projection;
        EventKind kind = EventKind::Started;
        std::string reason;
    };
    struct Snapshot {
        std::vector<Info> projections;
        std::vector<Event> events;
        std::uint64_t lastSeq = 0;
    };
    // What a tunnel needs: the loopback port and a flag that turns false when it must close.
    struct TunnelGrant {
        std::uint16_t loopbackPort = 0;
        std::shared_ptr<std::atomic<bool>> live;
    };

    ProjectionService(std::shared_ptr<projection::IVirtualDesktopProvider> provider, std::string providerName, NowFn now);

    projection::ProjectionCapabilities capabilities() const;
    const std::string& providerName() const noexcept { return providerName_; }
    Result<std::vector<projection::VirtualDesktopDescriptor>> enumerate();
    // PermissionDenied + "confirmation" when the source changes the physical console and
    // confirmConsoleImpact is false. Never accepts a different mode than requested, nor a
    // transport that is not a loopback-only RFB service.
    Result<Started> start(const std::string& owner, const StartArgs&);
    // NotFound for projections the caller does not own (indistinguishable from unknown ids).
    Status stop(const std::string& owner, ProjectionId, bool destroyVirtualOutput);
    Result<TunnelGrant> openTunnel(const std::string& owner, ProjectionId);
    void tunnelClosed(ProjectionId, bool targetFailed);
    // Scope revoked / controller removed: detach (never destroy) everything it owns.
    void revokeOwner(const std::string& owner);
    Snapshot status(const std::string& owner, std::uint64_t afterSeq) const;

private:
    struct Entry {
        Info info;
        std::string owner;
        std::uint16_t port = 0;
        std::shared_ptr<std::atomic<bool>> live;
    };
    Entry* find(const std::string& owner, ProjectionId);
    void emit(const Entry&, EventKind, std::string reason);
    void detach(Entry&, Lifecycle, EventKind, const std::string& reason, bool destroy, Status* providerResult);

    std::shared_ptr<projection::IVirtualDesktopProvider> provider_;
    std::string providerName_;
    NowFn now_;
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    struct OwnedEvent { std::string owner; Event event; };
    std::deque<OwnedEvent> events_;
    std::uint64_t seq_ = 0;
};

class RelayServer {
public:
    using NowFn = std::function<std::int64_t()>;  // unix ms
    RelayServer(RelayConfig config, StateStore& store, NowFn now = {});
    ~RelayServer();
    // Replaces the platform default provider (tests; future platform adapters). Call before start().
    void setProjectionProvider(std::shared_ptr<projection::IVirtualDesktopProvider> provider, std::string name);
    Result<std::uint16_t> start();  // bound port (config.port may be 0 = ephemeral)
    void stop();

private:
    // A tunnel the request handler authorised and connected; serve() relays it after the reply.
    struct PendingTunnel {
        int targetFd = -1;
        std::string id, kind, fingerprint;
        int scope = 0;
        std::optional<ProjectionId> projection;
        std::shared_ptr<std::atomic<bool>> live;
    };
    void acceptLoop();
    void serve(int fd, std::string peerAddress);
    std::string handle(const std::string& requestBytes, tls::Connection& conn, const std::string& peerAddress,
                       PendingTunnel& tunnel);
    void runTunnel(tls::Connection& conn, PendingTunnel& tunnel, const std::string& peerAddress, bool relayable);

    RelayConfig config_;
    StateStore& store_;
    NowFn now_;
    std::shared_ptr<tls::Context> ctx_;
    int listenFd_ = -1;
    std::atomic<bool> stopping_{false};
    std::thread acceptThread_;
    std::mutex mutex_;
    std::condition_variable idle_;
    int active_ = 0;
    std::map<std::string, std::int64_t> seenNonces_;            // fp+nonce -> forget-after
    std::map<std::string, std::deque<std::int64_t>> wakeTimes_;  // per controller
    std::deque<std::int64_t> wakeTimesGlobal_;
    std::map<std::string, std::deque<std::int64_t>> projectionStartTimes_;  // per controller
    int tunnels_ = 0;
    std::unique_ptr<ProjectionService> projection_;
};

// The provider this platform offers for `config` (Linux: Xvnc dedicated virtual outputs when
// any are configured; Windows/macOS and unconfigured Linux: an honest Unsupported provider).
std::shared_ptr<projection::IVirtualDesktopProvider> makePlatformProjectionProvider(const RelayConfig& config,
                                                                                   std::string& nameOut);

}  // namespace rws::companion
