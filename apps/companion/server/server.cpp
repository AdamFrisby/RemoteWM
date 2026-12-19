#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "companion.pb.h"
#include "relay.h"
#include "remotewm/base/log.h"
#include "remotewm/base/posix.h"

namespace remotewm::companion {
namespace pb = remotewm::companion::v1;

namespace {

std::int64_t systemNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// Printable ASCII only, bounded: untrusted text that ends up in state files and audit lines.
std::string sanitise(std::string_view in, std::size_t max = 64) {
    std::string out;
    for (char c : in.substr(0, max))
        out.push_back(c >= 0x20 && c < 0x7F && c != '"' && c != '\\' ? c : '?');
    return out;
}

// One audit record = one JSON object line. Metadata only: never codes, proofs, nonces or keys.
class AuditLine {
public:
    void set(std::string_view key, std::string_view value) { put(key, '"' + log::jsonEscape(value) + '"'); }
    void set(std::string_view key, const char* value) { set(key, std::string_view(value)); }
    void set(std::string_view key, std::int64_t value) { put(key, std::to_string(value)); }
    std::string dump() const { return "{" + body_ + "}"; }

private:
    void put(std::string_view key, const std::string& raw) {
        if (!body_.empty())
            body_ += ",";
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

pb::StatusCode wireStatus(const Error& e) {
    switch (e.code) {
        case ErrorCode::InvalidArgument:
            return pb::STATUS_INVALID_ARGUMENT;
        case ErrorCode::NotFound:
            return pb::STATUS_NOT_FOUND;
        case ErrorCode::AlreadyExists:
            return pb::STATUS_ALREADY_EXISTS;
        case ErrorCode::PermissionDenied:
            return e.message.starts_with(kConfirmationRequired) ? pb::STATUS_CONFIRMATION_REQUIRED
                                                                : pb::STATUS_PERMISSION_DENIED;
        case ErrorCode::Unsupported:
            return pb::STATUS_UNSUPPORTED;
        case ErrorCode::Unavailable:
        case ErrorCode::Timeout:
            return pb::STATUS_UNAVAILABLE;
        case ErrorCode::ResourceExhausted:
            return pb::STATUS_RATE_LIMITED;
        default:
            return pb::STATUS_INTERNAL;
    }
}

pb::Response replyError(const Error& e) {
    return reply(wireStatus(e), e.message.substr(0, 512));
}

void setSize(pb::Size* out, projection::PixelSize s) {
    out->set_width(s.width);
    out->set_height(s.height);
}

// Blocking connect with a deadline to a LOCAL stream socket. `sa` is 127.0.0.1:port or a unix path.
int connectLocal(const sockaddr* sa, socklen_t len, int family, std::chrono::milliseconds timeout) {
    const int fd = remotewm::posix::socket(family, SOCK_STREAM, 0, remotewm::posix::kNonblock);
    if (fd < 0)
        return -1;
    if (::connect(fd, sa, len) != 0) {
        bool ok = false;
        if (errno == EINPROGRESS) {
            pollfd p{fd, POLLOUT, 0};
            int err = 0;
            socklen_t el = sizeof err;
            ok = ::poll(&p, 1, static_cast<int>(timeout.count())) > 0 &&
                 ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0;
        }
        if (!ok) {
            ::close(fd);
            return -1;
        }
    }
    if (family == AF_INET) {
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    return fd;
}

int connectLoopbackTcp(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // never anything but this host
    a.sin_port = htons(port);
    return connectLocal(reinterpret_cast<const sockaddr*>(&a), sizeof a, AF_INET, std::chrono::milliseconds(2000));
}

int connectUnix(const std::string& path) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof a.sun_path)
        return -1;
    std::memcpy(a.sun_path, path.data(), path.size());
    return connectLocal(reinterpret_cast<const sockaddr*>(&a), sizeof a, AF_UNIX, std::chrono::milliseconds(2000));
}

}  // namespace

RelayServer::RelayServer(RelayConfig config, StateStore& store, NowFn now)
    : config_(std::move(config)), store_(store), now_(now ? std::move(now) : NowFn(systemNowMs)) {}

void RelayServer::setProjectionProvider(std::shared_ptr<projection::IVirtualDesktopProvider> provider,
                                        std::string name) {
    projection_ = std::make_unique<ProjectionService>(std::move(provider), std::move(name), now_);
}

RelayServer::~RelayServer() {
    stop();
}

Result<std::uint16_t> RelayServer::start() {
    if (auto s = config_.validate(); !s)
        return std::unexpected(s.error());
    if (!projection_) {
        std::string name;
        auto provider = makePlatformProjectionProvider(config_, name);
        setProjectionProvider(std::move(provider), std::move(name));
    }
    if (config_.stream.enabled && !stream_)
        stream_ = makeProcessStreamService(
            config_.stream,
            [this](const std::string& fp) {
                auto c = store_.findController(fp);
                return c && c->has(pb::SCOPE_STREAM);
            },
            [this](const std::string& fp) {
                auto c = store_.findController(fp);
                return c && c->has(pb::SCOPE_STREAM) && c->has(pb::SCOPE_UNLOCK);
            });
    auto ctx = tls::Context::create(store_.identity(), true);
    if (!ctx)
        return std::unexpected(ctx.error());
    ctx_ = *ctx;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.port);
    if (::inet_pton(AF_INET, config_.listenAddress.c_str(), &addr.sin_addr) != 1)
        return fail(ErrorCode::InvalidArgument, "listen_address must be a numeric IPv4 address");
    listenFd_ = remotewm::posix::socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0)
        return fail(ErrorCode::IoError, "socket failed");
    int one = 1;
    ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (::bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(listenFd_, 16) != 0) {
        const std::string why = std::strerror(errno);
        ::close(listenFd_);
        listenFd_ = -1;
        return fail(ErrorCode::IoError, "cannot listen: " + why);
    }
    socklen_t len = sizeof addr;
    ::getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &len);
    stopping_ = false;
    acceptThread_ = std::thread([this] { acceptLoop(); });
    const std::uint16_t port = ntohs(addr.sin_port);
    log::info("companion", "relay.listening",
              {{"address", config_.listenAddress}, {"port", port}, {"allowed_endpoints", config_.allowed.size()}});
    return port;
}

void RelayServer::stop() {
    stopping_ = true;
    if (acceptThread_.joinable())
        acceptThread_.join();
    if (listenFd_ >= 0) {
        ::close(listenFd_);
        listenFd_ = -1;
    }
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [this] { return active_ == 0; });
    lock.unlock();
    if (stream_)
        stream_->stopAll();
}

void RelayServer::acceptLoop() {
    while (!stopping_) {
        pollfd p{listenFd_, POLLIN, 0};
        if (::poll(&p, 1, 100) <= 0)
            continue;
        sockaddr_in peer{};
        socklen_t len = sizeof peer;
        int fd = remotewm::posix::accept(listenFd_, reinterpret_cast<sockaddr*>(&peer), &len);
        if (fd < 0)
            continue;
        char buf[INET_ADDRSTRLEN] = {};
        ::inet_ntop(AF_INET, &peer.sin_addr, buf, sizeof buf);
        {
            std::lock_guard lock(mutex_);
            if (active_ >= config_.maxConnections) {
                ::close(fd);
                log::warn("companion", "relay.connection_limit", {{"peer", buf}});
                continue;
            }
            ++active_;
        }
        std::thread([this, fd, peer = std::string(buf)] {
            serve(fd, peer);
            std::lock_guard lock(mutex_);
            --active_;
            idle_.notify_all();
        }).detach();
    }
}

void RelayServer::serve(int fd, std::string peerAddress) {
    auto conn = tls::Connection::accept(*ctx_, fd, config_.ioTimeout);
    if (!conn) {
        log::debug("companion", "relay.handshake_failed", {{"peer", peerAddress}});
        return;
    }
    for (int i = 0; i < 16 && !stopping_; ++i) {  // bounded requests per connection
        auto frame = tls::readFrame(**conn);
        if (!frame)
            return;
        PendingTunnel tunnel;
        const bool written = static_cast<bool>(tls::writeFrame(**conn, handle(*frame, **conn, peerAddress, tunnel)));
        if (tunnel.targetFd >= 0) {  // authorised and connected: this connection is now the stream
            runTunnel(**conn, tunnel, peerAddress, written);  // !written: only closes and accounts
            return;
        }
        if (!written)
            return;
    }
}

void RelayServer::runTunnel(tls::Connection& conn, PendingTunnel& tunnel, const std::string& peerAddress,
                            bool relayable) {
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    auto lastCheck = started;
    bool revoked = false;
    tls::RelayResult r;
    if (relayable) {
        r = conn.relay(tunnel.targetFd, [&] {
            if (stopping_)
                return true;
            if (tunnel.live && !tunnel.live->load())
                return true;  // projection stopped / re-attached / revoked
            const auto now = Clock::now();
            if (now - lastCheck >= std::chrono::seconds(2)) {  // revocation takes effect on open streams too
                lastCheck = now;
                auto c = store_.findController(tunnel.fingerprint);
                if (!c || !c->has(tunnel.scope)) {
                    revoked = true;
                    return true;
                }
            }
            return false;
        });
    }
    ::close(tunnel.targetFd);
    tunnel.targetFd = -1;
    {
        std::lock_guard lock(mutex_);
        --tunnels_;
    }
    if (tunnel.projection)
        projection_->tunnelClosed(*tunnel.projection, false);
    if (revoked && tunnel.scope == pb::SCOPE_VIRTUAL_DESKTOP_PROJECT)
        projection_->revokeOwner(tunnel.fingerprint);

    const char* end = revoked                                         ? "revoked"
                      : r.end == tls::RelayResult::End::TlsPeerClosed ? "controller_closed"
                      : r.end == tls::RelayResult::End::PlainClosed   ? "target_closed"
                      : r.end == tls::RelayResult::End::Stopped       ? "stopped"
                                                                      : "error";
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    AuditLine audit;  // metadata only: never stream contents
    audit.set("ts_unix_ms", now_());
    audit.set("peer", peerAddress);
    audit.set("controller_fp", tunnel.fingerprint.substr(0, 16));
    audit.set("op", "tunnel.close");
    audit.set("tunnel_id", tunnel.id);
    audit.set("target", tunnel.kind);
    if (tunnel.projection)
        audit.set("projection_id", tunnel.projection->toString());
    audit.set("end", end);
    audit.set("bytes_to_target", static_cast<std::int64_t>(r.tlsToPlain));
    audit.set("bytes_from_target", static_cast<std::int64_t>(r.plainToTls));
    audit.set("duration_ms", static_cast<std::int64_t>(ms));
    store_.audit(audit.dump());
    log::info("companion", "audit.tunnel_closed",
              {{"tunnel_id", tunnel.id},
               {"target", tunnel.kind},
               {"end", end},
               {"controller_fp", tunnel.fingerprint.substr(0, 16)}});
}

std::string RelayServer::handle(const std::string& bytes, tls::Connection& conn, const std::string& peerAddress,
                                PendingTunnel& tunnel) {
    const std::int64_t now = now_();
    const std::string& fp = conn.peerFingerprint();
    AuditLine audit;
    audit.set("ts_unix_ms", now);
    audit.set("peer", peerAddress);
    audit.set("controller_fp", fp.substr(0, 16));
    pb::Response resp;
    pb::Request req;

    auto finish = [&](const char* op) {
        audit.set("op", op);
        audit.set("result", pb::StatusCode_Name(resp.status()));
        store_.audit(audit.dump());
        log::info("companion", "audit.request",
                  {{"op", op},
                   {"result", pb::StatusCode_Name(resp.status())},
                   {"controller_fp", fp.substr(0, 16)},
                   {"peer", peerAddress}});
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
        auto c = store_.completeEnrolment(*exporter, e.proof(), fp, sanitise(e.controller_name()), now, peerAddress,
                                          serverProof);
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
            granted += (granted.empty() ? "" : ",") + std::string(scopeName(s));
        }
        audit.set("granted_scopes", granted);
        return finish("enrol");
    }

    // Everything else requires an enrolled (pinned) controller certificate.
    auto controller = store_.findController(fp);
    if (!controller) {
        projection_->revokeOwner(fp);  // a revoked controller's projections are detached, never left attached
        resp = reply(pb::STATUS_UNAUTHENTICATED, "controller is not enrolled");
        return finish(req.has_wake() ? "wake" : req.has_health() ? "health" : "other");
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
        h->set_version(kVersion);
        h->set_unix_time_ms(now);
        for (int s : controller->scopes)
            h->add_granted_scopes(static_cast<pb::Scope>(s));
        for (int sc = 1; sc <= kScopeCount; ++sc)
            if (scopeImplemented(sc) &&
                ((sc != pb::SCOPE_STREAM && sc != pb::SCOPE_UNLOCK) || (stream_ && stream_->available(nullptr))))
                h->add_implemented_scopes(static_cast<pb::Scope>(sc));
        return finish("health");
    }

    // Scope gate shared by the projection / tunnel operations. A missing grant is the
    // controller-side "PermissionRequired" state: nothing about the endpoint is disclosed.
    auto requireScope = [&](int scope) {
        if (controller->has(scope))
            return true;
        resp = reply(pb::STATUS_PERMISSION_DENIED, std::string("permission required: scope ") + scopeName(scope) +
                                                       " was not granted to this controller at enrolment");
        return false;
    };
    auto permission = [&](int scope) {
        return controller->has(scope) ? pb::PERMISSION_GRANTED : pb::PERMISSION_REQUIRED;
    };

    if (req.has_projection_capabilities()) {
        resp = reply(pb::STATUS_OK);
        auto* out = resp.mutable_projection_capabilities();
        out->set_enumerate_permission(permission(pb::SCOPE_VIRTUAL_DESKTOP_ENUMERATE));
        out->set_project_permission(permission(pb::SCOPE_VIRTUAL_DESKTOP_PROJECT));
        out->set_manage_permission(permission(pb::SCOPE_VIRTUAL_OUTPUT_MANAGE));
        if (!controller->has(pb::SCOPE_VIRTUAL_DESKTOP_ENUMERATE)) {
            out->set_unsupported_reason(
                "permission required: scope vdesktop.enumerate was not granted to this controller");
            out->set_capture_permission(pb::PERMISSION_REQUIRED);
            out->set_control_permission(pb::PERMISSION_REQUIRED);
            return finish("projection.capabilities");
        }
        const auto c = projection_->capabilities();
        out->set_best_mode(static_cast<pb::ProjectionMode>(c.bestMode));
        out->set_unsupported_reason(c.unsupportedReason.substr(0, 512));
        out->set_can_enumerate(c.canEnumerate);
        out->set_can_create(c.canCreate);
        out->set_can_delete(c.canDelete);
        out->set_can_rename(c.canRename);
        out->set_identity_quality(static_cast<std::uint32_t>(c.identityQuality));
        out->set_simultaneous_projection_limit(c.simultaneousProjectionLimit);
        out->set_input_isolation(c.inputIsolation);
        out->set_changes_physical_console(c.changesPhysicalConsole);
        for (std::size_t i = 0; i < c.supportedSizes.size() && i < 64; ++i)
            setSize(out->add_supported_sizes(), c.supportedSizes[i]);
        for (std::size_t i = 0; i < c.supportedScales.size() && i < 16; ++i)
            out->add_supported_scales(c.supportedScales[i]);
        // Provider permission, further limited by what this controller was granted.
        const bool unsupported = c.bestMode == projection::DesktopProjectionMode::Unsupported;
        out->set_capture_permission(unsupported || controller->has(pb::SCOPE_VIRTUAL_DESKTOP_PROJECT)
                                        ? static_cast<pb::Permission>(c.capturePermission)
                                        : pb::PERMISSION_REQUIRED);
        out->set_control_permission(unsupported || controller->has(pb::SCOPE_VIRTUAL_DESKTOP_PROJECT)
                                        ? static_cast<pb::Permission>(c.controlPermission)
                                        : pb::PERMISSION_REQUIRED);
        out->set_survives_endpoint_lock(c.survivesEndpointLock);
        out->set_survives_reorder(c.survivesReorder);
        out->set_survives_reconnect(c.survivesReconnect);
        out->set_survives_logout(c.survivesLogout);
        out->set_survives_reboot(c.survivesReboot);
        out->set_provider(projection_->providerName());
        audit.set("best_mode", projection::toString(c.bestMode));
        return finish("projection.capabilities");
    }

    if (req.has_list_desktops()) {
        if (!requireScope(pb::SCOPE_VIRTUAL_DESKTOP_ENUMERATE))
            return finish("projection.list");
        auto list = projection_->enumerate();
        if (!list) {
            resp = replyError(list.error());
            return finish("projection.list");
        }
        resp = reply(pb::STATUS_OK);
        auto* out = resp.mutable_list_desktops();
        for (std::size_t i = 0; i < list->size() && i < 64; ++i) {
            const auto& d = (*list)[i];
            auto* m = out->add_desktops();
            m->set_id(d.id.toString());
            m->set_provider_stable_id(d.providerStableId.substr(0, 256));
            m->set_companion_marker(d.companionMarker.substr(0, 256));
            m->set_display_name(d.displayName.substr(0, 256));
            m->set_provider(d.provider.substr(0, 64));
            m->set_provider_type(static_cast<std::uint32_t>(d.providerType));
            m->set_ordinal_hint(d.ordinalHint);
            m->set_mode(static_cast<pb::ProjectionMode>(d.mode));
            m->set_active_known(d.active.has_value());
            m->set_active(d.active.value_or(false));
            m->set_changes_physical_console(d.changesPhysicalConsole);
            m->set_supports_multiple_projections(d.supportsMultipleProjections);
            m->set_permission(static_cast<pb::Permission>(d.permission));
            m->set_identity_stability(static_cast<std::uint32_t>(d.identityStability));
            m->set_stable_across_reboot(d.stableAcrossReboot);
            m->set_graphical_session(d.graphicalSession.substr(0, 256));
            m->set_last_observed_unix_ms(
                std::chrono::duration_cast<std::chrono::milliseconds>(d.lastObserved.time_since_epoch()).count());
        }
        audit.set("desktops", static_cast<std::int64_t>(out->desktops_size()));
        return finish("projection.list");
    }

    if (req.has_start_projection()) {
        const auto& sp = req.start_projection();
        audit.set("projection_id", sanitise(sp.projection_id()));
        audit.set("source_id", sanitise(sp.source_id()));
        audit.set("requested_mode", pb::ProjectionMode_Name(sp.requested_mode()));
        audit.set("width", std::int64_t{sp.canonical_size().width()});
        audit.set("height", std::int64_t{sp.canonical_size().height()});
        audit.set("confirm_console_impact", sp.confirm_console_impact() ? "true" : "false");
        if (!requireScope(pb::SCOPE_VIRTUAL_DESKTOP_PROJECT))
            return finish("projection.start");
        ProjectionService::StartArgs args;
        const auto source = VirtualDesktopId::parse(sp.source_id());
        const auto pid = sp.projection_id().empty() ? std::optional<ProjectionId>(ProjectionId{})
                                                    : ProjectionId::parse(sp.projection_id());
        if (!source || !pid || sp.requested_mode() < 0 || sp.requested_mode() > 3) {
            resp =
                reply(pb::STATUS_INVALID_ARGUMENT, "source_id/projection_id must be UUIDs and the mode a known value");
            return finish("projection.start");
        }
        {
            std::lock_guard lock(mutex_);  // bounds process spawning and helper execution per controller
            auto& mine = projectionStartTimes_[fp];
            while (!mine.empty() && mine.front() <= now - 60'000)
                mine.pop_front();
            if (static_cast<int>(mine.size()) >= config_.maxProjectionStartsPerMinute) {
                resp = reply(pb::STATUS_RATE_LIMITED, "projection start rate limit exceeded");
                return finish("projection.start");
            }
            mine.push_back(now);
        }
        args.id = *pid;
        args.source = *source;
        args.canonicalSize = {sp.canonical_size().width(), sp.canonical_size().height()};
        args.requestedMode = static_cast<projection::DesktopProjectionMode>(sp.requested_mode());
        args.confirmConsoleImpact = sp.confirm_console_impact();
        args.viewOnly = sp.view_only();
        auto started = projection_->start(fp, args);
        if (!started) {
            resp = replyError(started.error());
            return finish("projection.start");
        }
        resp = reply(pb::STATUS_OK);
        auto* out = resp.mutable_start_projection();
        out->set_projection_id(started->id.toString());
        out->set_negotiated_mode(static_cast<pb::ProjectionMode>(started->negotiatedMode));
        setSize(out->mutable_actual_size(), started->actualSize);
        out->set_rfb_password(started->oneTimePassword);  // secret: response only, never audit/log
        out->set_changes_physical_console(started->changesPhysicalConsole);
        ::explicit_bzero(started->oneTimePassword.data(), started->oneTimePassword.size());
        audit.set("projection_id", started->id.toString());
        audit.set("negotiated_mode", projection::toString(started->negotiatedMode));
        return finish("projection.start");
    }

    if (req.has_stop_projection()) {
        const auto& sp = req.stop_projection();
        const bool destroy = sp.destroy_virtual_output();
        const char* op = destroy ? "projection.destroy" : "projection.stop";
        audit.set("projection_id", sanitise(sp.projection_id()));
        if (!requireScope(pb::SCOPE_VIRTUAL_DESKTOP_PROJECT))
            return finish(op);
        // Removing an output closes its applications: a stronger grant than control (§31.3).
        if (destroy && !requireScope(pb::SCOPE_VIRTUAL_OUTPUT_MANAGE))
            return finish(op);
        const auto pid = ProjectionId::parse(sp.projection_id());
        if (!pid) {
            resp = reply(pb::STATUS_INVALID_ARGUMENT, "projection_id must be a UUID");
            return finish(op);
        }
        if (auto st = projection_->stop(fp, *pid, destroy); !st) {
            resp = replyError(st.error());
            return finish(op);
        }
        resp = reply(pb::STATUS_OK);
        resp.mutable_stop_projection();
        return finish(op);
    }

    if (req.has_projection_status()) {
        if (!requireScope(pb::SCOPE_VIRTUAL_DESKTOP_PROJECT))
            return finish("projection.status");
        const auto snap = projection_->status(fp, req.projection_status().after_seq());
        resp = reply(pb::STATUS_OK);
        auto* out = resp.mutable_projection_status();
        for (const auto& p : snap.projections) {
            auto* m = out->add_projections();
            m->set_projection_id(p.id.toString());
            m->set_source_id(p.source.toString());
            m->set_state(static_cast<pb::ProjectionLifecycle>(p.state));
            m->set_reason(p.reason);
            m->set_mode(static_cast<pb::ProjectionMode>(p.mode));
            setSize(m->mutable_size(), p.size);
            m->set_open_tunnels(p.openTunnels);
        }
        for (const auto& e : snap.events) {
            auto* m = out->add_events();
            m->set_seq(e.seq);
            m->set_unix_ms(e.unixMs);
            m->set_projection_id(e.projection.toString());
            m->set_kind(static_cast<pb::ProjectionEventKind>(e.kind));
            m->set_reason(e.reason);
        }
        out->set_last_seq(snap.lastSeq);
        return finish("projection.status");
    }

    if (req.has_open_tunnel()) {
        const auto& ot = req.open_tunnel();
        // The ONLY targets: the caller's own live projection, or the configured seamless agent.
        // There is no way to name a host or port, so this can never act as a proxy.
        const bool toProjection = ot.target_case() == pb::OpenTunnelRequest::kProjectionId;
        const bool toSeamless = ot.target_case() == pb::OpenTunnelRequest::kSeamlessAgent && ot.seamless_agent();
        audit.set("target", toProjection ? "projection" : toSeamless ? "seamless" : "invalid");
        if (!toProjection && !toSeamless) {
            resp = reply(pb::STATUS_INVALID_ARGUMENT,
                         "tunnel target must be one of this controller's projections or the seamless agent");
            return finish("tunnel.open");
        }
        const int scope = toProjection ? pb::SCOPE_VIRTUAL_DESKTOP_PROJECT : pb::SCOPE_SEAMLESS_WINDOWS;
        if (!requireScope(scope))
            return finish("tunnel.open");
        std::optional<ProjectionId> pid;
        if (toProjection) {
            audit.set("projection_id", sanitise(ot.projection_id()));
            pid = ProjectionId::parse(ot.projection_id());
            if (!pid) {
                resp = reply(pb::STATUS_INVALID_ARGUMENT, "projection_id must be a UUID");
                return finish("tunnel.open");
            }
        } else if (config_.seamlessAgentUnixSocket.empty() && config_.seamlessAgentTcpPort == 0) {
            resp =
                reply(pb::STATUS_UNSUPPORTED, "no seamless agent is configured on this companion (config: seamless)");
            return finish("tunnel.open");
        }
        {
            std::lock_guard lock(mutex_);
            if (tunnels_ >= config_.maxTunnels) {
                resp = reply(pb::STATUS_RATE_LIMITED, "too many open tunnels");
                return finish("tunnel.open");
            }
            ++tunnels_;  // reserved; released below on failure or by runTunnel()
        }
        int fd = -1;
        std::shared_ptr<std::atomic<bool>> live;
        if (toProjection) {
            auto grant = projection_->openTunnel(fp, *pid);
            if (!grant) {
                std::lock_guard lock(mutex_);
                --tunnels_;
                resp = replyError(grant.error());
                return finish("tunnel.open");
            }
            live = grant->live;
            fd = connectLoopbackTcp(grant->loopbackPort);
            if (fd < 0)
                projection_->tunnelClosed(*pid, true);
        } else {
            fd = !config_.seamlessAgentUnixSocket.empty() ? connectUnix(config_.seamlessAgentUnixSocket)
                                                          : connectLoopbackTcp(config_.seamlessAgentTcpPort);
        }
        if (fd < 0) {
            std::lock_guard lock(mutex_);
            --tunnels_;
            resp = reply(pb::STATUS_UNAVAILABLE, toProjection ? "projection transport is not reachable"
                                                              : "seamless agent is not running or busy");
            return finish("tunnel.open");
        }
        std::uint8_t raw[8] = {};
        (void)tls::randomBytes(raw);
        tunnel.targetFd = fd;
        tunnel.id = tls::toHex(raw);
        tunnel.kind = toProjection ? "projection" : "seamless";
        tunnel.fingerprint = fp;
        tunnel.scope = scope;
        tunnel.projection = pid;
        tunnel.live = std::move(live);
        audit.set("tunnel_id", tunnel.id);
        resp = reply(pb::STATUS_OK);
        resp.mutable_open_tunnel()->set_tunnel_id(tunnel.id);
        return finish("tunnel.open");
    }

    if (req.has_start_stream()) {
        if (!requireScope(pb::SCOPE_STREAM))
            return finish("stream.start");
        std::string detail;
        serveStartStream(req.start_stream(), conn, fp, stream_.get(), resp, detail);
        if (!detail.empty())
            audit.set("stream", detail);
        return finish("stream.start");
    }

    if (req.has_scoped()) {
        const int scope = req.scoped().scope();
        audit.set("scope", scopeName(scope));
        // Every implemented scope has dedicated messages; there is no generic operation. Never fake success.
        resp = reply(pb::STATUS_UNSUPPORTED, std::string("no generic operation for scope: ") + scopeName(scope));
        return finish("scoped");
    }

    if (!req.has_wake()) {
        resp = reply(pb::STATUS_UNSUPPORTED, "unknown request");
        return finish("other");
    }

    const auto& w = req.wake();
    audit.set("endpoint_id", sanitise(w.endpoint_id()));
    if (!controller->has(pb::SCOPE_RELAY_WAKE)) {
        resp = reply(pb::STATUS_PERMISSION_DENIED, "scope relay.wake not granted");
        return finish("wake");
    }
    if (w.mac().size() != 6 || w.nonce().size() != 16) {
        resp = reply(pb::STATUS_INVALID_ARGUMENT, "mac must be 6 bytes and nonce 16 bytes");
        return finish("wake");
    }
    wol::MacAddress mac;
    std::copy(w.mac().begin(), w.mac().end(), mac.bytes.begin());
    audit.set("mac", mac.toString());

    // Freshness: short expiry + bounded clock skew.
    const std::int64_t window = config_.freshnessWindow.count();
    const std::int64_t issued = w.issued_at_unix_ms(), expires = w.expires_at_unix_ms();
    if (issued > now + window || issued < now - window || expires <= now || expires < issued ||
        expires - issued > 2 * window) {
        resp = reply(pb::STATUS_EXPIRED, "request timestamp outside the freshness window");
        return finish("wake");
    }

    {
        std::lock_guard lock(mutex_);
        // Replay protection: every fresh nonce is remembered for as long as it could be accepted.
        std::erase_if(seenNonces_, [&](const auto& kv) { return kv.second < now; });
        const std::string key = fp + w.nonce();
        if (seenNonces_.contains(key)) {
            resp = reply(pb::STATUS_REPLAYED, "nonce already used");
            return finish("wake");
        }
        if (seenNonces_.size() >= 10'000) {
            resp = reply(pb::STATUS_RATE_LIMITED, "replay cache full");
            return finish("wake");
        }
        seenNonces_[key] = std::max(expires, now) + window;

        // Allow-list: the relay only ever wakes pre-approved MACs.
        const bool allowed =
            std::ranges::any_of(config_.allowed, [&](const AllowedEndpoint& a) { return a.mac == mac; });
        if (!allowed) {
            resp = reply(pb::STATUS_MAC_NOT_ALLOWED, "MAC address is not approved on this relay");
            return finish("wake");
        }

        // Rate limit (sliding 60 s window), per controller and global.
        auto prune = [&](std::deque<std::int64_t>& q) {
            while (!q.empty() && q.front() <= now - 60'000)
                q.pop_front();
        };
        auto& mine = wakeTimes_[fp];
        prune(mine);
        prune(wakeTimesGlobal_);
        if (static_cast<int>(mine.size()) >= config_.maxWakesPerMinute ||
            static_cast<int>(wakeTimesGlobal_.size()) >= config_.maxWakesPerMinuteGlobal) {
            resp = reply(pb::STATUS_RATE_LIMITED, "wake rate limit exceeded");
            return finish("wake");
        }
        mine.push_back(now);
        wakeTimesGlobal_.push_back(now);
    }

    wol::WakeRequest wr;
    wr.mac = mac;
    wr.ports = config_.wakePorts;
    wr.interfaceName = config_.wakeInterface;
    wr.interfaceBroadcasts = config_.interfaceBroadcasts;
    wr.limitedBroadcast = config_.limitedBroadcast;
    wr.extraAddresses = config_.wakeAddresses;
    wr.explicitTargets = config_.explicitTargets;
    wr.burst = config_.burst;
    auto emission = wol::sendWake(wr);
    if (!emission) {
        audit.set("packets_sent", std::int64_t{0});
        resp = reply(pb::STATUS_EMISSION_FAILED, emission.error().message);
        return finish("wake");
    }
    audit.set("packets_sent", std::int64_t{emission->packetsSent});
    audit.set("packets_failed", std::int64_t{emission->packetsFailed});
    resp = reply(pb::STATUS_OK, "packets emitted; this is not proof the endpoint woke");
    auto* out = resp.mutable_wake();
    out->set_packets_sent(static_cast<std::uint32_t>(emission->packetsSent));
    out->set_packets_failed(static_cast<std::uint32_t>(emission->packetsFailed));
    out->set_targets(static_cast<std::uint32_t>(emission->targets.size()));
    return finish("wake");
}

}  // namespace remotewm::companion
