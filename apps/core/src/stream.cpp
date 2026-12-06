// RemoteWM native low-latency stream (ADR 0013) as a connection type of remotewm-core.
//
// Selection: an endpoint whose companion (remotewm-companion / remotewm-host) granted this controller scope `stream`
// shows its desktop through the stream, unless the profile says `stream=off` (or `desktop_session=off`: no desktop at
// all). Each attempt:
//   1. arms a session on the companion over the pinned mTLS channel (companion_client::Client::startStream); both
//      ends derive the session secret from that TLS connection's exporter ("EXPORTER-remotewm-stream-v1", context =
//      a fresh random stream session id), so no secret is ever sent, logged or put on a command line;
//   2. runs remotewm-stream-worker like any other worker (PROTOCOL_REMOTEWM_STREAM): Connect names the companion's host
//   and
//      the sender's UDP port; the worker asks for the secret with AuthenticationRequested(PASSWORD) and gets it
//      over the one-shot credential descriptor (never inline);
//   3. frames / cursor reach the shell through the ordinary sealed-memfd ring, CursorChanged and the local cursor.
// Fallback: anything that fails before the stream is up (companion refusal or timeout, sender start, handshake,
// worker crash, Options::streamConnectTimeoutMs) switches THIS connection to the profile's own transport (RDP /
// VNC, or the agent-only tier-1 path) immediately and without user action; the reason is shown in the endpoint's
// status (display_transport_detail) and a notification. The stream is tried again at the next explicit connect.
#include <QCoreApplication>
#include <QFileInfo>
#include <QPointer>
#include <QTimer>

#include "core.h"
#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"
#include "worker_sandbox.h"

namespace remotewm::core {

using session::SessionEvent;
using session::SessionState;
namespace cc = remotewm::companion_client;

namespace {
const char* kLog = "core.stream";

std::string opt(const v1::ConnectionProfile& p, const char* key) {
    auto it = p.protocol_options().find(key);
    return it == p.protocol_options().end() ? std::string() : it->second;
}
std::string printable(const std::string& in, std::size_t max = 200) {
    std::string out;
    for (unsigned char c : in) {
        if (out.size() >= max)
            break;
        if (c >= 0x20 && c != 0x7f)
            out.push_back(static_cast<char>(c));
    }
    return out;
}
const char* protocolLabel(v1::Protocol p) {
    switch (p) {
        case v1::PROTOCOL_RDP:
            return "RDP";
        case v1::PROTOCOL_VNC:
            return "VNC";
        case v1::PROTOCOL_COMPANION_RFB:
            return "projection RFB";
        case v1::PROTOCOL_REMOTEWM_STREAM:
            return "RemoteWM stream";
        case v1::PROTOCOL_FAKE:
            return "mock";
        default:
            return "agent only";
    }
}
bool attempting(SessionState st) {
    return st == SessionState::Probing || st == SessionState::Reconnecting || st == SessionState::Authenticating ||
           st == SessionState::Connecting;
}
}  // namespace

bool Core::streamWantedFor(const v1::Endpoint& e, const v1::ConnectionProfile& p, std::string* why) const {
    auto no = [&](const char* reason) {
        if (why)
            *why = reason;
        return false;
    };
    if (opt(p, "stream") == "off")
        return no("disabled by the connection profile (stream=off)");
    if (opt(p, "desktop_session") == "off")
        return no("the profile shows no desktop (desktop_session=off)");
    const auto comp = companionForEndpoint(e.id());
    if (!comp || !companions_)
        return no("no companion / remotewm-host enrolled for this endpoint");
    if (!comp->record.has(cc::Scope::Stream))
        return no("the endpoint's companion did not grant scope stream (re-enrol with --scopes ...,stream)");
    const QString dir = options_.workerDir.isEmpty() ? QCoreApplication::applicationDirPath() : options_.workerDir;
    if (!QFileInfo(workerExecutablePath(dir, "remotewm-stream-worker")).isExecutable())
        return no("remotewm-stream-worker is not installed next to remotewm-core");
    if (why)
        why->clear();
    return true;
}

void Core::beginStreamAttempt(SessionRt& s) {
    const auto comp = companionForEndpoint(s.endpointKey);
    if (!comp || !companions_) {
        if (!streamFallback(s, "no companion for this endpoint"))
            forceOffline(s);
        return;
    }
    if (!s.streamActive) {
        s.streamFallbackProtocol = s.profile.protocol();
        if (s.worker || s.proc)
            teardownWorker(s, false);  // a worker of another protocol cannot be reused
    }
    s.streamActive = true;
    s.profile.set_protocol(v1::PROTOCOL_REMOTEWM_STREAM);
    s.streamState = "starting";
    s.streamDetail = "arming a stream session on " + printable(comp->name, 64);
    s.streamSecret.reset();
    const std::uint64_t epoch = ++s.streamEpoch;
    const std::string key = s.key;
    count("stream_attempts");
    log::info(kLog, "stream.attempt", {{"session", s.id.toString()}, {"companion", comp->name}});
    publishEndpoint(s.endpointKey);

    // Deadline for the whole attempt (companion call + sender start + handshake); then the profile's transport.
    QTimer::singleShot(std::max(500, options_.streamConnectTimeoutMs), this, [this, key, epoch] {
        auto* sp = sessionByKey(key);
        if (!sp || sp->streamEpoch != epoch || !sp->streamActive || sp->streamState == "connected")
            return;
        if (!attempting(sp->sm.state()))
            return;
        count("stream_timeouts");
        streamFallback(
            *sp, "the stream did not come up within " + std::to_string(options_.streamConnectTimeoutMs / 1000) + " s");
    });

    struct Job {
        cc::Client client;
        cc::StartStreamRequest req;
        Result<cc::StartedStream> result = fail(ErrorCode::Cancelled, "not run");
    };
    auto job = std::make_shared<Job>(
        Job{companionClient(*comp, options_.relayTimeoutMs), {}, fail(ErrorCode::Cancelled, "not run")});
    job->req.sessionId = SessionId::generate();
    job->req.codec = opt(s.profile, "stream.codec");
    if (const std::string f = opt(s.profile, "stream.max_fps"); !f.empty())
        job->req.maxFps = static_cast<std::uint32_t>(std::atoi(f.c_str()));
    const std::string host = comp->record.address.host;
    auto posted = runAsync(
        [job] { job->result = job->client.startStream(job->req); },
        [this, job, key, epoch, host] {
            auto* sp = sessionByKey(key);
            if (!sp || sp->streamEpoch != epoch || !sp->streamActive || !attempting(sp->sm.state()))
                return;
            if (!job->result) {
                count("stream_companion_failures");
                streamFallback(*sp, "companion: " + printable(job->result.error().message));
                return;
            }
            auto& started = *job->result;
            auto secret = vault::SecureBuffer::copyFrom(
                {reinterpret_cast<const std::uint8_t*>(started.sessionSecret.view().data()),
                 started.sessionSecret.size()});
            started.sessionSecret.wipe();
            if (!secret || secret->size() != 32) {
                streamFallback(*sp, "no session secret");
                return;
            }
            sp->streamSecret = std::move(*secret);
            sp->streamHost = host;
            sp->streamPort = started.udpPort;
            sp->streamState = "connecting";
            sp->streamDetail = "udp, " + printable(started.codec, 32) + ", " + printable(started.capture, 64) + ", " +
                               std::to_string(started.width) + "x" + std::to_string(started.height);
            log::info(
                kLog, "stream.armed",
                {{"session", sp->id.toString()}, {"port", started.udpPort}, {"codec", printable(started.codec, 32)}});
            if (sp->worker && sp->helloOk && sp->workerLive) {
                sendConnect(*sp);
            } else if (auto st = launchWorker(*sp); !st) {
                streamFallback(*sp, "cannot start remotewm-stream-worker: " + st.error().message);
                return;
            }
            publishEndpoint(sp->endpointKey);
        });
    if (!posted)
        streamFallback(s, "core is busy");
}

bool Core::streamKeepsRetrying(const SessionRt& s) const {
    return s.streamActive && s.streamEverUp && !s.userStopped && s.sm.state() == SessionState::Reconnecting;
}

bool Core::streamFallback(SessionRt& s, const std::string& why) {
    if (!s.streamActive || s.userStopped)
        return false;
    const SessionState st = s.sm.state();
    if (!attempting(st))
        return false;              // connected: the reconnect policy decides; offline: nothing to do
    if (streamKeepsRetrying(s)) {  // ADR 0014: see onTransportDown; the reconnect policy retries the stream
        v1::Error err;
        err.set_code(v1::ERROR_CODE_UNAVAILABLE);
        err.set_message("RemoteWM stream: " + printable(why, 200));
        onTransportDown(s, err, true, false);
        return true;
    }
    ++s.streamEpoch;
    s.streamSecret.reset();
    teardownWorker(s, false);
    dropSurfaces(s);
    s.streamActive = false;
    s.profile.set_protocol(s.streamFallbackProtocol);
    s.streamState = "fallback";
    s.streamDetail = printable(why, 240);
    ++s.streamFallbacks;
    count("stream_fallbacks");
    auto eit = endpoints_.find(s.endpointKey);
    const bool agent = eit != endpoints_.end() && agentOnlyFor(eit->second, s.profile, s.desktopRequested);
    const bool transport = agent || s.profile.protocol() != v1::PROTOCOL_UNSPECIFIED;
    log::warn(kLog, "stream.fallback",
              {{"session", s.id.toString()}, {"to", protocolLabel(s.profile.protocol())}, {"reason", s.streamDetail}});
    const std::string name =
        eit != endpoints_.end() ? eit->second.display_name().substr(0, 80) : std::string("the endpoint");
    if (!transport) {
        notify("warning",
               "RemoteWM stream to " + name + " failed (" + s.streamDetail +
                   ") and there is no RDP/VNC profile to fall back to",
               s.endpointKey);
        s.lastError.set_code(v1::ERROR_CODE_UNAVAILABLE);
        s.lastError.set_message("RemoteWM stream failed: " + s.streamDetail);
        forceOffline(s);
        publishSession(s);
        publishEndpoint(s.endpointKey);
        return true;
    }
    notify("info",
           "RemoteWM stream to " + name + " unavailable (" + s.streamDetail + "); using " +
               (agent ? std::string("the remotewm-host windows") : std::string(protocolLabel(s.profile.protocol()))),
           s.endpointKey);
    s.agentOnly = agent;
    s.attemptWatchdog->start(options_.attemptTimeoutMs);  // the fallback gets a full attempt budget of its own
    beginAttempt(s);
    publishSession(s);
    publishEndpoint(s.endpointKey);
    return true;
}

void Core::streamAuth(SessionRt& s, const v1::AuthenticationRequested& req) {
    if (s.sm.state() == SessionState::Probing)
        applyEvent(s, SessionEvent::EndpointReachable);
    if (req.previous_attempt_failed() || !s.streamSecret || req.kind() != v1::CREDENTIAL_KIND_PASSWORD) {
        if (!streamFallback(s, "the stream session secret was refused")) {
            teardownWorker(s, false);
            dropSurfaces(s);
        }
        return;
    }
    v1::CoreToWorker m;
    auto* pc = m.mutable_provide_credential();
    pc->set_request_id(req.request_id());
    pc->set_kind(req.kind());
    vault::SecureBuffer secret = std::move(*s.streamSecret);
    s.streamSecret.reset();
    if (sendCredentialToWorker(s, m, std::move(secret)))
        count("stream_secrets_delivered");
    s.streamState = "connecting";
}

void Core::streamConnected(SessionRt& s) {
    if (!s.streamActive)
        return;
    s.streamState = "connected";
    s.streamEverUp = true;
    count("stream_connected");
    log::info(kLog, "stream.connected", {{"session", s.id.toString()}, {"detail", s.streamDetail}});
}

void Core::adjustConnectForStream(SessionRt& s, v1::Connect* c) {
    if (!s.streamActive)
        return;
    c->set_host(s.streamHost);
    c->set_port(s.streamPort);
    auto* o = c->mutable_protocol_options();
    (*o)["stream.transport"] = "udp";  // the session secret comes from core, never from a file named by the profile
    o->erase("stream.psk_file");
    o->erase("stream.cert");
    o->erase("stream.key");
    c->set_username({});
    c->set_domain({});
    c->set_gateway_host({});
}

// ---------------------------------------------------------------- ADR 0014: lock / logon screen in the stream

std::string Core::consoleStateOf(const v1::RemoteSessionLocked& m) {
    const std::string& c = m.console_state();
    if (c == "user" || c == "locked" || c == "logon" || c == "secure_desktop" || c == "withheld")
        return c;
    return {};  // unknown (old worker / RDP / VNC): only `locked` is known
}

// The endpoint's console changed. Audited (metadata only), announced once per change into a non-user state, and on
// the way back to the user's desktop the seamless tunnel is re-opened at once: after a sign-in the user's remotewm-host
// starts within seconds and its windows should not wait for the agent backoff.
void Core::remoteConsoleChanged(SessionRt& s, const std::string& before) {
    const std::string& now = s.remoteConsole;
    count("remote_console_changes");
    audit(storage::AuditEventType::RemoteConsole, "remote_console." + (now.empty() ? std::string("unknown") : now),
          s.endpointKey, s.key, {{"from", before.empty() ? std::string("unknown") : before}});
    log::info(kLog, "remote_console", {{"session", s.id.toString()}, {"from", before}, {"to", now}});
    auto eit = endpoints_.find(s.endpointKey);
    const std::string name =
        eit != endpoints_.end() ? eit->second.display_name().substr(0, 80) : std::string("The endpoint");
    if (now == "logon")
        notify("info", name + " is at its sign-in screen: switch to its desktop to sign in", s.endpointKey);
    else if (now == "locked" && before != "secure_desktop")
        notify("info", name + " is locked: switch to its desktop to unlock it", s.endpointKey);
    else if (now == "withheld")
        notify("warning",
               name +
                   " shows its lock or sign-in screen, which this controller may not see (the host did not grant "
                   "scope unlock)",
               s.endpointKey);
    if (now == "user" && !before.empty() && before != "user" && !s.agent && session::isConnected(s.sm.state()) &&
        s.projectionKey.empty()) {
        const auto comp = companionForEndpoint(s.endpointKey);
        if (comp && companions_ && comp->record.has(cc::Scope::SeamlessWindows)) {
            ++s.agentEpoch;  // cancels a pending backoff retry
            s.agentRetry = 0;
            s.agentViaCompanion = true;
            s.seamlessDetail = "the endpoint was unlocked: opening the companion tunnel to the agent";
            count("seamless_reopen_after_unlock");
            openAgentTunnel(s);
        }
    }
}

void Core::fillStreamStatus(const v1::Endpoint& e, v1::EndpointStatus* st) const {
    const v1::ConnectionProfile* p = nullptr;
    for (const auto& cp : e.profiles())
        if (cp.is_default() || !p)
            p = &cp;
    static const v1::ConnectionProfile kNone;
    st->set_stream_available(streamWantedFor(e, p ? *p : kNone));
    if (const auto comp = companionForEndpoint(e.id()); comp && companions_)
        st->set_unlock_available(comp->record.has(cc::Scope::Unlock) && comp->record.has(cc::Scope::Stream));
    const SessionRt* s = nullptr;
    for (const auto& [k, sp] : sessions_)
        if (sp->endpointKey == e.id() && sp->projectionKey.empty())
            s = sp.get();
    if (!s)
        return;
    st->set_stream_state(s->streamState);
    if (session::isConnected(s->sm.state()))
        st->set_console_state(s->remoteConsole);
    const auto state = s->sm.state();
    if (state == SessionState::Offline && s->streamState.empty())
        return;
    if (s->streamActive) {
        st->set_display_transport("remotewm_stream");
        st->set_display_transport_detail("RemoteWM stream (" + s->streamState + "): " + s->streamDetail);
        return;
    }
    if (s->agentOnly)
        st->set_display_transport("agent_only");
    else if (s->profile.protocol() == v1::PROTOCOL_RDP)
        st->set_display_transport("rdp");
    else if (s->profile.protocol() == v1::PROTOCOL_VNC)
        st->set_display_transport("vnc");
    else if (s->profile.protocol() == v1::PROTOCOL_COMPANION_RFB)
        st->set_display_transport("companion_rfb");
    else if (s->profile.protocol() == v1::PROTOCOL_FAKE)
        st->set_display_transport("mock");
    if (s->streamState == "fallback")
        st->set_display_transport_detail(
            std::string("fell back from the RemoteWM stream to ") +
            (s->agentOnly ? "the remotewm-host windows" : protocolLabel(s->profile.protocol())) + ": " +
            s->streamDetail);
    else if (!s->streamWanted && !st->display_transport().empty())
        st->set_display_transport_detail(
            std::string(s->agentOnly ? "remotewm-host windows" : protocolLabel(s->profile.protocol())) +
            (s->streamDetail.empty() ? std::string() : " (stream: " + s->streamDetail + ")"));
}

}  // namespace remotewm::core
