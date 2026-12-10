#include "remotewm/host/companion_host.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "remotewm/base/posix.h"
#endif

#include <google/protobuf/util/json_util.h>

#ifdef interface
#undef interface  // <windows.h> defines it; companion_state.proto has a field of that name
#endif
#include "companion.pb.h"
#include "companion_state.pb.h"
#include "remotewm/base/log.h"
#include "remotewm/host/net.h"
#include "state.h"
#include "tls.h"

namespace remotewm::host {
namespace pb = remotewm::companion::v1;
namespace st = remotewm::companion::state::v1;
namespace tls = remotewm::companion::tls;
using companion::Controller;

namespace {

constexpr const char* kLog = "host.companion";

std::int64_t systemNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// Printable ASCII only, bounded: untrusted text that ends up in state files, audit lines and the tray.
std::string sanitise(std::string_view in, std::size_t max = 64) {
    std::string out;
    for (char c : in.substr(0, max)) out.push_back(c >= 0x20 && c < 0x7F && c != '"' && c != '\\' ? c : '?');
    return out;
}

// One audit record = one JSON object line. Metadata only: never codes, proofs, keys or stream contents.
class AuditLine {
public:
    void set(std::string_view key, std::string_view value) { put(key, '"' + log::jsonEscape(value) + '"'); }
    void set(std::string_view key, const char* value) { set(key, std::string_view(value)); }
    void set(std::string_view key, std::int64_t value) { put(key, std::to_string(value)); }
    std::string dump() const { return "{" + body_ + "}"; }

private:
    void put(std::string_view key, const std::string& raw) {
        if (!body_.empty()) body_ += ",";
        body_ += '"' + log::jsonEscape(key) + "\":" + raw;
    }
    std::string body_;
};

pb::Response reply(pb::StatusCode status, std::string message = {}) {
    pb::Response r;
    r.set_status(status);
    r.set_message(std::move(message));
    return r;
}

const char* opName(const pb::Request& req) {
    if (req.has_enrol()) return "enrol";
    if (req.has_health()) return "health";
    if (req.has_wake()) return "wake";
    if (req.has_scoped()) return "scoped";
    if (req.has_projection_capabilities()) return "projection.capabilities";
    if (req.has_list_desktops()) return "projection.list";
    if (req.has_start_projection()) return "projection.start";
    if (req.has_stop_projection()) return "projection.stop";
    if (req.has_projection_status()) return "projection.status";
    if (req.has_open_tunnel()) return "tunnel.open";
    if (req.has_start_stream()) return "stream.start";
    return "other";
}

int pollReadable(SocketHandle s, int timeoutMs) {
#ifdef _WIN32
    WSAPOLLFD p{static_cast<SOCKET>(s), POLLRDNORM, 0};
    return ::WSAPoll(&p, 1, timeoutMs);
#else
    pollfd p{static_cast<int>(s), POLLIN, 0};
    return ::poll(&p, 1, timeoutMs);
#endif
}

}  // namespace

bool hostScopeImplemented(int scope) noexcept {
    return scope == pb::SCOPE_HEALTH_READ || scope == pb::SCOPE_SEAMLESS_WINDOWS || scope == pb::SCOPE_STREAM ||
           scope == pb::SCOPE_UNLOCK;
}

Status HostServerConfig::validate() const {
    using namespace std::chrono_literals;
    if (name.empty() || name.size() > 64) return fail(ErrorCode::InvalidArgument, "name must be 1..64 chars");
    if (ioTimeout < 100ms || ioTimeout > 60s) return fail(ErrorCode::InvalidArgument, "io timeout out of range");
    if (maxConnections < 1 || maxConnections > 256) return fail(ErrorCode::InvalidArgument, "max connections out of range");
    if (maxTunnels < 0 || maxTunnels > maxConnections) return fail(ErrorCode::InvalidArgument, "max tunnels out of range");
    if (auto s = stream.validate(); !s) return s;
    return {};
}

Result<HostServerConfig> loadHostConfig(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return fail(ErrorCode::NotFound, "no config file");
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    if (text.size() > 1024 * 1024) return fail(ErrorCode::ResourceExhausted, "config file too large");
    st::ConfigFile f;
    if (auto status = google::protobuf::util::JsonStringToMessage(text, &f); !status.ok())
        return fail(ErrorCode::InvalidArgument, "config: " + status.ToString());
    if (f.allowed_endpoints_size() > 0 || f.has_wake() || f.has_projection() || f.has_seamless())
        return fail(ErrorCode::InvalidArgument,
                    "config: allowed_endpoints / wake / projection / seamless are remotewm-companion settings that remotewm-host does not implement");
    HostServerConfig c;
    if (!f.name().empty()) c.name = f.name();
    if (!f.listen_address().empty()) c.listenAddress = f.listen_address();
    if (f.port() > 65535) return fail(ErrorCode::InvalidArgument, "config: port out of range");
    if (f.port() != 0) c.port = static_cast<std::uint16_t>(f.port());
    if (f.limits().max_connections()) c.maxConnections = static_cast<int>(std::min<std::uint32_t>(f.limits().max_connections(), 100000));
    if (f.limits().max_tunnels()) c.maxTunnels = static_cast<int>(std::min<std::uint32_t>(f.limits().max_tunnels(), 100000));
    if (f.has_stream()) {  // display / host_path are remotewm-companion (Linux) settings: remotewm-host captures its own console
        const auto& sc = f.stream();
        if (!sc.display().empty() || !sc.host_path().empty())
            return fail(ErrorCode::InvalidArgument, "config: stream.display / stream.host_path are remotewm-companion settings");
        if (sc.udp_port() > 65535) return fail(ErrorCode::InvalidArgument, "config: stream.udp_port out of range");
        c.stream.enabled = sc.enabled();
        c.stream.udpPort = static_cast<std::uint16_t>(sc.udp_port());
        if (!sc.codec().empty()) c.stream.codec = sc.codec();
        if (sc.max_sessions()) c.stream.maxSessions = static_cast<int>(std::min<std::uint32_t>(sc.max_sessions(), 1000));
        if (sc.max_fps()) c.stream.maxFps = std::min<std::uint32_t>(sc.max_fps(), 100000);
    }
    if (auto s = c.validate(); !s) return std::unexpected(s.error());
    return c;
}

struct HostCompanionServer::Tunnel {
    SocketHandle plain = kInvalidSocket;  // our end of the in-process pair
    std::string id, fingerprint;
};

HostCompanionServer::HostCompanionServer(HostServerConfig config, companion::StateStore& store, TunnelSink seamless, NowFn now)
    : config_(std::move(config)), store_(store), sink_(std::move(seamless)), now_(now ? std::move(now) : NowFn(systemNowMs)) {}

HostCompanionServer::~HostCompanionServer() { stop(); }

Result<std::uint16_t> HostCompanionServer::start() {
    if (auto s = config_.validate(); !s) return std::unexpected(s.error());
    if (!net::init()) return fail(ErrorCode::IoError, "socket layer unavailable");
    auto ctx = tls::Context::create(store_.identity(), true);
    if (!ctx) return std::unexpected(ctx.error());
    ctx_ = *ctx;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.port);
    if (::inet_pton(AF_INET, config_.listenAddress.c_str(), &addr.sin_addr) != 1)
        return fail(ErrorCode::InvalidArgument, "listen_address must be a numeric IPv4 address");
#ifdef _WIN32
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return fail(ErrorCode::IoError, "socket failed");
    BOOL exclusive = TRUE;  // no other process may bind the same port (Windows has no SO_REUSEADDR safety)
    ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof exclusive);
    int len = sizeof addr;
#else
    int s = remotewm::posix::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return fail(ErrorCode::IoError, "socket failed");
    int one = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    socklen_t len = sizeof addr;
#endif
    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(s, 16) != 0) {
        net::closeSocket(static_cast<SocketHandle>(s));
        return fail(ErrorCode::IoError, "cannot listen on " + config_.listenAddress + ":" + std::to_string(config_.port));
    }
    ::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len);
    listen_ = static_cast<SocketHandle>(s);
    stopping_ = false;
    acceptThread_ = std::thread([this] { acceptLoop(); });
    const std::uint16_t port = ntohs(addr.sin_port);
    log::info(kLog, "server.listening", {{"address", config_.listenAddress}, {"port", port}});
    return port;
}

void HostCompanionServer::stop() {
    stopping_ = true;
    if (acceptThread_.joinable()) acceptThread_.join();
    if (listen_ != kInvalidSocket) {
        net::closeSocket(listen_);
        listen_ = kInvalidSocket;
    }
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [this] { return active_ == 0; });
    lock.unlock();
    if (stream_) stream_->stopAll();
}

void HostCompanionServer::acceptLoop() {
    while (!stopping_) {
        if (pollReadable(listen_, 100) <= 0) continue;
        sockaddr_in peer{};
#ifdef _WIN32
        int len = sizeof peer;
        SOCKET fd = ::accept(static_cast<SOCKET>(listen_), reinterpret_cast<sockaddr*>(&peer), &len);
        if (fd == INVALID_SOCKET) continue;
#else
        socklen_t len = sizeof peer;
        int fd = remotewm::posix::accept(static_cast<int>(listen_), reinterpret_cast<sockaddr*>(&peer), &len);
        if (fd < 0) continue;
#endif
        char buf[INET_ADDRSTRLEN] = {};
        ::inet_ntop(AF_INET, &peer.sin_addr, buf, sizeof buf);
        {
            std::lock_guard lock(mutex_);
            if (active_ >= config_.maxConnections) {
                net::closeSocket(static_cast<SocketHandle>(fd));
                log::warn(kLog, "server.connection_limit", {{"peer", buf}});
                continue;
            }
            ++active_;
        }
        std::thread([this, fd, peer = std::string(buf)] {
            serve(static_cast<SocketHandle>(fd), peer);
            std::lock_guard lock(mutex_);
            --active_;
            idle_.notify_all();
        }).detach();
    }
}

void HostCompanionServer::serve(SocketHandle fd, std::string peer) {
    auto conn = tls::Connection::accept(*ctx_, static_cast<int>(fd), config_.ioTimeout);
    if (!conn) {
        log::debug(kLog, "server.handshake_failed", {{"peer", peer}});
        return;
    }
    for (int i = 0; i < 16 && !stopping_; ++i) {  // bounded requests per connection
        auto frame = tls::readFrame(**conn);
        if (!frame) return;
        Tunnel tunnel;
        const bool written = static_cast<bool>(tls::writeFrame(**conn, handle(*frame, **conn, peer, tunnel)));
        if (tunnel.plain != kInvalidSocket) {  // authorised: this connection is now the agent stream
            runTunnel(**conn, tunnel, peer, written);
            return;
        }
        if (!written) return;
    }
}

void HostCompanionServer::runTunnel(tls::Connection& conn, Tunnel& tunnel, const std::string& peer, bool relayable) {
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    auto lastCheck = started;
    bool revoked = false;
    tls::RelayResult r;
    if (relayable) {
        r = conn.relay(static_cast<int>(tunnel.plain), [&] {
            if (stopping_) return true;
            const auto now = Clock::now();
            if (now - lastCheck >= std::chrono::seconds(2)) {  // revocation takes effect on open streams too
                lastCheck = now;
                auto c = store_.findController(tunnel.fingerprint);
                if (!c || !c->has(pb::SCOPE_SEAMLESS_WINDOWS)) {
                    revoked = true;
                    return true;
                }
            }
            return false;
        });
    }
    net::closeSocket(tunnel.plain);  // the engine sees end of stream and drops the controller
    tunnel.plain = kInvalidSocket;
    {
        std::lock_guard lock(mutex_);
        --tunnels_;
    }
    const char* end = revoked ? "revoked"
                      : r.end == tls::RelayResult::End::TlsPeerClosed ? "controller_closed"
                      : r.end == tls::RelayResult::End::PlainClosed ? "target_closed"
                      : r.end == tls::RelayResult::End::Stopped ? "stopped" : "error";
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    AuditLine audit;  // metadata only: never stream contents
    audit.set("ts_unix_ms", now_());
    audit.set("peer", peer);
    audit.set("controller_fp", tunnel.fingerprint.substr(0, 16));
    audit.set("op", "tunnel.close");
    audit.set("tunnel_id", tunnel.id);
    audit.set("target", "seamless");
    audit.set("end", end);
    audit.set("bytes_to_target", static_cast<std::int64_t>(r.tlsToPlain));
    audit.set("bytes_from_target", static_cast<std::int64_t>(r.plainToTls));
    audit.set("duration_ms", static_cast<std::int64_t>(ms));
    store_.audit(audit.dump());
    log::info(kLog, "audit.tunnel_closed", {{"tunnel_id", tunnel.id}, {"end", end}, {"controller_fp", tunnel.fingerprint.substr(0, 16)}});
}

std::string HostCompanionServer::handle(const std::string& bytes, tls::Connection& conn, const std::string& peer, Tunnel& tunnel) {
    const std::int64_t now = now_();
    const std::string& fp = conn.peerFingerprint();
    AuditLine audit;
    audit.set("ts_unix_ms", now);
    audit.set("peer", peer);
    audit.set("controller_fp", fp.substr(0, 16));
    pb::Response resp;
    pb::Request req;
    auto finish = [&](const char* op) {
        audit.set("op", op);
        audit.set("result", pb::StatusCode_Name(resp.status()));
        store_.audit(audit.dump());
        log::info(kLog, "audit.request", {{"op", op}, {"result", pb::StatusCode_Name(resp.status())}, {"controller_fp", fp.substr(0, 16)},
                                           {"peer", peer}});
        std::string out;
        resp.SerializeToString(&out);
        return out;
    };

    if (!req.ParseFromString(bytes) || req.protocol_version() != 1) {
        resp = reply(pb::STATUS_INVALID_ARGUMENT, "malformed request or unsupported protocol version");
        return finish("invalid");
    }

    if (req.has_enrol()) {
        const auto& e = req.enrol();
        audit.set("controller_name", sanitise(e.controller_name()));
        auto exporter = conn.exportKeyingMaterial(tls::kEnrolExporterLabel);
        if (!exporter || e.controller_name().empty() || e.proof().size() != 32) {
            resp = reply(pb::STATUS_INVALID_ARGUMENT, "malformed enrolment request");
            return finish("enrol");
        }
        tls::Bytes32 serverProof{};
        auto c = store_.completeEnrolment(*exporter, e.proof(), fp, sanitise(e.controller_name()), now, peer, serverProof);
        if (!c) {
            resp = reply(c.error().code == ErrorCode::ResourceExhausted ? pb::STATUS_RATE_LIMITED
                         : c.error().code == ErrorCode::Unauthenticated ? pb::STATUS_UNAUTHENTICATED
                                                                        : pb::STATUS_INTERNAL,
                         "enrolment rejected");
            return finish("enrol");
        }
        resp = reply(pb::STATUS_OK);
        auto* out = resp.mutable_enrol();
        out->set_proof(serverProof.data(), serverProof.size());
        out->set_companion_id(store_.companionId());
        out->set_companion_name(config_.name);
        std::string granted;
        for (int s : c->scopes) {
            out->add_granted_scopes(static_cast<pb::Scope>(s));
            granted += (granted.empty() ? "" : ",") + std::string(companion::scopeName(s));
        }
        audit.set("granted_scopes", granted);
        return finish("enrol");
    }

    // Everything else requires an enrolled (pinned) controller certificate.
    auto controller = store_.findController(fp);
    if (!controller) {
        resp = reply(pb::STATUS_UNAUTHENTICATED, "controller is not enrolled");
        return finish(opName(req));
    }
    audit.set("controller_name", controller->name);

    if (req.has_health()) {
        if (!controller->has(pb::SCOPE_HEALTH_READ)) {
            resp = reply(pb::STATUS_PERMISSION_DENIED, "scope health not granted");
            return finish("health");
        }
        resp = reply(pb::STATUS_OK);
        auto* h = resp.mutable_health();
        h->set_companion_id(store_.companionId());
        h->set_version(std::string("remotewm-host/") + kHostVersion);
        h->set_unix_time_ms(now);
        for (int s : controller->scopes) h->add_granted_scopes(static_cast<pb::Scope>(s));
        for (int sc = 1; sc <= companion::kScopeCount; ++sc)
            if (hostScopeImplemented(sc) && (sc != pb::SCOPE_STREAM || (stream_ && stream_->available(nullptr))))
                h->add_implemented_scopes(static_cast<pb::Scope>(sc));
        return finish("health");
    }

    if (req.has_projection_capabilities()) {
        // Honest capability report: remotewm-host has no virtual desktop projection provider (yet).
        resp = reply(pb::STATUS_OK);
        auto* out = resp.mutable_projection_capabilities();
        auto perm = [&](int scope) { return controller->has(scope) ? pb::PERMISSION_GRANTED : pb::PERMISSION_REQUIRED; };
        out->set_enumerate_permission(perm(pb::SCOPE_VIRTUAL_DESKTOP_ENUMERATE));
        out->set_project_permission(perm(pb::SCOPE_VIRTUAL_DESKTOP_PROJECT));
        out->set_manage_permission(perm(pb::SCOPE_VIRTUAL_OUTPUT_MANAGE));
        out->set_best_mode(pb::PROJECTION_MODE_UNSUPPORTED);
        out->set_unsupported_reason("remotewm-host does not provide virtual desktop projection on this platform");
        out->set_capture_permission(pb::PERMISSION_UNKNOWN);
        out->set_control_permission(pb::PERMISSION_UNKNOWN);
        out->set_provider("remotewm-host");
        return finish("projection.capabilities");
    }

    if (req.has_open_tunnel()) {
        const auto& ot = req.open_tunnel();
        const bool toSeamless = ot.target_case() == pb::OpenTunnelRequest::kSeamlessAgent && ot.seamless_agent();
        const bool toProjection = ot.target_case() == pb::OpenTunnelRequest::kProjectionId;
        audit.set("target", toProjection ? "projection" : toSeamless ? "seamless" : "invalid");
        if (toProjection) {
            resp = reply(pb::STATUS_UNSUPPORTED, "remotewm-host does not provide virtual desktop projection");
            return finish("tunnel.open");
        }
        if (!toSeamless) {
            resp = reply(pb::STATUS_INVALID_ARGUMENT, "tunnel target must be the seamless agent");
            return finish("tunnel.open");
        }
        if (!controller->has(pb::SCOPE_SEAMLESS_WINDOWS)) {
            resp = reply(pb::STATUS_PERMISSION_DENIED, "permission required: scope seamless was not granted to this controller at enrolment");
            return finish("tunnel.open");
        }
        {
            std::lock_guard lock(mutex_);
            if (tunnels_ >= config_.maxTunnels) {
                resp = reply(pb::STATUS_RATE_LIMITED, "too many open tunnels");
                return finish("tunnel.open");
            }
            ++tunnels_;
        }
        SocketHandle pair[2];
        bool ok = net::socketPair(pair);
        if (ok && !(sink_ && sink_(pair[1], controller->name))) {
            net::closeSocket(pair[0]);
            net::closeSocket(pair[1]);
            ok = false;
        }
        if (!ok) {
            std::lock_guard lock(mutex_);
            --tunnels_;
            resp = reply(pb::STATUS_UNAVAILABLE, "seamless agent is not running or busy");
            return finish("tunnel.open");
        }
        std::uint8_t raw[8] = {};
        (void)tls::randomBytes(raw);
        tunnel.plain = pair[0];
        tunnel.id = tls::toHex(raw);
        tunnel.fingerprint = fp;
        audit.set("tunnel_id", tunnel.id);
        resp = reply(pb::STATUS_OK);
        resp.mutable_open_tunnel()->set_tunnel_id(tunnel.id);
        return finish("tunnel.open");
    }

    if (req.has_start_stream()) {  // ADR 0013: in-process sender keyed from this connection's TLS exporter
        if (!controller->has(pb::SCOPE_STREAM)) {
            resp = reply(pb::STATUS_PERMISSION_DENIED, "permission required: scope stream was not granted to this controller at enrolment");
            return finish("stream.start");
        }
        std::string detail;
        companion::serveStartStream(req.start_stream(), conn, fp, stream_.get(), resp, detail);
        if (!detail.empty()) audit.set("stream", detail);
        return finish("stream.start");
    }

    if (req.has_wake()) {
        resp = reply(pb::STATUS_UNSUPPORTED, "remotewm-host does not relay Wake-on-LAN (scope relay.wake is not implemented)");
        return finish("wake");
    }
    if (req.has_list_desktops() || req.has_start_projection() || req.has_stop_projection() || req.has_projection_status()) {
        resp = reply(pb::STATUS_UNSUPPORTED, "remotewm-host does not provide virtual desktop projection");
        return finish(opName(req));
    }
    if (req.has_scoped()) {
        audit.set("scope", companion::scopeName(req.scoped().scope()));
        resp = reply(pb::STATUS_UNSUPPORTED, std::string("no generic operation for scope: ") + companion::scopeName(req.scoped().scope()));
        return finish("scoped");
    }
    resp = reply(pb::STATUS_UNSUPPORTED, "unknown request");
    return finish("other");
}

}  // namespace remotewm::host
