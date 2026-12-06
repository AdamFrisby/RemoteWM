// Wake-on-LAN (direct and relay), reachability probing and relay enrolment (design §18).
// All blocking work (UDP bursts, TCP probes, relay TLS calls) runs on network::AsyncRunner;
// results are marshalled back to the core loop.
#include <QPointer>
#include <QSysInfo>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/network/probe.h"
#include "remotewm/vault/secure_buffer.h"
#include "remotewm/wol/sender.h"

namespace remotewm::core {

using session::SessionEvent;
using session::SessionState;
namespace {
const char* kLog = "core.wake";

v1::ErrorCode protoCode(ErrorCode c) {
    return static_cast<v1::ErrorCode>(static_cast<int>(c) + 1);
}

}  // namespace

Status Core::runAsync(std::function<void()> work, std::function<void()> done) {
    if (!runner_)
        return fail(ErrorCode::Unavailable, "core is stopping");
    QPointer<Core> self(this);
    return runner_->post([self, work = std::move(work), done = std::move(done)]() mutable {
        work();
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, done = std::move(done)] {
                if (self && !self->stopped_)
                    done();
            },
            Qt::QueuedConnection);
    });
}

// ---------------- wake ----------------

// Where reachability is probed. Simulated (PROTOCOL_FAKE) endpoints have nothing to probe
// unless the profile names a local stand-in port (`mock.probe_port`, tests).
bool Core::probeTarget(const v1::Endpoint& e, const v1::ConnectionProfile& p, std::string* host,
                       std::uint16_t* port) const {
    if (p.protocol() == v1::PROTOCOL_FAKE) {
        auto it = p.protocol_options().find("mock.probe_port");
        if (it == p.protocol_options().end())
            return false;
        const int n = std::atoi(it->second.c_str());
        if (n <= 0 || n > 65535)
            return false;
        *host = "127.0.0.1";
        *port = static_cast<std::uint16_t>(n);
        return true;
    }
    auto t = targetOf(e, p);
    *host = t.first;
    *port = t.second;
    return !host->empty();
}

void Core::wakeFailed(const std::string& sessionKey, v1::ErrorCode code, const std::string& message) {
    auto* sp = sessionByKey(sessionKey);
    if (!sp || sp->sm.state() != SessionState::Waking)
        return;
    sp->lastError.set_code(code);
    sp->lastError.set_message(message);
    count("wake_failures");
    log::warn(kLog, "wake.failed", {{"session", sp->id.toString()}, {"code", v1::ErrorCode_Name(code)}});
    forceOffline(*sp);
    notify("error", "Wake failed: " + message, sp->endpointKey);
    publishSession(*sp);
    publishEndpoint(sp->endpointKey);
}

void Core::wakeEmitted(const std::string& sessionKey, const char* mechanism, int packets, int timeoutS) {
    auto* sp = sessionByKey(sessionKey);
    if (!sp || sp->sm.state() != SessionState::Waking)
        return;
    // Packets left the controller / relay; that says nothing about the endpoint being awake (WOL-002).
    audit(storage::AuditEventType::EndpointWake, "endpoint.wake_sent", sp->endpointKey, sp->key,
          {{"mechanism", mechanism}, {"byte_count", std::to_string(packets)}});
    count("wake_packets_sent", packets);
    count(std::string("wake_emitted_") + mechanism);
    applyEvent(*sp, SessionEvent::WakePacketSent);
    sp->wakeDeadlineMs = uptime_.elapsed() + qint64{timeoutS} * 1000;
    sp->wakeTimer->start(options_.wakeProbeIntervalMs);
    publishSession(*sp);
    probeTick(*sp);
}

Status Core::wake(const v1::Endpoint& e, ResultMap* result) {
    if (!e.has_wake_on_lan() || e.wake_on_lan().mac_address().empty())
        return fail(ErrorCode::InvalidArgument, "endpoint has no Wake-on-LAN configuration");
    const auto& w = e.wake_on_lan();
    auto mac = wol::MacAddress::parse(w.mac_address());
    if (!mac)
        return std::unexpected(mac.error());
    const bool viaRelay = !w.relay_id().empty() || !w.relay_address().empty();
    CompanionView relay;
    if (viaRelay) {
        if (!companions_)
            return fail(ErrorCode::Unavailable, "relay wake unavailable: " + companionsError_);
        std::string why;
        const auto r = relayFor(w, &why);
        if (!r)
            return fail(ErrorCode::NotFound, "relay wake unavailable: " + why);
        relay = *r;
        if (!relay.record.has(companion_client::Scope::RelayWake))
            return fail(ErrorCode::PermissionDenied,
                        "relay '" + relay.name +
                            "' did not grant this controller the relay.wake scope; re-enrol with "
                            "`remotewm-companion enrol-code --scopes health,relay.wake`");
    }
    auto sr = ensureSession(e);
    if (!sr)
        return std::unexpected(sr.error());
    SessionRt& s = **sr;
    if (s.sm.state() != SessionState::Offline)
        return fail(ErrorCode::AlreadyExists, "session is already active");
    s.userStopped = false;
    s.sched.reset();
    s.lastError.Clear();
    applyEvent(s, SessionEvent::WakeRequested);
    publishSession(s);
    publishEndpoint(s.endpointKey);

    const int timeoutS = w.wake_timeout_s() ? static_cast<int>(std::min<std::uint32_t>(w.wake_timeout_s(), 3600))
                                            : options_.defaultWakeTimeoutS;
    const std::string key = s.key;
    Status posted;
    if (viaRelay) {
        struct Job {
            companion_client::Client client;
            std::string endpointId;
            wol::MacAddress mac;
            Result<companion_client::WakeEmission> result = fail(ErrorCode::Cancelled, "not run");
        };
        auto job = std::make_shared<Job>(Job{companionClient(relay, options_.relayTimeoutMs), {}, {}});
        job->mac = *mac;
        job->endpointId = persist::idFromBytes<EndpointId>(e.id()).toString();
        const std::string relayName = relay.name;
        posted = runAsync(
            [job] {
                companion_client::WakeOptions o;
                o.endpointId = job->endpointId;
                job->result = job->client.wake(job->mac, o);
            },
            [this, job, key, relayName, timeoutS] {
                if (!job->result) {
                    wakeFailed(key, protoCode(job->result.error().code),
                               "relay '" + relayName +
                                   "' rejected or could not serve the wake request: " + job->result.error().message);
                    return;
                }
                if (job->result->packetsSent == 0) {
                    wakeFailed(key, v1::ERROR_CODE_IO_ERROR,
                               "relay '" + relayName + "' could not emit any wake packet");
                    return;
                }
                wakeEmitted(key, "relay", static_cast<int>(job->result->packetsSent), timeoutS);
            });
    } else {
        wol::WakeRequest req;
        req.mac = *mac;
        if (w.port() != 0 && w.port() <= 65535)
            req.ports = {static_cast<std::uint16_t>(w.port())};
        if (!w.broadcast_address().empty())
            req.extraAddresses.push_back(w.broadcast_address());
        auto report = std::make_shared<Result<wol::PacketEmissionReport>>(fail(ErrorCode::Cancelled, "not run"));
        posted = runAsync([req, report] { *report = wol::sendWake(req); },
                          [this, report, key, timeoutS] {
                              if (!*report || !(*report)->anyPacketSent()) {
                                  wakeFailed(key, v1::ERROR_CODE_IO_ERROR,
                                             *report ? "no wake packet could be sent" : report->error().message);
                                  return;
                              }
                              wakeEmitted(key, "direct", (*report)->packetsSent, timeoutS);
                          });
    }
    if (!posted) {
        wakeFailed(key, protoCode(posted.error().code), posted.error().message);
        return posted;
    }
    (*result)["status"] = "wake_requested";
    (*result)["mechanism"] = viaRelay ? "relay" : "direct";
    if (viaRelay)
        (*result)["relay"] = relay.name;
    (*result)["note"] = "packet emission is not proof the endpoint is awake; watch the session state";
    (*result)["session"] = s.id.toString();
    return {};
}

void Core::probeTick(SessionRt& s) {
    if (s.sm.state() != SessionState::Probing || s.workerLive) {
        s.wakeTimer->stop();
        return;
    }
    if (uptime_.elapsed() > s.wakeDeadlineMs) {
        s.wakeTimer->stop();
        applyEvent(s, SessionEvent::ProbeTimeout);
        s.lastError.set_code(v1::ERROR_CODE_TIMEOUT);
        s.lastError.set_message("endpoint did not become reachable after wake");
        count("wake_timeouts");
        publishSession(s);
        publishEndpoint(s.endpointKey);
        return;
    }
    auto eit = endpoints_.find(s.endpointKey);
    if (eit == endpoints_.end())
        return;
    std::string host;
    std::uint16_t port = 0;
    if (!probeTarget(eit->second, s.profile, &host, &port)) {  // simulated endpoint: nothing to probe
        s.wakeTimer->stop();
        beginAttempt(s);
        return;
    }
    if (s.probeInFlight)
        return;
    s.probeInFlight = true;
    const std::string key = s.key;
    auto ok = std::make_shared<bool>(false);
    auto st = runAsync(
        [host, port, ok] {
            network::ProbeOptions po;
            po.timeout = std::chrono::milliseconds(1000);
            auto r = network::tcpProbe(host, port, po);
            *ok = r && r->serviceReachable();
        },
        [this, key, ok] {
            auto* sp = sessionByKey(key);
            if (!sp)
                return;
            sp->probeInFlight = false;
            count("wake_probes");
            if (!*ok || sp->sm.state() != SessionState::Probing || sp->workerLive)
                return;
            sp->wakeTimer->stop();
            count("wake_completed");
            beginAttempt(*sp);
        });
    if (!st)
        s.probeInFlight = false;
}

// Policy-driven connect (workspace activation, morning restore): connect when the endpoint
// answers, wake it first when it has a wake profile and does not (§11.1 step 4). Never blocks.
void Core::autoConnect(const v1::Endpoint& e) {
    auto sr = ensureSession(e);
    if (!sr)
        return;
    SessionRt& s = **sr;
    if (s.sm.state() != SessionState::Offline || s.autoProbe)
        return;
    std::string host;
    std::uint16_t port = 0;
    const bool canWake = e.has_wake_on_lan() && !e.wake_on_lan().mac_address().empty();
    if (!canWake || !probeTarget(e, s.profile, &host, &port)) {
        (void)connectEndpoint(e, false);
        return;
    }
    s.autoProbe = true;
    const std::string key = s.key, endpointKey = e.id();
    auto ok = std::make_shared<bool>(false);
    const int timeoutMs = options_.autoWakeProbeMs;
    auto st = runAsync(
        [host, port, ok, timeoutMs] {
            network::ProbeOptions po;
            po.timeout = std::chrono::milliseconds(timeoutMs);
            auto r = network::tcpProbe(host, port, po);
            *ok = r && r->serviceReachable();
        },
        [this, key, endpointKey, ok] {
            auto* sp = sessionByKey(key);
            auto eit = endpoints_.find(endpointKey);
            if (!sp || eit == endpoints_.end())
                return;
            sp->autoProbe = false;
            if (sp->sm.state() != SessionState::Offline || sp->userDisconnected || shieldActive())
                return;
            if (*ok) {
                (void)connectEndpoint(eit->second, false);
                return;
            }
            count("auto_wakes");
            google::protobuf::Map<std::string, std::string> ignored;
            if (auto w = wake(eit->second, &ignored); !w) {
                sp->lastError.set_code(protoCode(w.error().code));
                sp->lastError.set_message("endpoint is not reachable and could not be woken: " + w.error().message);
                publishSession(*sp);
            }
        });
    if (!st) {
        s.autoProbe = false;
        (void)connectEndpoint(e, false);
    }
}

}  // namespace remotewm::core
