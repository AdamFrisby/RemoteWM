#include "remotewm/companion_client/client.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

#include "companion.pb.h"
#include "remotewm/base/net.h"
#include "remotewm/base/platform.h"
#include "remotewm/base/posix.h"
#include "tls.h"

namespace remotewm::companion_client {
namespace pb = remotewm::companion::v1;
namespace tls = remotewm::companion::tls;

namespace {

std::unexpected<Error> fromWire(const pb::Response& r) {
    ErrorCode code = ErrorCode::Internal;
    switch (r.status()) {
        case pb::STATUS_UNAUTHENTICATED:
            code = ErrorCode::Unauthenticated;
            break;
        case pb::STATUS_PERMISSION_DENIED:
        case pb::STATUS_MAC_NOT_ALLOWED:
        case pb::STATUS_REPLAYED:
            code = ErrorCode::PermissionDenied;
            break;
        case pb::STATUS_UNSUPPORTED:
            code = ErrorCode::Unsupported;
            break;
        case pb::STATUS_INVALID_ARGUMENT:
        case pb::STATUS_EXPIRED:
            code = ErrorCode::InvalidArgument;
            break;
        case pb::STATUS_RATE_LIMITED:
            code = ErrorCode::ResourceExhausted;
            break;
        case pb::STATUS_EMISSION_FAILED:
            code = ErrorCode::IoError;
            break;
        case pb::STATUS_NOT_FOUND:
            code = ErrorCode::NotFound;
            break;
        case pb::STATUS_ALREADY_EXISTS:
            code = ErrorCode::AlreadyExists;
            break;
        case pb::STATUS_UNAVAILABLE:
            code = ErrorCode::Unavailable;
            break;
        case pb::STATUS_CONFIRMATION_REQUIRED:
            code = ErrorCode::PermissionDenied;
            break;
        default:
            break;
    }
    std::string msg = pb::StatusCode_Name(r.status());
    if (!r.message().empty())
        msg += ": " + r.message().substr(0, 256);
    return fail(code, std::move(msg));
}

std::vector<Scope> scopes(const google::protobuf::RepeatedField<int>& in) {
    std::vector<Scope> out;
    for (int i = 0; i < in.size() && i < 32; ++i)
        if (in.Get(i) >= 1 && in.Get(i) <= 15)
            out.push_back(static_cast<Scope>(in.Get(i)));
    return out;
}

Result<std::unique_ptr<tls::Connection>> open(const CompanionAddress& a, const Identity& id) {
    if (a.host.empty() || a.port == 0)
        return fail(ErrorCode::InvalidArgument, "companion address is not configured");
    auto ctx = tls::Context::create(tls::Identity{id.certificatePem, id.privateKeyPem}, false);
    if (!ctx)
        return std::unexpected(ctx.error());
    return tls::Connection::connect(**ctx, a.host, a.port, a.timeout);
}

Result<pb::Response> roundTrip(tls::Connection& c, const pb::Request& req) {
    std::string bytes;
    if (!req.SerializeToString(&bytes))
        return fail(ErrorCode::Internal, "request encoding failed");
    if (auto s = tls::writeFrame(c, bytes); !s)
        return std::unexpected(s.error());
    auto frame = tls::readFrame(c);
    if (!frame)
        return std::unexpected(frame.error());
    pb::Response resp;
    if (!resp.ParseFromString(*frame))
        return fail(ErrorCode::ProtocolError, "malformed companion response");
    return resp;
}

}  // namespace

const char* toString(Scope s) noexcept {
    switch (s) {
        case Scope::HealthRead:
            return "health";
        case Scope::RelayWake:
            return "relay.wake";
        case Scope::NotificationRead:
            return "notification.read";
        case Scope::AudioCapture:
            return "audio.capture";
        case Scope::FileTransfer:
            return "file.transfer";
        case Scope::PowerActions:
            return "power";
        case Scope::ProcessJob:
            return "process.job";
        case Scope::SessionState:
            return "session.state";
        case Scope::VirtualDesktopEnumerate:
            return "vdesktop.enumerate";
        case Scope::VirtualDesktopProject:
            return "vdesktop.project";
        case Scope::VirtualOutputManage:
            return "voutput.manage";
        case Scope::SeamlessWindows:
            return "seamless";
        case Scope::Stream:
            return "stream";
        case Scope::Unlock:
            return "unlock";
        case Scope::Logon:
            return "logon";
    }
    return "unknown";
}

std::optional<Scope> scopeFromString(std::string_view name) noexcept {
    for (int i = 1; i <= 15; ++i)
        if (name == toString(static_cast<Scope>(i)))
            return static_cast<Scope>(i);
    return std::nullopt;
}

bool isPermissionRequired(const Error& e) noexcept {
    return e.code == ErrorCode::PermissionDenied &&
           e.message.starts_with("STATUS_PERMISSION_DENIED: permission required");
}
bool isConfirmationRequired(const Error& e) noexcept {
    return e.code == ErrorCode::PermissionDenied && e.message.starts_with("STATUS_CONFIRMATION_REQUIRED");
}

SensitiveBytes& SensitiveBytes::operator=(SensitiveBytes&& o) noexcept {
    if (this != &o) {
        wipe();
        bytes_ = std::move(o.bytes_);
        o.wipe();
    }
    return *this;
}
void SensitiveBytes::wipe() noexcept {
    if (!bytes_.empty())
        remotewm::platform::secureZero(bytes_.data(), bytes_.size());
    bytes_.clear();
}

const char* toString(ProjectionLifecycle s) noexcept {
    switch (s) {
        case ProjectionLifecycle::Live:
            return "Live";
        case ProjectionLifecycle::Stopped:
            return "Stopped";
        case ProjectionLifecycle::Destroyed:
            return "Destroyed";
        case ProjectionLifecycle::PermissionRequired:
            return "PermissionRequired";
        case ProjectionLifecycle::Error:
            return "Error";
        case ProjectionLifecycle::Unknown:
            break;
    }
    return "Unknown";
}
const char* toString(ProjectionEventKind k) noexcept {
    switch (k) {
        case ProjectionEventKind::Started:
            return "Started";
        case ProjectionEventKind::Stopped:
            return "Stopped";
        case ProjectionEventKind::Destroyed:
            return "Destroyed";
        case ProjectionEventKind::TunnelOpened:
            return "TunnelOpened";
        case ProjectionEventKind::TunnelClosed:
            return "TunnelClosed";
        case ProjectionEventKind::PermissionRevoked:
            return "PermissionRevoked";
        case ProjectionEventKind::TransportFailed:
            return "TransportFailed";
        case ProjectionEventKind::Unknown:
            break;
    }
    return "Unknown";
}
const char* toString(TunnelClosed::Reason r) noexcept {
    switch (r) {
        case TunnelClosed::Reason::LocalClosed:
            return "LocalClosed";
        case TunnelClosed::Reason::RemoteClosed:
            return "RemoteClosed";
        case TunnelClosed::Reason::AcceptTimeout:
            return "AcceptTimeout";
        case TunnelClosed::Reason::Cancelled:
            return "Cancelled";
        case TunnelClosed::Reason::Error:
            break;
    }
    return "Error";
}

Result<Identity> generateIdentity(std::string_view controllerName) {
    auto id = tls::generateIdentity(controllerName);
    if (!id)
        return std::unexpected(id.error());
    return Identity{std::move(id->certificatePem), std::move(id->privateKeyPem)};
}

Result<std::string> certificateFingerprint(std::string_view pem) {
    return tls::fingerprintOfPem(pem);
}

Client::Client(CompanionAddress address, Identity identity, std::string pin)
    : address_(std::move(address)), identity_(std::move(identity)), pin_(std::move(pin)) {}

Result<EnrolResult> Client::enrol(std::string_view code, std::string_view controllerName) {
    if (tls::normaliseEnrolCode(code).size() < 16)
        return fail(ErrorCode::InvalidArgument, "enrolment code is too short");
    if (controllerName.empty() || controllerName.size() > 64)
        return fail(ErrorCode::InvalidArgument, "controller name must be 1..64 chars");
    auto conn = open(address_, identity_);
    if (!conn)
        return std::unexpected(conn.error());
    auto exporter = (*conn)->exportKeyingMaterial(tls::kEnrolExporterLabel);
    if (!exporter)
        return std::unexpected(exporter.error());
    const auto key = tls::enrolKeyFromCode(code);
    const auto proof = tls::enrolProof(key, "client", *exporter);

    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_enrol()->set_controller_name(std::string(controllerName));
    req.mutable_enrol()->set_proof(proof.data(), proof.size());
    auto resp = roundTrip(**conn, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK)
        return fromWire(*resp);
    if (!resp->has_enrol())
        return fail(ErrorCode::ProtocolError, "missing enrolment response");
    // The companion must prove knowledge of the code on this very TLS channel; otherwise we
    // may be talking to a man in the middle and must not pin its certificate.
    const auto want = tls::enrolProof(key, "server", *exporter);
    const auto& got = resp->enrol().proof();
    if (!tls::constantTimeEqual(want, {reinterpret_cast<const std::uint8_t*>(got.data()), got.size()}))
        return fail(ErrorCode::Unauthenticated, "companion failed to prove the enrolment code; identity not pinned");
    pin_ = (*conn)->peerFingerprint();
    EnrolResult out;
    out.companionFingerprint = pin_;
    out.companionId = resp->enrol().companion_id().substr(0, 64);
    out.companionName = resp->enrol().companion_name().substr(0, 64);
    out.grantedScopes = scopes(resp->enrol().granted_scopes());
    return out;
}

namespace {
Result<std::unique_ptr<tls::Connection>> openPinned(const CompanionAddress& a, const Identity& id,
                                                    const std::string& pin) {
    if (pin.empty())
        return fail(ErrorCode::Unauthenticated, "companion is not enrolled (no pinned identity)");
    auto conn = open(a, id);
    if (!conn)
        return conn;
    if ((*conn)->peerFingerprint() != pin)
        return fail(ErrorCode::IdentityMismatch, "companion certificate does not match the pinned identity");
    return conn;
}
}  // namespace

Result<WakeEmission> Client::wake(const wol::MacAddress& mac, const WakeOptions& options) {
    if (auto s = mac.validateWakeTarget(); !s)
        return std::unexpected(s.error());
    using namespace std::chrono;
    if (options.validity < 1s || options.validity > 60s)
        return fail(ErrorCode::InvalidArgument, "wake validity out of range");
    std::array<std::uint8_t, 16> nonce{};
    if (options.nonce)
        nonce = *options.nonce;
    else if (auto s = tls::randomBytes(nonce); !s)
        return std::unexpected(s.error());
    const std::int64_t issued = options.issuedAtUnixMs
                                    ? *options.issuedAtUnixMs
                                    : duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    auto conn = openPinned(address_, identity_, pin_);
    if (!conn)
        return std::unexpected(conn.error());
    pb::Request req;
    req.set_protocol_version(1);
    auto* w = req.mutable_wake();
    w->set_mac(mac.bytes.data(), mac.bytes.size());
    w->set_endpoint_id(options.endpointId.substr(0, 64));
    w->set_nonce(nonce.data(), nonce.size());
    w->set_issued_at_unix_ms(issued);
    w->set_expires_at_unix_ms(issued + options.validity.count());
    auto resp = roundTrip(**conn, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK)
        return fromWire(*resp);
    if (!resp->has_wake())
        return fail(ErrorCode::ProtocolError, "missing wake response");
    return WakeEmission{resp->wake().packets_sent(), resp->wake().packets_failed(), resp->wake().targets()};
}

Result<HealthInfo> Client::health() {
    auto conn = openPinned(address_, identity_, pin_);
    if (!conn)
        return std::unexpected(conn.error());
    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_health();
    auto resp = roundTrip(**conn, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK)
        return fromWire(*resp);
    if (!resp->has_health())
        return fail(ErrorCode::ProtocolError, "missing health response");
    HealthInfo h;
    h.companionId = resp->health().companion_id().substr(0, 64);
    h.version = resp->health().version().substr(0, 64);
    h.unixTimeMs = resp->health().unix_time_ms();
    h.grantedScopes = scopes(resp->health().granted_scopes());
    h.implementedScopes = scopes(resp->health().implemented_scopes());
    return h;
}

Result<StartedStream> Client::startStream(const StartStreamRequest& request) {
    if (request.sessionId.isNil())
        return fail(ErrorCode::InvalidArgument, "stream session id must not be nil");
    auto conn = openPinned(address_, identity_, pin_);
    if (!conn)
        return std::unexpected(conn.error());
    // The sender may have to start a capture process: allow it more than one ordinary round trip.
    (*conn)->setIoTimeout(std::max(address_.timeout, std::chrono::milliseconds(10'000)));
    const std::string sid = request.sessionId.value.toBytes();
    pb::Request req;
    req.set_protocol_version(1);
    auto* r = req.mutable_start_stream();
    r->set_session_id(sid);
    r->set_codec(request.codec.substr(0, 32));
    r->set_max_fps(request.maxFps);
    auto resp = roundTrip(**conn, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK)
        return fromWire(*resp);
    if (!resp->has_start_stream())
        return fail(ErrorCode::ProtocolError, "missing stream response");
    const auto& ss = resp->start_stream();
    if (ss.udp_port() == 0 || ss.udp_port() > 65535)
        return fail(ErrorCode::ProtocolError, "stream port out of range");
    if (!ss.transport().empty() && ss.transport() != "udp")
        return fail(ErrorCode::Unsupported, "stream transport not supported: " + ss.transport().substr(0, 16));
    // The session secret never travels: it is this very TLS connection's exporter (both ends compute it).
    auto key = (*conn)->exportKeyingMaterial(tls::kStreamExporterLabel, sid);
    if (!key)
        return std::unexpected(key.error());
    StartedStream out;
    out.udpPort = static_cast<std::uint16_t>(ss.udp_port());
    out.width = ss.width();
    out.height = ss.height();
    out.codec = ss.codec().substr(0, 32);
    out.capture = ss.capture().substr(0, 64);
    out.sessionSecret = SensitiveBytes(std::string(reinterpret_cast<const char*>(key->data()), key->size()));
    remotewm::platform::secureZero(key->data(), key->size());
    return out;
}

Status Client::requestScope(Scope scope) {
    auto conn = openPinned(address_, identity_, pin_);
    if (!conn)
        return std::unexpected(conn.error());
    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_scoped()->set_scope(static_cast<pb::Scope>(scope));
    auto resp = roundTrip(**conn, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK)
        return fromWire(*resp);
    return {};
}

// ---------------------------------------------------------------------------------------------
// Projection

namespace {
namespace pj = remotewm::projection;

// Everything from the wire is clamped to the enum's range: a hostile companion cannot inject
// out-of-range values into controller state.
pj::DesktopProjectionMode modeFromWire(int m) {
    return m >= 1 && m <= 3 ? static_cast<pj::DesktopProjectionMode>(m) : pj::DesktopProjectionMode::Unsupported;
}
pj::PermissionState permissionFromWire(int p) {
    return p >= 0 && p <= 3 ? static_cast<pj::PermissionState>(p) : pj::PermissionState::Unknown;
}
pj::IdentityStability stabilityFromWire(std::uint32_t v) {
    return v <= 3 ? static_cast<pj::IdentityStability>(v) : pj::IdentityStability::None;
}
pj::PixelSize sizeFromWire(const pb::Size& s) {
    return {std::min(s.width(), pj::kMaxProjectionDimension), std::min(s.height(), pj::kMaxProjectionDimension)};
}

// One request/response on a fresh pinned connection.
Result<pb::Response> call(const CompanionAddress& a, const Identity& id, const std::string& pin, const pb::Request& req,
                          std::chrono::milliseconds minTimeout = {}) {
    auto conn = openPinned(a, id, pin);
    if (!conn)
        return std::unexpected(conn.error());
    if (minTimeout > a.timeout)
        (*conn)->setIoTimeout(minTimeout);
    auto resp = roundTrip(**conn, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK)
        return fromWire(*resp);
    return resp;
}
}  // namespace

Result<ProjectionCapabilityReport> Client::projectionCapabilities() {
    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_projection_capabilities();
    auto resp = call(address_, identity_, pin_, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (!resp->has_projection_capabilities())
        return fail(ErrorCode::ProtocolError, "missing capabilities response");
    const auto& m = resp->projection_capabilities();
    ProjectionCapabilityReport out;
    auto& c = out.capabilities;
    c.bestMode = modeFromWire(m.best_mode());
    c.unsupportedReason = m.unsupported_reason().substr(0, 512);
    c.canEnumerate = m.can_enumerate();
    c.canCreate = m.can_create();
    c.canDelete = m.can_delete();
    c.canRename = m.can_rename();
    c.identityQuality = stabilityFromWire(m.identity_quality());
    c.simultaneousProjectionLimit = std::min<std::uint32_t>(m.simultaneous_projection_limit(), 64);
    c.inputIsolation = m.input_isolation();
    c.changesPhysicalConsole = m.changes_physical_console();
    for (int i = 0; i < m.supported_sizes_size() && i < 64; ++i)
        c.supportedSizes.push_back(sizeFromWire(m.supported_sizes(i)));
    for (int i = 0; i < m.supported_scales_size() && i < 16; ++i)
        c.supportedScales.push_back(m.supported_scales(i));
    c.capturePermission = permissionFromWire(m.capture_permission());
    c.controlPermission = permissionFromWire(m.control_permission());
    c.survivesEndpointLock = m.survives_endpoint_lock();
    c.survivesReorder = m.survives_reorder();
    c.survivesReconnect = m.survives_reconnect();
    c.survivesLogout = m.survives_logout();
    c.survivesReboot = m.survives_reboot();
    // Whatever the endpoint uses internally, the controller only ever reaches it through the tunnel.
    c.transport = c.bestMode == pj::DesktopProjectionMode::Unsupported
                      ? pj::ProjectionTransportKind::None
                      : pj::ProjectionTransportKind::CompanionTunnelledRfb;
    out.provider = m.provider().substr(0, 64);
    out.enumeratePermission = permissionFromWire(m.enumerate_permission());
    out.projectPermission = permissionFromWire(m.project_permission());
    out.managePermission = permissionFromWire(m.manage_permission());
    return out;
}

Result<std::vector<pj::VirtualDesktopDescriptor>> Client::listDesktops() {
    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_list_desktops();
    auto resp = call(address_, identity_, pin_, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (!resp->has_list_desktops())
        return fail(ErrorCode::ProtocolError, "missing desktop list");
    std::vector<pj::VirtualDesktopDescriptor> out;
    for (int i = 0; i < resp->list_desktops().desktops_size() && i < 64; ++i) {
        const auto& m = resp->list_desktops().desktops(i);
        auto id = VirtualDesktopId::parse(m.id());
        if (!id || id->isNil())
            return fail(ErrorCode::ProtocolError, "desktop descriptor without a valid id");
        pj::VirtualDesktopDescriptor d;
        d.id = *id;
        d.providerStableId = m.provider_stable_id().substr(0, 256);
        d.companionMarker = m.companion_marker().substr(0, 256);
        d.displayName = m.display_name().substr(0, 256);
        d.provider = m.provider().substr(0, 64);
        d.providerType =
            m.provider_type() <= 4 ? static_cast<pj::ProviderType>(m.provider_type()) : pj::ProviderType::Other;
        d.ordinalHint = m.ordinal_hint();
        d.mode = modeFromWire(m.mode());
        if (m.active_known())
            d.active = m.active();
        d.changesPhysicalConsole = m.changes_physical_console();
        d.supportsMultipleProjections = m.supports_multiple_projections();
        d.permission = permissionFromWire(m.permission());
        d.identityStability = stabilityFromWire(m.identity_stability());
        d.stableAcrossReboot = m.stable_across_reboot();
        d.graphicalSession = m.graphical_session().substr(0, 256);
        d.lastObserved = std::chrono::system_clock::time_point(std::chrono::milliseconds(m.last_observed_unix_ms()));
        out.push_back(std::move(d));
    }
    return out;
}

Result<StartedProjection> Client::startProjection(const StartProjectionRequest& request) {
    if (request.source.isNil())
        return fail(ErrorCode::InvalidArgument, "projection source is not set");
    if (!pj::isValidCanonicalSize(request.canonicalSize))
        return fail(ErrorCode::InvalidArgument, "invalid canonical size");
    pb::Request req;
    req.set_protocol_version(1);
    auto* m = req.mutable_start_projection();
    if (!request.projection.isNil())
        m->set_projection_id(request.projection.toString());
    m->set_source_id(request.source.toString());
    m->mutable_canonical_size()->set_width(request.canonicalSize.width);
    m->mutable_canonical_size()->set_height(request.canonicalSize.height);
    m->set_requested_mode(static_cast<pb::ProjectionMode>(request.requestedMode));
    m->set_confirm_console_impact(request.confirmConsoleImpact);
    m->set_view_only(request.viewOnly);
    auto resp = call(address_, identity_, pin_, req, std::chrono::seconds(20));
    if (!resp)
        return std::unexpected(resp.error());
    if (!resp->has_start_projection())
        return fail(ErrorCode::ProtocolError, "missing start response");
    auto* r = resp->mutable_start_projection();
    auto id = ProjectionId::parse(r->projection_id());
    StartedProjection out;
    out.rfbPassword = SensitiveBytes(std::move(*r->mutable_rfb_password()));
    if (!id || id->isNil() || (!request.projection.isNil() && *id != request.projection) || out.rfbPassword.size() > 64)
        return fail(ErrorCode::ProtocolError, "malformed start response");
    out.projection = *id;
    out.negotiatedMode = modeFromWire(r->negotiated_mode());
    out.size = sizeFromWire(r->actual_size());
    out.changesPhysicalConsole = r->changes_physical_console();
    // Never accept another mode than the one asked for (a weaker one would be a silent downgrade).
    if (out.negotiatedMode == pj::DesktopProjectionMode::Unsupported ||
        (request.requestedMode != pj::DesktopProjectionMode::Unsupported &&
         out.negotiatedMode != request.requestedMode)) {
        (void)stopProjection(out.projection);
        return fail(ErrorCode::ProtocolError, "companion negotiated a different projection mode");
    }
    return out;
}

Status Client::stopProjection(ProjectionId projection, const StopProjectionOptions& options) {
    if (projection.isNil())
        return fail(ErrorCode::InvalidArgument, "projection id is not set");
    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_stop_projection()->set_projection_id(projection.toString());
    req.mutable_stop_projection()->set_destroy_virtual_output(options.destroyVirtualOutput);
    auto resp = call(address_, identity_, pin_, req, std::chrono::seconds(20));
    if (!resp)
        return std::unexpected(resp.error());
    return {};
}

Result<ProjectionStatus> Client::projectionStatus(std::uint64_t afterSeq) {
    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_projection_status()->set_after_seq(afterSeq);
    auto resp = call(address_, identity_, pin_, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (!resp->has_projection_status())
        return fail(ErrorCode::ProtocolError, "missing status response");
    const auto& m = resp->projection_status();
    ProjectionStatus out;
    for (int i = 0; i < m.projections_size() && i < 64; ++i) {
        const auto& p = m.projections(i);
        ProjectionInfo info;
        auto id = ProjectionId::parse(p.projection_id());
        auto src = VirtualDesktopId::parse(p.source_id());
        if (!id)
            continue;
        info.projection = *id;
        if (src)
            info.source = *src;
        info.state = p.state() >= 1 && p.state() <= 5 ? static_cast<ProjectionLifecycle>(p.state())
                                                      : ProjectionLifecycle::Unknown;
        info.reason = p.reason().substr(0, 256);
        info.mode = modeFromWire(p.mode());
        info.size = sizeFromWire(p.size());
        info.openTunnels = p.open_tunnels();
        out.projections.push_back(std::move(info));
    }
    for (int i = 0; i < m.events_size() && i < 256; ++i) {
        const auto& e = m.events(i);
        ProjectionEvent ev;
        auto id = ProjectionId::parse(e.projection_id());
        if (!id)
            continue;
        ev.seq = e.seq();
        ev.unixMs = e.unix_ms();
        ev.projection = *id;
        ev.kind =
            e.kind() >= 1 && e.kind() <= 7 ? static_cast<ProjectionEventKind>(e.kind()) : ProjectionEventKind::Unknown;
        ev.reason = e.reason().substr(0, 256);
        out.events.push_back(std::move(ev));
    }
    out.lastSeq = m.last_seq();
    return out;
}

// ---------------------------------------------------------------------------------------------
// Tunnel

struct Tunnel::Impl {
    std::unique_ptr<tls::Connection> conn;
    int listenFd = -1;
    std::uint16_t port = 0;
    std::string id;
    TunnelOptions options;
    std::atomic<bool> stop{false}, open{true};
    std::mutex joinMutex;
    std::thread thread;

    void run() {
        using Clock = std::chrono::steady_clock;
        TunnelClosed closed;
        int client = -1;
        const auto deadline = Clock::now() + options.acceptTimeout;
        for (;;) {
            if (stop) {
                closed.reason = TunnelClosed::Reason::Cancelled;
                break;
            }
            if (Clock::now() >= deadline) {
                closed.reason = TunnelClosed::Reason::AcceptTimeout;
                break;
            }
            net::PollFd p = net::pollFd(listenFd, POLLIN);
            if (net::poll(&p, 1, 100) <= 0)
                continue;
            client = remotewm::posix::accept(listenFd, nullptr, nullptr);
            if (client >= 0)
                break;
            const int err = net::lastError();
            if (err != EINTR && !net::wouldBlock(err) && err != ECONNABORTED) {
                closed.reason = TunnelClosed::Reason::Error;
                break;
            }
        }
        net::closeSocket(listenFd);  // single accept: nobody else can ever attach to this stream
        listenFd = -1;
        if (client >= 0) {
            int one = 1;
            ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
            const auto r = conn->relay(client, [this] { return stop.load(); });
            net::closeSocket(client);
            closed.bytesToCompanion = r.plainToTls;
            closed.bytesFromCompanion = r.tlsToPlain;
            switch (r.end) {
                case tls::RelayResult::End::TlsPeerClosed:
                    closed.reason = TunnelClosed::Reason::RemoteClosed;
                    break;
                case tls::RelayResult::End::PlainClosed:
                    closed.reason = TunnelClosed::Reason::LocalClosed;
                    break;
                case tls::RelayResult::End::Stopped:
                    closed.reason = TunnelClosed::Reason::Cancelled;
                    break;
                case tls::RelayResult::End::Error:
                    closed.reason = TunnelClosed::Reason::Error;
                    break;
            }
        }
        conn.reset();  // closes the TLS stream: the companion drops its side too
        open = false;
        if (options.onClosed)
            options.onClosed(closed);
    }
};

Tunnel::Tunnel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Tunnel::~Tunnel() {
    close();
}
std::uint16_t Tunnel::localPort() const noexcept {
    return impl_->port;
}
bool Tunnel::isOpen() const noexcept {
    return impl_->open.load();
}
const std::string& Tunnel::tunnelId() const noexcept {
    return impl_->id;
}
void Tunnel::close() {
    impl_->stop = true;
    std::lock_guard lock(impl_->joinMutex);
    if (impl_->thread.joinable() && impl_->thread.get_id() != std::this_thread::get_id())
        impl_->thread.join();
}

Result<std::unique_ptr<Tunnel>> Client::openTunnel(const TunnelTarget& target, TunnelOptions options) {
    using namespace std::chrono_literals;
    if (options.acceptTimeout < 100ms || options.acceptTimeout > 10min)
        return fail(ErrorCode::InvalidArgument, "tunnel accept timeout out of range");
    pb::Request req;
    req.set_protocol_version(1);
    if (target.kind == TunnelTarget::Kind::ProjectionRfb) {
        if (target.projection.isNil())
            return fail(ErrorCode::InvalidArgument, "tunnel target projection is not set");
        req.mutable_open_tunnel()->set_projection_id(target.projection.toString());
    } else {
        req.mutable_open_tunnel()->set_seamless_agent(true);
    }
    auto conn = openPinned(address_, identity_, pin_);
    if (!conn)
        return std::unexpected(conn.error());
    auto resp = roundTrip(**conn, req);
    if (!resp)
        return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK)
        return fromWire(*resp);
    if (!resp->has_open_tunnel())
        return fail(ErrorCode::ProtocolError, "missing tunnel response");

    // From here on the TLS connection is the byte stream. Expose it on a loopback-only,
    // ephemeral, single-accept listener for the unmodified worker / agent client.
    auto impl = std::make_unique<Tunnel::Impl>();
    impl->id = resp->open_tunnel().tunnel_id().substr(0, 64);
    impl->options = std::move(options);
    impl->listenFd = remotewm::posix::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    net::SockLen len = sizeof a;
    if (impl->listenFd < 0 || ::bind(impl->listenFd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
        ::listen(impl->listenFd, 1) != 0 || ::getsockname(impl->listenFd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
        const std::string why = net::errorText(net::lastError());
        if (impl->listenFd >= 0)
            net::closeSocket(impl->listenFd);
        return fail(ErrorCode::IoError, "cannot create the local tunnel listener: " + why);
    }
    impl->port = ntohs(a.sin_port);
    impl->conn = std::move(*conn);
    Tunnel::Impl* raw = impl.get();
    raw->thread = std::thread([raw] { raw->run(); });
    return std::unique_ptr<Tunnel>(new Tunnel(std::move(impl)));
}

}  // namespace remotewm::companion_client
