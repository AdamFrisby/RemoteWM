#include <algorithm>
#include <cerrno>
#include <cstring>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "companion.pb.h"
#include "relay.h"
#include "rws/base/log.h"

namespace rws::companion {
namespace pb = rws::companion::v1;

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

}  // namespace

RelayServer::RelayServer(RelayConfig config, StateStore& store, NowFn now)
    : config_(std::move(config)), store_(store), now_(now ? std::move(now) : NowFn(systemNowMs)) {}

RelayServer::~RelayServer() { stop(); }

Result<std::uint16_t> RelayServer::start() {
    if (auto s = config_.validate(); !s) return std::unexpected(s.error());
    auto ctx = tls::Context::create(store_.identity(), true);
    if (!ctx) return std::unexpected(ctx.error());
    ctx_ = *ctx;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.port);
    if (::inet_pton(AF_INET, config_.listenAddress.c_str(), &addr.sin_addr) != 1)
        return fail(ErrorCode::InvalidArgument, "listen_address must be a numeric IPv4 address");
    listenFd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listenFd_ < 0) return fail(ErrorCode::IoError, "socket failed");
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
    log::info("companion", "relay.listening", {{"address", config_.listenAddress}, {"port", port},
                                                {"allowed_endpoints", config_.allowed.size()}});
    return port;
}

void RelayServer::stop() {
    stopping_ = true;
    if (acceptThread_.joinable()) acceptThread_.join();
    if (listenFd_ >= 0) {
        ::close(listenFd_);
        listenFd_ = -1;
    }
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [this] { return active_ == 0; });
}

void RelayServer::acceptLoop() {
    while (!stopping_) {
        pollfd p{listenFd_, POLLIN, 0};
        if (::poll(&p, 1, 100) <= 0) continue;
        sockaddr_in peer{};
        socklen_t len = sizeof peer;
        int fd = ::accept4(listenFd_, reinterpret_cast<sockaddr*>(&peer), &len, SOCK_CLOEXEC);
        if (fd < 0) continue;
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
        if (!frame) return;
        if (!tls::writeFrame(**conn, handle(*frame, **conn, peerAddress))) return;
    }
}

std::string RelayServer::handle(const std::string& bytes, tls::Connection& conn, const std::string& peerAddress) {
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
        log::info("companion", "audit.request", {{"op", op}, {"result", pb::StatusCode_Name(resp.status())},
                                                  {"controller_fp", fp.substr(0, 16)}, {"peer", peerAddress}});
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
        auto c = store_.completeEnrolment(*exporter, e.proof(), fp, sanitise(e.controller_name()), now, serverProof);
        if (!c) {
            resp = reply(c.error().code == ErrorCode::Unauthenticated ? pb::STATUS_UNAUTHENTICATED : pb::STATUS_INTERNAL,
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
        for (int s : controller->scopes) h->add_granted_scopes(static_cast<pb::Scope>(s));
        h->add_implemented_scopes(pb::SCOPE_HEALTH_READ);
        h->add_implemented_scopes(pb::SCOPE_RELAY_WAKE);
        return finish("health");
    }

    if (req.has_scoped()) {
        const int scope = req.scoped().scope();
        audit.set("scope", scopeName(scope));
        // Only health and relay.wake exist, and both have dedicated messages. Never fake success.
        resp = reply(pb::STATUS_UNSUPPORTED, std::string("scope not implemented by this companion: ") + scopeName(scope));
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
    if (issued > now + window || issued < now - window || expires <= now || expires < issued || expires - issued > 2 * window) {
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
        const bool allowed = std::ranges::any_of(config_.allowed, [&](const AllowedEndpoint& a) { return a.mac == mac; });
        if (!allowed) {
            resp = reply(pb::STATUS_MAC_NOT_ALLOWED, "MAC address is not approved on this relay");
            return finish("wake");
        }

        // Rate limit (sliding 60 s window), per controller and global.
        auto prune = [&](std::deque<std::int64_t>& q) {
            while (!q.empty() && q.front() <= now - 60'000) q.pop_front();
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

}  // namespace rws::companion
