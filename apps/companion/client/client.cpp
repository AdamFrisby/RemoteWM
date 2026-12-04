#include "rws/companion_client/client.h"

#include <chrono>

#include "companion.pb.h"
#include "tls.h"

namespace rws::companion_client {
namespace pb = rws::companion::v1;
namespace tls = rws::companion::tls;

namespace {

std::unexpected<Error> fromWire(const pb::Response& r) {
    ErrorCode code = ErrorCode::Internal;
    switch (r.status()) {
        case pb::STATUS_UNAUTHENTICATED: code = ErrorCode::Unauthenticated; break;
        case pb::STATUS_PERMISSION_DENIED:
        case pb::STATUS_MAC_NOT_ALLOWED:
        case pb::STATUS_REPLAYED: code = ErrorCode::PermissionDenied; break;
        case pb::STATUS_UNSUPPORTED: code = ErrorCode::Unsupported; break;
        case pb::STATUS_INVALID_ARGUMENT:
        case pb::STATUS_EXPIRED: code = ErrorCode::InvalidArgument; break;
        case pb::STATUS_RATE_LIMITED: code = ErrorCode::ResourceExhausted; break;
        case pb::STATUS_EMISSION_FAILED: code = ErrorCode::IoError; break;
        default: break;
    }
    std::string msg = pb::StatusCode_Name(r.status());
    if (!r.message().empty()) msg += ": " + r.message().substr(0, 256);
    return fail(code, std::move(msg));
}

std::vector<Scope> scopes(const google::protobuf::RepeatedField<int>& in) {
    std::vector<Scope> out;
    for (int i = 0; i < in.size() && i < 32; ++i)
        if (in.Get(i) >= 1 && in.Get(i) <= 11) out.push_back(static_cast<Scope>(in.Get(i)));
    return out;
}

Result<std::unique_ptr<tls::Connection>> open(const CompanionAddress& a, const Identity& id) {
    if (a.host.empty() || a.port == 0) return fail(ErrorCode::InvalidArgument, "companion address is not configured");
    auto ctx = tls::Context::create(tls::Identity{id.certificatePem, id.privateKeyPem}, false);
    if (!ctx) return std::unexpected(ctx.error());
    return tls::Connection::connect(**ctx, a.host, a.port, a.timeout);
}

Result<pb::Response> roundTrip(tls::Connection& c, const pb::Request& req) {
    std::string bytes;
    if (!req.SerializeToString(&bytes)) return fail(ErrorCode::Internal, "request encoding failed");
    if (auto s = tls::writeFrame(c, bytes); !s) return std::unexpected(s.error());
    auto frame = tls::readFrame(c);
    if (!frame) return std::unexpected(frame.error());
    pb::Response resp;
    if (!resp.ParseFromString(*frame)) return fail(ErrorCode::ProtocolError, "malformed companion response");
    return resp;
}

}  // namespace

const char* toString(Scope s) noexcept {
    switch (s) {
        case Scope::HealthRead: return "health";
        case Scope::RelayWake: return "relay.wake";
        case Scope::NotificationRead: return "notification.read";
        case Scope::AudioCapture: return "audio.capture";
        case Scope::FileTransfer: return "file.transfer";
        case Scope::PowerActions: return "power";
        case Scope::ProcessJob: return "process.job";
        case Scope::SessionState: return "session.state";
        case Scope::VirtualDesktopEnumerate: return "vdesktop.enumerate";
        case Scope::VirtualDesktopProject: return "vdesktop.project";
        case Scope::VirtualOutputManage: return "voutput.manage";
    }
    return "unknown";
}

Result<Identity> generateIdentity(std::string_view controllerName) {
    auto id = tls::generateIdentity(controllerName);
    if (!id) return std::unexpected(id.error());
    return Identity{std::move(id->certificatePem), std::move(id->privateKeyPem)};
}

Result<std::string> certificateFingerprint(std::string_view pem) { return tls::fingerprintOfPem(pem); }

Client::Client(CompanionAddress address, Identity identity, std::string pin)
    : address_(std::move(address)), identity_(std::move(identity)), pin_(std::move(pin)) {}

Result<EnrolResult> Client::enrol(std::string_view code, std::string_view controllerName) {
    if (tls::normaliseEnrolCode(code).size() < 16) return fail(ErrorCode::InvalidArgument, "enrolment code is too short");
    if (controllerName.empty() || controllerName.size() > 64) return fail(ErrorCode::InvalidArgument, "controller name must be 1..64 chars");
    auto conn = open(address_, identity_);
    if (!conn) return std::unexpected(conn.error());
    auto exporter = (*conn)->exportKeyingMaterial(tls::kEnrolExporterLabel);
    if (!exporter) return std::unexpected(exporter.error());
    const auto key = tls::enrolKeyFromCode(code);
    const auto proof = tls::enrolProof(key, "client", *exporter);

    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_enrol()->set_controller_name(std::string(controllerName));
    req.mutable_enrol()->set_proof(proof.data(), proof.size());
    auto resp = roundTrip(**conn, req);
    if (!resp) return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK) return fromWire(*resp);
    if (!resp->has_enrol()) return fail(ErrorCode::ProtocolError, "missing enrolment response");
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
Result<std::unique_ptr<tls::Connection>> openPinned(const CompanionAddress& a, const Identity& id, const std::string& pin) {
    if (pin.empty()) return fail(ErrorCode::Unauthenticated, "companion is not enrolled (no pinned identity)");
    auto conn = open(a, id);
    if (!conn) return conn;
    if ((*conn)->peerFingerprint() != pin)
        return fail(ErrorCode::IdentityMismatch, "companion certificate does not match the pinned identity");
    return conn;
}
}  // namespace

Result<WakeEmission> Client::wake(const wol::MacAddress& mac, const WakeOptions& options) {
    if (auto s = mac.validateWakeTarget(); !s) return std::unexpected(s.error());
    using namespace std::chrono;
    if (options.validity < 1s || options.validity > 60s) return fail(ErrorCode::InvalidArgument, "wake validity out of range");
    std::array<std::uint8_t, 16> nonce{};
    if (options.nonce) nonce = *options.nonce;
    else if (auto s = tls::randomBytes(nonce); !s) return std::unexpected(s.error());
    const std::int64_t issued = options.issuedAtUnixMs
                                    ? *options.issuedAtUnixMs
                                    : duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    auto conn = openPinned(address_, identity_, pin_);
    if (!conn) return std::unexpected(conn.error());
    pb::Request req;
    req.set_protocol_version(1);
    auto* w = req.mutable_wake();
    w->set_mac(mac.bytes.data(), mac.bytes.size());
    w->set_endpoint_id(options.endpointId.substr(0, 64));
    w->set_nonce(nonce.data(), nonce.size());
    w->set_issued_at_unix_ms(issued);
    w->set_expires_at_unix_ms(issued + options.validity.count());
    auto resp = roundTrip(**conn, req);
    if (!resp) return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK) return fromWire(*resp);
    if (!resp->has_wake()) return fail(ErrorCode::ProtocolError, "missing wake response");
    return WakeEmission{resp->wake().packets_sent(), resp->wake().packets_failed(), resp->wake().targets()};
}

Result<HealthInfo> Client::health() {
    auto conn = openPinned(address_, identity_, pin_);
    if (!conn) return std::unexpected(conn.error());
    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_health();
    auto resp = roundTrip(**conn, req);
    if (!resp) return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK) return fromWire(*resp);
    if (!resp->has_health()) return fail(ErrorCode::ProtocolError, "missing health response");
    HealthInfo h;
    h.companionId = resp->health().companion_id().substr(0, 64);
    h.version = resp->health().version().substr(0, 64);
    h.unixTimeMs = resp->health().unix_time_ms();
    h.grantedScopes = scopes(resp->health().granted_scopes());
    h.implementedScopes = scopes(resp->health().implemented_scopes());
    return h;
}

Status Client::requestScope(Scope scope) {
    auto conn = openPinned(address_, identity_, pin_);
    if (!conn) return std::unexpected(conn.error());
    pb::Request req;
    req.set_protocol_version(1);
    req.mutable_scoped()->set_scope(static_cast<pb::Scope>(scope));
    auto resp = roundTrip(**conn, req);
    if (!resp) return std::unexpected(resp.error());
    if (resp->status() != pb::STATUS_OK) return fromWire(*resp);
    return {};
}

}  // namespace rws::companion_client
