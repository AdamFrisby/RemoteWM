// Controller-side client for remotewm-companion (design §8.12, §18.3, §31). Qt-free.
//
// Threading: every Client call opens its own short-lived TLS 1.3 connection and BLOCKS (up to
// CompanionAddress::timeout; startProjection()/stopProjection() up to max(timeout, 20 s) because
// the endpoint may have to start a virtual output). Run calls off the core event loop
// (remotewm::network::AsyncRunner or any worker thread). A Client holds no connection and no mutable
// state after enrol(), so one instance may be used from several threads concurrently (do not
// call enrol() concurrently with other calls). The only asynchronous piece is Tunnel: it owns
// one background thread and reports its end through TunnelOptions::onClosed on that thread.
//
// Trust model: both sides hold a self-signed Ed25519 certificate. enrol() pins the
// companion's certificate fingerprint (verified through a one-time enrolment code bound
// to the TLS channel); wake()/health() fail closed with IdentityMismatch if it changes.
#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"
#include "remotewm/projection/types.h"
#include "remotewm/wol/mac.h"

namespace remotewm::companion_client {

inline constexpr std::uint16_t kDefaultPort = 47810;

struct Identity {
    std::string certificatePem;  // public
    std::string privateKeyPem;   // SECRET: store in the vault, never log
};
// Creates the controller's per-device identity (self-signed Ed25519 certificate).
Result<Identity> generateIdentity(std::string_view controllerName);
// Lowercase hex SHA-256 of the DER certificate.
Result<std::string> certificateFingerprint(std::string_view certificatePem);

struct CompanionAddress {
    std::string host;
    std::uint16_t port = kDefaultPort;
    std::chrono::milliseconds timeout{5000};
};

enum class Scope {  // design §31.3; numeric values match companion.proto
    HealthRead = 1,
    RelayWake = 2,
    NotificationRead = 3,
    AudioCapture = 4,
    FileTransfer = 5,
    PowerActions = 6,
    ProcessJob = 7,
    SessionState = 8,
    VirtualDesktopEnumerate = 9,
    VirtualDesktopProject = 10,
    VirtualOutputManage = 11,
    SeamlessWindows = 12,  // tunnel to the endpoint's remotewm-seamless-agent
    Stream = 13,           // RemoteWM native low-latency stream of the desktop (ADR 0013)
    Unlock = 14,           // the secure desktop (lock / logon screen, UAC) through the stream (ADR 0014)
    Logon = 15,            // one-shot sign-in with a saved credential (ADR 0014 phase 2)
};
const char* toString(Scope) noexcept;  // "health", "relay.wake", "vdesktop.project", "seamless", ...
std::optional<Scope> scopeFromString(std::string_view) noexcept;

struct EnrolResult {
    std::string companionFingerprint;  // persist: this is the pin
    std::string companionId;
    std::string companionName;
    std::vector<Scope> grantedScopes;
};

struct HealthInfo {
    std::string companionId;
    std::string version;
    std::int64_t unixTimeMs = 0;  // companion clock, for skew diagnosis
    std::vector<Scope> grantedScopes;
    std::vector<Scope> implementedScopes;
};

// Packet EMISSION by the relay. Never evidence that the endpoint woke (WOL-002):
// follow up with remotewm::network probes.
struct WakeEmission {
    std::uint32_t packetsSent = 0;
    std::uint32_t packetsFailed = 0;
    std::uint32_t targets = 0;
};

struct WakeOptions {
    std::string endpointId;                             // optional, audit metadata on the relay
    std::chrono::milliseconds validity{15'000};         // request expiry
    std::optional<std::array<std::uint8_t, 16>> nonce;  // default: fresh random (override only in tests)
    std::optional<std::int64_t> issuedAtUnixMs;         // default: system clock
};

// ---- Virtual desktop projection (design §5.15, §8.13; types from remotewm::projection) ----

// The companion's provider capabilities plus what THIS controller was granted. Without
// Scope::VirtualDesktopEnumerate only the three permission fields are meaningful
// (PermissionState::Required) and `capabilities.unsupportedReason` says so.
struct ProjectionCapabilityReport {
    projection::ProjectionCapabilities capabilities;  // transport is CompanionTunnelledRfb when supported
    std::string provider;                             // e.g. "xvnc-virtual-output"
    projection::PermissionState enumeratePermission = projection::PermissionState::Unknown;
    projection::PermissionState projectPermission = projection::PermissionState::Unknown;
    projection::PermissionState managePermission = projection::PermissionState::Unknown;
};

struct StartProjectionRequest {
    ProjectionId projection;  // nil: the companion picks one. Re-using an id re-attaches (new password).
    VirtualDesktopId source;  // VirtualDesktopDescriptor::id from the latest listDesktops()
    projection::PixelSize canonicalSize{1920, 1080};
    // Unsupported == "the descriptor's mode". Any other value must equal it: never downgraded.
    projection::DesktopProjectionMode requestedMode = projection::DesktopProjectionMode::Unsupported;
    bool confirmConsoleImpact = false;  // REQUIRED for sources that change the physical console (VDESK-006)
    bool viewOnly = false;
};

// Overwrites its bytes on destruction. Never log it; hand data()/view() to the VNC worker's
// one-shot credential delivery only.
class SensitiveBytes {
public:
    SensitiveBytes() = default;
    explicit SensitiveBytes(std::string bytes) noexcept : bytes_(std::move(bytes)) {}
    SensitiveBytes(SensitiveBytes&& o) noexcept : bytes_(std::move(o.bytes_)) { o.wipe(); }
    SensitiveBytes& operator=(SensitiveBytes&& o) noexcept;
    SensitiveBytes(const SensitiveBytes&) = delete;
    SensitiveBytes& operator=(const SensitiveBytes&) = delete;
    ~SensitiveBytes() { wipe(); }
    std::string_view view() const noexcept { return bytes_; }
    std::size_t size() const noexcept { return bytes_.size(); }
    bool empty() const noexcept { return bytes_.empty(); }
    void wipe() noexcept;

private:
    std::string bytes_;
};

struct StartedProjection {
    ProjectionId projection;
    projection::DesktopProjectionMode negotiatedMode = projection::DesktopProjectionMode::Unsupported;
    projection::PixelSize size;
    SensitiveBytes rfbPassword;  // one-time VncAuth password of the tunnelled RFB service
    bool changesPhysicalConsole = false;
};

struct StopProjectionOptions {
    // false: close the projection transport only; the output and its applications keep running
    // (§5.15 step 10). true: also destroy the virtual output (needs Scope::VirtualOutputManage).
    bool destroyVirtualOutput = false;
};

enum class ProjectionLifecycle { Unknown = 0, Live = 1, Stopped = 2, Destroyed = 3, PermissionRequired = 4, Error = 5 };
enum class ProjectionEventKind {
    Unknown = 0,
    Started = 1,
    Stopped = 2,
    Destroyed = 3,
    TunnelOpened = 4,
    TunnelClosed = 5,
    PermissionRevoked = 6,
    TransportFailed = 7,
};
const char* toString(ProjectionLifecycle) noexcept;
const char* toString(ProjectionEventKind) noexcept;

struct ProjectionInfo {
    ProjectionId projection;
    VirtualDesktopId source;
    ProjectionLifecycle state = ProjectionLifecycle::Unknown;
    std::string reason;
    projection::DesktopProjectionMode mode = projection::DesktopProjectionMode::Unsupported;
    projection::PixelSize size;
    std::uint32_t openTunnels = 0;
};
struct ProjectionEvent {
    std::uint64_t seq = 0;
    std::int64_t unixMs = 0;  // companion clock
    ProjectionId projection;
    ProjectionEventKind kind = ProjectionEventKind::Unknown;
    std::string reason;
};
struct ProjectionStatus {
    std::vector<ProjectionInfo> projections;  // this controller's projections only
    std::vector<ProjectionEvent> events;      // seq > afterSeq, oldest first (the companion keeps the last 256)
    std::uint64_t lastSeq = 0;                // pass as afterSeq next time
};

// ---- RemoteWM native stream (ADR 0013) ----

struct StartStreamRequest {
    SessionId sessionId;       // controller-chosen, never nil: the exporter context of the session secret
    std::string codec;         // "" = the endpoint's choice
    std::uint32_t maxFps = 0;  // 0 = the endpoint's default
};

struct StartedStream {
    std::uint16_t udpPort = 0;  // on the companion's address
    std::uint32_t width = 0, height = 0;
    std::string codec, capture;
    // 32 bytes: TLS-Exporter("EXPORTER-remotewm-stream-v1", context = session id) of the pinned mTLS connection that
    // armed the session. Hand it to remotewm-stream-worker over the one-shot credential descriptor only.
    SensitiveBytes sessionSecret;
};

// ---- Authenticated stream tunnel ----

// What a tunnel may reach: only something the companion owns. There is no host/port target.
struct TunnelTarget {
    enum class Kind { ProjectionRfb, SeamlessAgent } kind = Kind::ProjectionRfb;
    ProjectionId projection;  // ProjectionRfb only
    static TunnelTarget projectionRfb(ProjectionId id) { return {Kind::ProjectionRfb, id}; }
    static TunnelTarget seamlessAgent() { return {Kind::SeamlessAgent, {}}; }
};

struct TunnelClosed {
    enum class Reason {
        LocalClosed,    // the local client (worker / AgentClient) disconnected
        RemoteClosed,   // companion closed: projection stopped, scope revoked, target exited, companion down
        AcceptTimeout,  // nobody connected to the local port in time
        Cancelled,      // Tunnel::close() / destructor
        Error,          // transport failure
    } reason = Reason::Error;
    std::uint64_t bytesToCompanion = 0, bytesFromCompanion = 0;
};
const char* toString(TunnelClosed::Reason) noexcept;

struct TunnelOptions {
    // How long the local listener waits for its single client before the tunnel is abandoned.
    std::chrono::milliseconds acceptTimeout{30'000};
    // Invoked exactly once, on the tunnel's own thread, when the tunnel has ended for any reason.
    // Must not destroy the Tunnel from inside the callback.
    std::function<void(const TunnelClosed&)> onClosed;
};

// One authenticated byte stream to the companion, exposed locally as 127.0.0.1:localPort().
// The listener accepts exactly ONE connection and is then closed; when either end goes away the
// whole tunnel ends (open a new one to reconnect). Destroying the object closes it and joins.
class Tunnel {
public:
    ~Tunnel();
    Tunnel(const Tunnel&) = delete;
    Tunnel& operator=(const Tunnel&) = delete;
    std::uint16_t localPort() const noexcept;      // connect the unmodified VNC worker / seamless::AgentClient here
    bool isOpen() const noexcept;                  // false once the tunnel has ended
    void close();                                  // idempotent; blocks until the tunnel thread has finished
    const std::string& tunnelId() const noexcept;  // companion audit correlation id

private:
    friend class Client;
    struct Impl;
    explicit Tunnel(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

class Client {
public:
    // `pinnedCompanionFingerprint` is empty before enrolment.
    Client(CompanionAddress address, Identity identity, std::string pinnedCompanionFingerprint = {});

    // Errors: Unauthenticated (wrong/expired/used code, or companion failed to prove the code
    // => possible MITM), Unavailable/Timeout (network). On success the pin is stored in this
    // Client and returned for persistence.
    Result<EnrolResult> enrol(std::string_view enrolmentCode, std::string_view controllerName);

    // Errors: IdentityMismatch (pin changed), Unauthenticated (not enrolled), PermissionDenied
    // (scope not granted, MAC not allow-listed, or replayed nonce), InvalidArgument (stale/expired
    // timestamp or bad MAC), ResourceExhausted (rate limited), IoError (relay could not emit).
    Result<WakeEmission> wake(const wol::MacAddress& mac, const WakeOptions& options = {});
    Result<HealthInfo> health();
    // Asks for an operation in `scope` that has no dedicated call; an honest companion answers
    // Unsupported for everything it does not implement.
    Status requestScope(Scope scope);

    // --- Projection. Errors common to all: IdentityMismatch, Unauthenticated, Unavailable/Timeout,
    // PermissionDenied (scope not granted at enrolment: treat as ProjectionState::PermissionRequired;
    // isPermissionRequired(error) tells it apart), Unsupported (no provider on that endpoint; the
    // message carries the honest reason).
    // Needs only enrolment. Never fails for a missing scope: reports PermissionState::Required instead.
    Result<ProjectionCapabilityReport> projectionCapabilities();
    // Scope VirtualDesktopEnumerate. Descriptor::endpoint is nil (the controller assigns its own EndpointId).
    Result<std::vector<projection::VirtualDesktopDescriptor>> listDesktops();
    // Scope VirtualDesktopProject. Also: NotFound (unknown source), AlreadyExists (source already
    // projected), InvalidArgument (size), ResourceExhausted (rate limit), PermissionDenied with
    // isConfirmationRequired(error) when confirmConsoleImpact is needed.
    Result<StartedProjection> startProjection(const StartProjectionRequest& request);
    // Scope VirtualDesktopProject (+ VirtualOutputManage to destroy). Idempotent; NotFound for a
    // projection this controller does not own. Open tunnels of the projection are closed.
    Status stopProjection(ProjectionId projection, const StopProjectionOptions& options = {});
    // Scope VirtualDesktopProject. Poll-based lifecycle feed (there is no server push).
    Result<ProjectionStatus> projectionStatus(std::uint64_t afterSeq = 0);

    // --- Native stream (scope Stream). Arms one sender session on the endpoint and returns its UDP port and the
    // session secret derived from this call's TLS connection. Errors: PermissionDenied (scope not granted),
    // Unsupported (the endpoint offers no stream), Unavailable (no display / capture failed / session limit),
    // plus the common connection errors.
    Result<StartedStream> startStream(const StartStreamRequest& request);

    // --- Tunnel. Blocks until the companion has authorised the target and connected to it, then
    // returns a local single-accept loopback listener (see Tunnel). Scopes: VirtualDesktopProject
    // for a projection, SeamlessWindows for the agent. Errors: PermissionDenied, NotFound (not
    // this controller's projection), Unavailable (projection not live / agent not running),
    // Unsupported (no seamless agent configured), ResourceExhausted (tunnel limit).
    Result<std::unique_ptr<Tunnel>> openTunnel(const TunnelTarget& target, TunnelOptions options = {});

    const CompanionAddress& address() const noexcept { return address_; }

    const std::string& pinnedCompanionFingerprint() const noexcept { return pin_; }

private:
    CompanionAddress address_;
    Identity identity_;
    std::string pin_;
};

// True for the PermissionDenied a companion returns when the needed scope was not granted at
// enrolment (maps to ProjectionState::PermissionRequired) / when console-impact confirmation is missing.
bool isPermissionRequired(const Error&) noexcept;
bool isConfirmationRequired(const Error&) noexcept;

// ---- Enrolment data for remotewm-core ----

struct CompanionRecord {
    std::string companionId;  // stable key (UUID chosen by the companion)
    std::string name;
    CompanionAddress address;
    std::string fingerprint;  // pinned certificate SHA-256
    std::vector<Scope> grantedScopes;
    std::int64_t enrolledAtUnixMs = 0;
    bool has(Scope s) const noexcept;
};

// Persistent controller identity + enrolled companions under a caller-given directory:
//   <dir>/            0700
//   controller_key.pem   0600  SECRET private key (never logged, never leaves this file)
//   controller_cert.pem  0600  self-signed certificate (public)
//   companions.json      0600  address, pinned fingerprint, granted scopes per companion
// Writes are atomic (tmp + rename) and serialised across processes with flock; a corrupt or
// group/world-accessible key file is an error (fail closed), never silently regenerated.
// All calls block on file I/O (and enrolAndStore on the network); thread-safe.
class CompanionStore {
public:
    explicit CompanionStore(std::filesystem::path dir);
    // Creates the directory and, on first use, the controller identity named `controllerName`.
    Status open(std::string_view controllerName);

    const Identity& identity() const noexcept { return identity_; }  // valid after open()
    const std::string& controllerFingerprint() const noexcept { return fingerprint_; }
    const std::string& controllerName() const noexcept { return name_; }
    const std::filesystem::path& dir() const noexcept { return dir_; }

    // Enrols with the companion at `address` using its one-time code and persists the pin and
    // granted scopes (replacing an earlier record of the same companion). Errors as Client::enrol.
    Result<CompanionRecord> enrolAndStore(std::string_view enrolmentCode, const CompanionAddress& address);
    Result<std::vector<CompanionRecord>> companions() const;
    // By companion id, or (when unambiguous) by name or "host" / "host:port". NotFound otherwise.
    Result<CompanionRecord> find(std::string_view idNameOrAddress) const;
    Status remove(std::string_view companionId);  // forgets the pin; does not revoke on the companion
    // A pinned Client for a stored companion (same lookup as find()).
    Result<Client> clientFor(std::string_view idNameOrAddress) const;

private:
    std::filesystem::path dir_;
    Identity identity_;
    std::string fingerprint_, name_;
};

}  // namespace remotewm::companion_client
