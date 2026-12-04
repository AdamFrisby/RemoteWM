// Session manager, worker supervisor, focus/input routing, shield, wake, clipboard.
// frame_ring.h has a member named `slots`; it must precede Qt headers (Qt keyword macro).
#include "rws/frame/frame_ring.h"

#include <algorithm>

#include <QCoreApplication>
#include <QFileInfo>
#include <QPointer>
#include <QThreadPool>

#include "core.h"
#include "persist.h"
#include "rws/base/log.h"
#include "rws/ipc/auth.h"
#include "rws/ipc/paths.h"
#include "rws/network/probe.h"
#include "rws/wol/sender.h"

namespace rws::core {

using session::SessionEvent;
using session::SessionState;
namespace {
const char* kLog = "core.session";

std::string hexOf(const std::string& raw) {
    static const char* d = "0123456789abcdef";
    std::string out;
    for (unsigned char c : raw) {
        out.push_back(d[c >> 4]);
        out.push_back(d[c & 15]);
    }
    return out;
}
// Worker-supplied text is untrusted: strip control characters and cap the length before it is
// stored, logged or relayed to clients.
std::string clean(const std::string& in, std::size_t max = 256) {
    std::string out;
    out.reserve(std::min(in.size(), max));
    for (unsigned char c : in) {
        if (out.size() >= max) break;
        if (c >= 0x20 && c != 0x7f) out.push_back(static_cast<char>(c));
    }
    return out;
}
std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
}  // namespace

SessionRt* Core::sessionByKey(const std::string& key) {
    auto it = sessions_.find(key);
    return it == sessions_.end() ? nullptr : it->second.get();
}

SessionRt* Core::sessionForEndpoint(const std::string& endpointKey) {
    for (auto& [k, s] : sessions_)
        if (s->endpointKey == endpointKey) return s.get();
    return nullptr;
}

bool Core::inputEligible(const SessionRt& s) const {
    if (shieldActive() || focused_ != s.key || !s.sm.inputAllowed() || !s.worker || !s.helloOk) return false;
    auto it = s.profile.protocol_options().find("view_only");
    return it == s.profile.protocol_options().end() || it->second != "true";
}

v1::Session Core::toProto(const SessionRt& s) const {
    v1::Session out;
    out.set_id(s.key);
    out.set_endpoint_id(s.endpointKey);
    out.set_connection_profile_id(s.profile.id());
    out.set_state(static_cast<v1::SessionState>(static_cast<int>(s.sm.state()) + 1));
    out.set_visibility(session::isConnected(s.sm.state()) ? effectiveTier(s) : v1::VISIBILITY_TIER_DISCONNECTED);
    if (s.haveCaps) *out.mutable_capabilities() = s.caps;
    for (const auto& [k, surf] : s.surfaces) *out.add_surfaces() = surf;
    if (s.lastError.code() != v1::ERROR_CODE_OK) *out.mutable_last_error() = s.lastError;
    if (s.haveIdentity) *out.mutable_peer_identity() = s.identity;
    *out.mutable_metrics() = s.metrics;
    out.set_remote_locked(s.remoteLocked);
    out.set_input_enabled(inputEligible(s));
    out.set_reconnect_attempt(s.reconnectAttempt);
    out.set_connected_since_unix_ms(s.connectedSinceMs);
    if (s.proc && s.proc->state() == QProcess::Running) out.set_worker_pid(static_cast<std::uint32_t>(s.proc->processId()));
    if (s.sm.state() == SessionState::AuthRequired) out.set_pending_auth_request_id(s.pendingAuth.request_id());
    if (s.sm.state() == SessionState::IdentityBlocked)
        out.set_pending_identity_request_id(std::max<std::uint64_t>(1, s.pendingIdentity.request_id()));
    for (const auto& [id, w] : s.windows) *out.add_windows() = w;
    return out;
}

void Core::publishSession(SessionRt& s, bool removed) {
    v1::StateEvent ev;
    *ev.mutable_session_changed()->mutable_session() = toProto(s);
    ev.mutable_session_changed()->set_removed(removed);
    broadcast(std::move(ev));
}

bool Core::applyEvent(SessionRt& s, SessionEvent e) {
    auto r = s.sm.apply(e);
    if (!r) return false;
    if (r->stateChanged)
        log::info(kLog, "session.state_changed",
                  {{"session", s.id.toString()},
                   {"from", session::toString(r->from)},
                   {"to", session::toString(r->to)},
                   {"event", session::toString(e)}});
    return true;
}

void Core::forceOffline(SessionRt& s) {
    s.acceptedFingerprint.clear();  // "accept for this session" ends with the session
    static const SessionEvent order[] = {SessionEvent::Disconnected,      SessionEvent::DisconnectRequested,
                                         SessionEvent::TransportLost,     SessionEvent::ReconnectExhausted,
                                         SessionEvent::ProbeTimeout,      SessionEvent::WorkerCrashed};
    for (int round = 0; round < 4 && s.sm.state() != SessionState::Offline; ++round)
        for (auto e : order)
            if (s.sm.state() != SessionState::Offline && s.sm.canApply(e)) {
                applyEvent(s, e);
                break;
            }
    if (s.sm.state() != SessionState::Offline) s.sm = session::SessionStateMachine(SessionState::Offline, shieldActive());
}

Result<SessionRt*> Core::ensureSession(const v1::Endpoint& e) {
    const v1::ConnectionProfile* profile = nullptr;
    for (const auto& p : e.profiles())
        if (p.is_default() || !profile) profile = (p.is_default() || !profile) ? &p : profile;
    if (!profile) return fail(ErrorCode::InvalidArgument, "endpoint has no connection profile");
    if (auto* existing = sessionForEndpoint(e.id())) {
        if (existing->sm.state() == SessionState::Offline) existing->profile = *profile;
        return existing;
    }
    auto s = std::make_unique<SessionRt>();
    s->id = SessionId::generate();
    s->key = s->id.value.toBytes();
    s->endpointKey = e.id();
    s->profile = *profile;
    s->sm = session::SessionStateMachine(SessionState::Offline, shieldActive());
    if (auto it = tierByEndpoint_.find(e.id()); it != tierByEndpoint_.end()) s->requestedTier = it->second;
    const std::string key = s->key;
    s->reconnectTimer = new QTimer(this);
    s->reconnectTimer->setSingleShot(true);
    connect(s->reconnectTimer, &QTimer::timeout, this, [this, key] {
        if (auto* sp = sessionByKey(key);
            sp && !sp->userStopped &&
            (sp->sm.state() == SessionState::Reconnecting || (sp->sm.state() == SessionState::Probing && !sp->workerLive))) {
            count("reconnect_attempts");
            beginAttempt(*sp);
        }
    });
    s->wakeTimer = new QTimer(this);
    connect(s->wakeTimer, &QTimer::timeout, this, [this, key] {
        if (auto* sp = sessionByKey(key)) probeTick(*sp);
    });
    s->attemptWatchdog = new QTimer(this);
    s->attemptWatchdog->setSingleShot(true);
    connect(s->attemptWatchdog, &QTimer::timeout, this, [this, key] {
        auto* sp = sessionByKey(key);
        if (!sp) return;
        const auto st = sp->sm.state();
        if (st != SessionState::Probing && st != SessionState::Authenticating && st != SessionState::Connecting &&
            st != SessionState::Reconnecting)
            return;
        if (st == SessionState::Probing && sp->wakeTimer->isActive()) return;  // wake has its own deadline
        log::warn(kLog, "session.attempt_timeout", {{"session", sp->id.toString()}, {"state", session::toString(st)}});
        count("attempt_timeouts");
        teardownWorker(*sp, false);
        dropSurfaces(*sp);
        v1::Error err;
        err.set_code(v1::ERROR_CODE_TIMEOUT);
        err.set_message("connection attempt timed out");
        onTransportDown(*sp, err, true, false);
    });
    auto* raw = s.get();
    sessions_[key] = std::move(s);
    publishEndpoint(e.id());
    return raw;
}

std::pair<std::string, std::uint16_t> Core::targetOf(const v1::Endpoint& e, const v1::ConnectionProfile& p) {
    std::string host = p.host();
    if (host.empty() && e.addresses_size() > 0) host = e.addresses(0);
    std::uint32_t port = p.port();
    if (port == 0) port = p.protocol() == v1::PROTOCOL_RDP ? 3389 : 5900;
    return {host, static_cast<std::uint16_t>(std::min<std::uint32_t>(port, 65535))};
}

Status Core::connectEndpoint(const v1::Endpoint& e, bool /*wakeFirst*/) {
    auto sr = ensureSession(e);
    if (!sr) return std::unexpected(sr.error());
    SessionRt& s = **sr;
    if (s.sm.state() == SessionState::IdentityBlocked && s.identityPending) {
        if (s.identityChanged || !(s.worker && s.helloOk)) {
            // Worker is gone (it fails closed): relaunch so the identity is observed afresh and
            // the shell gets a new IdentityDecisionRequested.
            teardownWorker(s, false);
            forceOffline(s);
        } else {
            broadcast(identityRequestEvent(s));  // worker still waiting: just ask again
            return {};
        }
    }
    if (s.sm.state() == SessionState::AuthRequired && s.pendingAuth.request_id() != 0) {
        broadcast(credentialPromptEvent(s));
        return {};
    }
    if (s.sm.state() != SessionState::Offline) return {};  // already active: idempotent
    s.userStopped = false;
    s.sched.reset();
    s.reconnectAttempt = 0;
    s.lastError.Clear();
    s.pendingAuth.Clear();
    s.identityPending = false;
    applyEvent(s, SessionEvent::ConnectRequested);
    beginAttempt(s);
    publishSession(s);
    return {};
}

void Core::beginAttempt(SessionRt& s) {
    s.attemptWatchdog->start(options_.attemptTimeoutMs);
    if (s.worker && s.helloOk && s.workerLive) {
        sendConnect(s);
        return;
    }
    if (auto st = launchWorker(s); !st) {
        log::error(kLog, "worker.launch_failed", {{"session", s.id.toString()}, {"reason", st.error().message}});
        s.lastError.set_code(static_cast<v1::ErrorCode>(static_cast<int>(st.error().code) + 1));
        s.lastError.set_message(st.error().message);
        forceOffline(s);
        publishSession(s);
    }
}

Status Core::launchWorker(SessionRt& s) {
    teardownWorker(s, false);
    const char* exe = nullptr;
    switch (s.profile.protocol()) {
        case v1::PROTOCOL_RDP: exe = "rws-rdp-worker"; break;
        case v1::PROTOCOL_VNC:
        case v1::PROTOCOL_COMPANION_RFB: exe = "rws-vnc-worker"; break;
        case v1::PROTOCOL_FAKE: exe = "rws-mock-worker"; break;
        default: return fail(ErrorCode::InvalidArgument, "connection profile has no protocol");
    }
    const QString dir = options_.workerDir.isEmpty() ? QCoreApplication::applicationDirPath() : options_.workerDir;
    const QString path = dir + "/" + exe;
    if (!QFileInfo(path).isExecutable())
        return fail(ErrorCode::Unavailable, std::string("worker executable not found: ") + exe);
    auto token = ipc::generateToken();
    if (!token) return std::unexpected(token.error());
    s.token = *token;
    const std::string key = s.key;
    if (!s.server) {
        s.server = new ipc::Server(this);
        connect(s.server, &ipc::Server::newConnection, this, [this, key](ipc::Connection* conn) {
            if (auto* sp = sessionByKey(key)) onWorkerConnection(*sp, conn);
            else conn->deleteLater();
        });
    }
    const QString sock = ipc::workerSocketPath(s.id);
    if (!s.server->isListening())
        if (auto st = s.server->listen(sock); !st) return st;

    auto* proc = new QProcess(this);
    s.proc = proc;
    proc->setProgram(path);
    proc->setArguments({"--session-id", QString::fromStdString(s.id.toString()), "--ipc", sock, "--token-stdin"});
    proc->setProcessChannelMode(QProcess::ForwardedErrorChannel);
    proc->setStandardOutputFile(QProcess::nullDevice());
    connect(proc, &QProcess::finished, this, [this, key, proc](int, QProcess::ExitStatus) {
        if (auto* sp = sessionByKey(key); sp && sp->proc == proc) onWorkerGone(*sp, true);
    });
    connect(proc, &QProcess::errorOccurred, this, [this, key, proc](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) return;
        if (auto* sp = sessionByKey(key); sp && sp->proc == proc) onWorkerGone(*sp, true);
    });
    s.workerLive = true;
    s.helloOk = false;
    s.rxSeq = 0;
    proc->start();
    proc->write(QByteArray::fromStdString(hexOf(s.token)) + "\n");  // token only via stdin, never argv/env
    proc->closeWriteChannel();
    count("workers_launched");
    log::info(kLog, "worker.launched", {{"session", s.id.toString()}, {"worker", exe}});
    // Hello deadline: a worker that never authenticates is treated as gone.
    QTimer::singleShot(10000, proc, [this, key, proc] {
        if (auto* sp = sessionByKey(key); sp && sp->proc == proc && !sp->helloOk) onWorkerGone(*sp, true);
    });
    return {};
}

void Core::teardownWorker(SessionRt& s, bool graceful) {
    if (s.worker) {
        if (graceful) {
            v1::CoreToWorker m;
            m.mutable_shutdown()->set_grace_ms(500);
            sendToWorker(s, m);
            s.worker->flush(200);
        }
        s.worker->disconnect(this);
        s.worker->close();
        s.worker->deleteLater();
        s.worker = nullptr;
    }
    if (s.proc) {
        QProcess* p = s.proc;
        s.proc = nullptr;
        p->disconnect(this);
        if (p->state() != QProcess::NotRunning) {
            connect(p, &QProcess::finished, p, &QObject::deleteLater);
            if (graceful) QTimer::singleShot(1500, p, [p] { p->kill(); });
            else p->kill();
        } else {
            p->deleteLater();
        }
    }
    s.helloOk = false;
    s.workerLive = false;
    s.workerAwaitsIdentity = false;
    s.appliedTier = v1::VISIBILITY_TIER_UNSPECIFIED;
    s.audioSent = -1;
}

bool Core::sendToWorker(SessionRt& s, v1::CoreToWorker& msg) {
    if (!s.worker || !s.worker->isOpen()) return false;
    msg.set_sequence(++s.txSeq);
    return s.worker->send(msg).has_value();
}

void Core::sendConnect(SessionRt& s) {
    auto eit = endpoints_.find(s.endpointKey);
    if (eit == endpoints_.end()) return;
    const auto& p = s.profile;
    v1::CoreToWorker m;
    auto* c = m.mutable_connect();
    auto [host, port] = targetOf(eit->second, p);
    c->set_host(host);
    c->set_port(port);
    c->set_username(p.username());
    c->set_domain(p.domain());
    c->set_session_mode(p.session_mode());
    *c->mutable_security() = p.security();
    std::string pin = p.security().pinned_fingerprint_sha256();
    if (pin.empty()) pin = persist::pinnedFingerprint(*store_, persist::idFromBytes<ConnectionProfileId>(p.id()));
    if (!s.acceptedFingerprint.empty()) pin = s.acceptedFingerprint;
    c->mutable_security()->set_pinned_fingerprint_sha256(pin);
    *c->mutable_display() = p.display();
    *c->mutable_protocol_options() = p.protocol_options();
    c->set_initial_visibility(effectiveTier(s));
    *c->mutable_clipboard_policy() = p.clipboard_policy();
    *c->mutable_audio_policy() = p.audio_policy();
    c->set_endpoint_id(s.endpointKey);
    c->set_connection_profile_id(p.id());
    c->set_connect_timeout_ms(15000);
    auto vo = p.protocol_options().find("view_only");
    c->set_view_only(vo != p.protocol_options().end() && vo->second == "true");
    c->set_gateway_host(p.gateway_host());
    c->set_gateway_port(p.gateway_port());
    c->set_seamless_windows(p.seamless_windows());
    s.attemptFingerprint.clear();
    s.attemptIdentityTrusted = false;
    s.credentialReleased = false;
    sendToWorker(s, m);
}

void Core::onWorkerConnection(SessionRt& s, ipc::Connection* conn) {
    if (s.worker || !s.workerLive) {  // only one worker per launch
        conn->reject(QStringLiteral("unexpected worker connection"));
        conn->deleteLater();
        return;
    }
    s.worker = conn;
    const std::string key = s.key;
    conn->onMessage<v1::WorkerToCore>(this, [this, key, conn](const v1::WorkerToCore& msg) {
        if (auto* sp = sessionByKey(key); sp && sp->worker == conn) onWorkerMessage(*sp, msg);
    });
    connect(conn, &ipc::Connection::disconnected, this, [this, key, conn] {
        auto* sp = sessionByKey(key);
        if (!sp || sp->worker != conn) return;
        sp->worker = nullptr;
        conn->deleteLater();
        onWorkerGone(*sp, true);
    });
}

void Core::onWorkerGone(SessionRt& s, bool crashed) {
    if (!s.workerLive) return;
    log::warn(kLog, "worker.gone", {{"session", s.id.toString()}, {"state", session::toString(s.sm.state())}});
    count("worker_exits");
    teardownWorker(s, false);
    dropSurfaces(s);
    v1::Error err;
    err.set_code(v1::ERROR_CODE_UNAVAILABLE);
    err.set_message("worker process exited");
    onTransportDown(s, err, true, crashed);
}

void Core::dropSurfaces(SessionRt& s) {
    stopAgent(s);
    for (auto& [k, surf] : s.surfaces) {
        // A killed worker cannot unlink its ring; do it here so shm objects do not leak.
        if (frame::isValidRingName(surf.shm().shm_name())) (void)frame::unlinkRing(surf.shm().shm_name());
        v1::StateEvent ev;
        *ev.mutable_surface_changed()->mutable_surface() = surf;
        ev.mutable_surface_changed()->set_removed(true);
        broadcast(std::move(ev));
    }
    s.surfaces.clear();
    for (auto& [id, w] : s.windows) {
        v1::StateEvent ev;
        ev.mutable_window_removed()->set_session_id(s.key);
        ev.mutable_window_removed()->set_window_id(id);
        broadcast(std::move(ev));
    }
    s.windows.clear();
}

void Core::onWorkerMessage(SessionRt& s, const v1::WorkerToCore& msg) {
    using W = v1::WorkerToCore;
    if (!s.helloOk) {
        if (msg.event_case() != W::kHello) {
            s.worker->reject(QStringLiteral("expected hello"));
            return;
        }
        auto ver = ipc::verifyWorkerHello(msg.hello(), s.token, s.id);
        v1::CoreToWorker reply;
        auto* hr = reply.mutable_hello_reply();
        hr->set_accepted(ver.has_value());
        hr->set_max_message_bytes(ipc::kDefaultMaxMessageBytes);
        if (!ver) {
            hr->mutable_error()->set_code(v1::ERROR_CODE_UNAUTHENTICATED);
            hr->mutable_error()->set_message("worker handshake rejected");
            sendToWorker(s, reply);
            s.worker->flush(200);
            count("worker_hello_rejected");
            s.worker->reject(QStringLiteral("worker handshake rejected"));
            return;
        }
        hr->set_schema_version(*ver);
        sendToWorker(s, reply);
        s.helloOk = true;
        s.token.assign(s.token.size(), '\0');  // one-time token
        s.rxSeq = msg.sequence();
        sendConnect(s);
        return;
    }
    if (msg.session_id() != s.key || msg.sequence() <= s.rxSeq) {
        count("worker_protocol_violations");
        s.worker->reject(QStringLiteral("bad session id or sequence"));
        return;
    }
    s.rxSeq = msg.sequence();

    switch (msg.event_case()) {
        case W::kWorkerReady:
            break;
        case W::kConnectionStateChanged: {
            const auto& c = msg.connection_state_changed();
            switch (c.state()) {
                case v1::WORKER_CONNECTION_STATE_RESOLVING:
                case v1::WORKER_CONNECTION_STATE_CONNECTING:
                case v1::WORKER_CONNECTION_STATE_NEGOTIATING_SECURITY:
                case v1::WORKER_CONNECTION_STATE_AUTHENTICATING:
                    if (s.sm.state() == SessionState::Probing) {
                        applyEvent(s, SessionEvent::EndpointReachable);
                        publishSession(s);
                    }
                    break;
                case v1::WORKER_CONNECTION_STATE_CONNECTED:
                    onTransportConnected(s);
                    break;
                case v1::WORKER_CONNECTION_STATE_DISCONNECTED:
                case v1::WORKER_CONNECTION_STATE_FAILED: {
                    // The worker gave up this attempt (e.g. its own timeout while the user was still
                    // reviewing the identity): it no longer waits for a CertificateDecision, so a later
                    // accept must start a fresh attempt instead of answering a dead request.
                    s.workerAwaitsIdentity = false;
                    v1::Error err = c.error();
                    err.set_message(clean(err.message()));
                    if (err.code() == v1::ERROR_CODE_OK) {
                        err.set_code(v1::ERROR_CODE_UNAVAILABLE);
                        err.set_message(c.detail().empty() ? "transport closed" : clean(c.detail()));
                    }
                    onTransportDown(s, err, c.state() == v1::WORKER_CONNECTION_STATE_DISCONNECTED || c.retryable(), false);
                    break;
                }
                default: break;
            }
            break;
        }
        case W::kPeerIdentityObserved:
            onIdentityObserved(s, msg.peer_identity_observed());
            break;
        case W::kAuthenticationRequested:
            onAuthRequested(s, msg.authentication_requested());
            break;
        case W::kCapabilitiesChanged:
            s.caps = msg.capabilities_changed().capabilities();
            s.caps.set_session_id(s.key);
            s.haveCaps = true;
            publishSession(s);
            break;
        case W::kFrameSurfaceCreated: {
            const auto& f = msg.frame_surface_created();
            if (f.surface_id().size() != 16 || f.width() == 0 || f.height() == 0 || f.width() > 16384 ||
                f.height() > 16384 || f.buffer_count() == 0 || f.buffer_count() > 16 ||
                !frame::isValidRingName(f.shm_name()) || s.surfaces.size() >= 64) {
                count("worker_protocol_violations");
                s.worker->reject(QStringLiteral("invalid surface announcement"));
                return;
            }
            v1::SurfaceInfo info;
            info.set_surface_id(f.surface_id());
            info.set_session_id(s.key);
            *info.mutable_shm() = f;
            info.set_scale_percent(100);
            s.surfaces[f.surface_id()] = info;
            v1::StateEvent ev;
            *ev.mutable_surface_changed()->mutable_surface() = info;
            broadcast(std::move(ev));
            break;
        }
        case W::kFrameSurfaceDestroyed: {
            auto it = s.surfaces.find(msg.frame_surface_destroyed().surface_id());
            if (it != s.surfaces.end() &&
                it->second.shm().generation() == msg.frame_surface_destroyed().generation()) {
                v1::StateEvent ev;
                *ev.mutable_surface_changed()->mutable_surface() = it->second;
                ev.mutable_surface_changed()->set_removed(true);
                s.surfaces.erase(it);
                broadcast(std::move(ev));
            }
            break;
        }
        case W::kFrameReady: {
            const auto& f = msg.frame_ready();
            auto it = s.surfaces.find(f.surface_id());
            if (it == s.surfaces.end() || f.dirty_rects_size() > 64) break;
            it->second.set_last_frame_sequence(f.frame_sequence());
            count("frames_relayed");
            v1::StateEvent ev;
            ev.mutable_frame_ready()->set_session_id(s.key);
            *ev.mutable_frame_ready()->mutable_frame() = f;
            broadcast(std::move(ev), Audience::Frames);
            break;
        }
        case W::kCursorChanged: {
            const auto& c = msg.cursor_changed();
            if (c.has_shape() && (c.shape().width() > 256 || c.shape().height() > 256 ||
                                  c.shape().bgra().size() != std::size_t{c.shape().width()} * c.shape().height() * 4))
                break;
            v1::StateEvent ev;
            ev.mutable_cursor_changed()->set_session_id(s.key);
            *ev.mutable_cursor_changed()->mutable_cursor() = c;
            broadcast(std::move(ev), Audience::Frames);
            break;
        }
        case W::kRemoteDesktopResized: {
            const auto& r = msg.remote_desktop_resized();
            auto it = s.surfaces.find(r.surface_id());
            if (it == s.surfaces.end()) break;
            if (r.scale_percent() != 0) it->second.set_scale_percent(r.scale_percent());
            v1::StateEvent ev;
            *ev.mutable_surface_changed()->mutable_surface() = it->second;
            broadcast(std::move(ev));
            break;
        }
        case W::kMetricsUpdated:
            s.metrics = msg.metrics_updated();
            publishSession(s);
            break;
        case W::kRemoteSessionLocked:
            s.remoteLocked = msg.remote_session_locked().locked();
            publishSession(s);
            break;
        case W::kFatalProtocolError:
            s.lastError = msg.fatal_protocol_error().error();
            s.lastError.set_message(clean(s.lastError.message()));
            count("worker_fatal_errors");
            log::error(kLog, "worker.fatal_protocol_error",
                       {{"session", s.id.toString()},
                        {"hostile", msg.fatal_protocol_error().hostile_input_suspected()}});
            publishSession(s);
            break;
        case W::kWorkerExiting:
            log::info(kLog, "worker.exiting", {{"session", s.id.toString()}, {"code", msg.worker_exiting().exit_code()}});
            break;
        case W::kClipboardOffer: onWorkerClipboardOffer(s, msg.clipboard_offer()); break;
        case W::kClipboardData: onWorkerClipboardData(s, msg.clipboard_data()); break;
        case W::kClipboardRequest: onWorkerClipboardRequest(s, msg.clipboard_request()); break;
        case W::kAudioFormatChanged: break;  // audio ring relay is not implemented in core yet
        case W::kWindowAdded:
        case W::kWindowChanged: {
            v1::RemoteWindow w = msg.event_case() == W::kWindowAdded ? msg.window_added().window()
                                                                      : msg.window_changed().window();
            if (s.windows.size() >= 1024 && !s.windows.count(w.window_id())) break;
            w.set_title(clean(w.title(), 512));
            w.set_app_id(clean(w.app_id(), 256));
            w.set_session_id(s.key);
            const bool isNew = !s.windows.count(w.window_id());
            s.windows[w.window_id()] = w;
            v1::StateEvent ev;
            if (isNew) *ev.mutable_window_added()->mutable_window() = w;
            else *ev.mutable_window_changed()->mutable_window() = w;
            broadcast(std::move(ev));
            break;
        }
        case W::kWindowRemoved: {
            if (s.windows.erase(msg.window_removed().window_id()) == 0) break;
            v1::StateEvent ev;
            ev.mutable_window_removed()->set_session_id(s.key);
            ev.mutable_window_removed()->set_window_id(msg.window_removed().window_id());
            broadcast(std::move(ev));
            break;
        }
        default:
            count("worker_protocol_violations");
            s.worker->reject(QStringLiteral("unexpected worker message"));
            break;
    }
}

void Core::onTransportConnected(SessionRt& s) {
    const bool wasReconnect = s.sm.state() == SessionState::Reconnecting;
    if (s.sm.state() == SessionState::Probing || s.sm.state() == SessionState::Reconnecting)
        applyEvent(s, SessionEvent::EndpointReachable);
    if (s.sm.state() == SessionState::Authenticating) applyEvent(s, SessionEvent::CredentialsAccepted);
    if (s.sm.state() == SessionState::Connecting)
        applyEvent(s, focused_ == s.key && !shieldActive() ? SessionEvent::ReadyFocused : SessionEvent::ReadyBackground);
    if (!session::isConnected(s.sm.state())) {
        log::warn(kLog, "session.unexpected_connected", {{"session", s.id.toString()}});
        return;
    }
    s.attemptWatchdog->stop();
    s.reconnectTimer->stop();
    s.wakeTimer->stop();
    s.sched.onConnected(session::Millis{uptime_.elapsed()});
    s.reconnectAttempt = 0;
    s.lastError.Clear();
    s.pendingAuth.Clear();
    s.identityPending = false;
    s.everConnected = true;
    s.connectedSinceMs = persist::nowMs();
    audit(wasReconnect ? storage::AuditEventType::Reconnect : storage::AuditEventType::Connect,
          wasReconnect ? "session.reconnected" : "session.connected", s.endpointKey, s.key);
    count(wasReconnect ? "sessions_reconnected" : "sessions_connected");
    applyVisibility(s, true);
    {
        v1::CoreToWorker refresh;  // make sure a first full frame follows every (re)connect
        refresh.mutable_request_full_refresh();
        sendToWorker(s, refresh);
    }
    applyAudio();
    startAgent(s);
    publishSession(s);
    publishEndpoint(s.endpointKey);
}

void Core::enterAuthRequired(SessionRt& s) {
    s.reconnectTimer->stop();
    s.attemptWatchdog->stop();  // waiting for the user is not a hang
    if (s.sm.state() == SessionState::Probing || s.sm.state() == SessionState::Reconnecting)
        applyEvent(s, SessionEvent::EndpointReachable);
    if (s.sm.state() == SessionState::Authenticating) applyEvent(s, SessionEvent::AuthNeeded);
    if (focused_ == s.key) releaseInput(s);
}

void Core::enterIdentityBlocked(SessionRt& s) {
    s.reconnectTimer->stop();
    s.attemptWatchdog->stop();  // waiting for the user is not a hang
    if (s.sm.state() == SessionState::Probing || s.sm.state() == SessionState::Reconnecting)
        applyEvent(s, SessionEvent::EndpointReachable);
    if (s.sm.state() == SessionState::Authenticating) applyEvent(s, SessionEvent::IdentityMismatch);
}

void Core::onTransportDown(SessionRt& s, const v1::Error& err, bool retryable, bool crashed) {
    const SessionState st = s.sm.state();
    if (st == SessionState::Offline || st == SessionState::AuthRequired || st == SessionState::IdentityBlocked) {
        if (crashed && st != SessionState::Offline) publishSession(s);  // worker pid changed
        return;
    }
    if (s.userStopped || st == SessionState::Disconnecting) {
        forceOffline(s);
        publishSession(s);
        return;
    }
    using session::FailureCategory;
    FailureCategory cat = crashed ? FailureCategory::WorkerCrashed : FailureCategory::NetworkUnavailable;
    if (err.code() == v1::ERROR_CODE_IDENTITY_MISMATCH) cat = FailureCategory::CertificateChanged;
    else if (err.code() == v1::ERROR_CODE_UNAUTHENTICATED || err.code() == v1::ERROR_CODE_PERMISSION_DENIED)
        cat = FailureCategory::CredentialRejected;
    else if (!crashed && !retryable) cat = FailureCategory::ProtocolIncompatible;
    s.lastError = err;

    if (cat == FailureCategory::CredentialRejected) {
        audit(storage::AuditEventType::AuthenticationFailure, "session.auth_failed", s.endpointKey, s.key);
        enterAuthRequired(s);
        if (s.sm.state() != SessionState::AuthRequired) forceOffline(s);
        publishSession(s);
        return;
    }
    if (cat == FailureCategory::CertificateChanged) {
        enterIdentityBlocked(s);
        if (s.sm.state() != SessionState::IdentityBlocked) forceOffline(s);
        publishSession(s);
        return;
    }
    if (session::isConnected(st)) {
        stopAgent(s);
        if (focused_ == s.key) releaseInput(s);
        applyEvent(s, crashed ? SessionEvent::WorkerCrashed : SessionEvent::TransportLost);
        s.connectedSinceMs = 0;
    }
    if (s.sm.state() != SessionState::Reconnecting) {
        // Never-connected attempt failed. Transient failures (Unavailable / Timeout) are retried
        // with the same bounded backoff, at most kInitialRetries times; everything else stops.
        constexpr int kInitialRetries = 5;
        const bool transient = (cat == FailureCategory::NetworkUnavailable || cat == FailureCategory::WorkerCrashed) &&
                               (err.code() == v1::ERROR_CODE_UNAVAILABLE || err.code() == v1::ERROR_CODE_TIMEOUT);
        if (transient && s.reconnectTimer->isActive()) return;
        forceOffline(s);
        if (transient) {
            auto d = s.sched.onFailure(cat, session::Millis{uptime_.elapsed()});
            if (session::isRetry(d.action) && d.attempt <= kInitialRetries) {
                applyEvent(s, SessionEvent::ConnectRequested);  // back to Probing while waiting
                s.reconnectAttempt = static_cast<std::uint32_t>(d.attempt);
                s.reconnectTimer->start(static_cast<int>(d.delay.count()));
                log::info(kLog, "session.connect_retry_scheduled",
                          {{"session", s.id.toString()}, {"attempt", d.attempt}, {"delay_ms", d.delay.count()}});
            }
        }
        publishSession(s);
        publishEndpoint(s.endpointKey);
        return;
    }
    if (s.reconnectTimer->isActive()) return;  // a retry is already scheduled for this failure
    auto decision = s.sched.onFailure(cat, session::Millis{uptime_.elapsed()});
    if (session::isRetry(decision.action)) {
        s.reconnectAttempt = static_cast<std::uint32_t>(decision.attempt);
        s.reconnectTimer->start(static_cast<int>(decision.delay.count()));
        log::info(kLog, "session.reconnect_scheduled",
                  {{"session", s.id.toString()}, {"attempt", decision.attempt}, {"delay_ms", decision.delay.count()}});
    } else {
        log::warn(kLog, "session.reconnect_stopped",
                  {{"session", s.id.toString()}, {"reason", std::string(decision.reason)}});
        applyEvent(s, SessionEvent::ReconnectExhausted);
        forceOffline(s);
    }
    publishSession(s);
    publishEndpoint(s.endpointKey);
}

void Core::onAuthRequested(SessionRt& s, const v1::AuthenticationRequested& reqIn) {
    v1::AuthenticationRequested req = reqIn;
    req.set_prompt(clean(req.prompt()));
    req.set_username_hint(clean(req.username_hint()));
    req.set_domain_hint(clean(req.domain_hint()));
    if (s.sm.state() == SessionState::Probing) applyEvent(s, SessionEvent::EndpointReachable);
    auto prompt = [&] {
        s.pendingAuth = req;
        enterAuthRequired(s);
        broadcast(credentialPromptEvent(s));
        publishSession(s);
    };
    if (req.previous_attempt_failed()) {  // never resend a rejected secret
        s.lastError.set_code(v1::ERROR_CODE_UNAUTHENTICATED);
        s.lastError.set_message("credential rejected by remote");
        audit(storage::AuditEventType::AuthenticationFailure, "session.auth_failed", s.endpointKey, s.key);
        prompt();
        return;
    }
    // Release gate: only mid-attempt, never while an identity decision is open or after a user
    // stop, only to a peer whose observed identity is pinned/accepted, and once per attempt.
    const auto st = s.sm.state();
    const bool stateOk = st == SessionState::Authenticating || st == SessionState::Connecting ||
                         st == SessionState::Reconnecting;  // reconnects stay in Reconnecting until CONNECTED
    const bool identityOk = s.attemptFingerprint.empty() || s.attemptIdentityTrusted;
    if (!stateOk || s.identityPending || s.userStopped || !identityOk || s.credentialReleased) {
        count("credentials_withheld");
        log::warn(kLog, "credential.withheld",
                  {{"session", s.id.toString()}, {"state", session::toString(st)}, {"identity_ok", identityOk},
                   {"already_released", s.credentialReleased}});
        if (s.credentialReleased && stateOk && !s.identityPending && identityOk) prompt();
        return;
    }
    const auto cred = persist::idFromBytes<CredentialId>(s.profile.credential_id());
    if (cred.isNil() || !vault_ || !vault_->isUnlocked()) {
        prompt();
        return;
    }
    const auto endpoint = persist::idFromBytes<EndpointId>(s.endpointKey);
    std::vector<EndpointId> allowed;
    std::string username = s.profile.username(), domain = s.profile.domain();
    if (auto creds = persist::loadCredentials(*store_)) {
        for (const auto& c : *creds) {
            if (c.id() != s.profile.credential_id()) continue;
            for (const auto& raw : c.allowed_endpoint_ids()) allowed.push_back(persist::idFromBytes<EndpointId>(raw));
            if (username.empty()) username = c.username();
            if (domain.empty()) domain = c.domain();
        }
    }
    // Vault rule: an empty allow-list means nobody. The binding is persisted when the credential
    // is linked to the endpoint (UpsertEndpoint / SetCredential for a session), never implied here.
    // Production-zone endpoints never get a credential replayed while the controller is locked.
    const bool production = zoneOf(s.endpointKey) == clipboard::TrustZone::Production;
    if (production && controllerLocked_) {
        count("credentials_withheld");
        prompt();
        return;
    }
    vault::AccessRequest access{endpoint, allowed, !production, false};
    const auto kind = req.kind() == v1::CREDENTIAL_KIND_VNC_PASSWORD ? vault::SecretKind::VncPassword
                                                                     : vault::SecretKind::Password;
    auto secret = vault_->get(cred, kind, access);
    // The account password may stand in for a VNC password only over a transport the worker
    // reported as encrypted.
    if (!secret && secret.error().code == ErrorCode::NotFound && kind != vault::SecretKind::Password &&
        s.haveIdentity && s.identity.encrypted_transport())
        secret = vault_->get(cred, vault::SecretKind::Password, access);
    if (!secret) {
        log::warn(kLog, "credential.unavailable", {{"session", s.id.toString()}, {"reason", secret.error().message}});
        prompt();
        return;
    }
    v1::CoreToWorker m;
    auto* pc = m.mutable_provide_credential();
    pc->set_request_id(req.request_id());
    pc->set_kind(req.kind());
    pc->set_username(username);
    pc->set_domain(domain);
    pc->set_inline_secret(secret->data(), secret->size());  // P0 delivery over the 0600 same-uid socket
    sendToWorker(s, m);
    vault::secureZero(pc->mutable_inline_secret()->data(), pc->inline_secret().size());
    s.credentialReleased = true;
    count("credentials_delivered");
}

void Core::onIdentityObserved(SessionRt& s, const v1::PeerIdentityObserved& obs) {
    const std::string fp = lower(obs.identity().fingerprint_sha256());
    if (fp.empty() || fp.size() > 128) return;
    s.identity = obs.identity();
    s.identity.set_fingerprint_sha256(fp);
    s.identity.set_subject(clean(s.identity.subject()));
    s.identity.set_issuer(clean(s.identity.issuer()));
    s.haveIdentity = true;
    s.attemptFingerprint = fp;
    s.attemptIdentityTrusted = false;
    std::string pin = lower(s.profile.security().pinned_fingerprint_sha256());
    if (pin.empty()) pin = lower(persist::pinnedFingerprint(*store_, persist::idFromBytes<ConnectionProfileId>(s.profile.id())));
    if (!s.acceptedFingerprint.empty()) pin = s.acceptedFingerprint;
    auto decide = [&](bool accept) {
        if (obs.request_id() == 0) return;
        v1::CoreToWorker m;
        auto* d = m.mutable_certificate_decision();
        d->set_request_id(obs.request_id());
        d->set_accept(accept);
        d->set_fingerprint_sha256(fp);
        sendToWorker(s, m);
    };
    auto block = [&](bool changed) {
        s.pendingIdentity = obs;
        *s.pendingIdentity.mutable_identity() = s.identity;  // sanitised copy
        s.pendingIdentity.set_changed_from_pinned(changed);
        s.pendingIdentity.set_matches_pinned(false);
        s.identityPending = true;
        s.identityChanged = changed;
        s.identityPin = pin;
        // The two cases are distinguishable everywhere the session is published (never both "changed").
        s.lastError.set_code(changed ? v1::ERROR_CODE_IDENTITY_MISMATCH : v1::ERROR_CODE_PERMISSION_DENIED);
        s.lastError.set_message(changed ? "changed: pinned fingerprint mismatch"
                                        : "unverified: first connection, awaiting review");
        enterIdentityBlocked(s);
        broadcast(identityRequestEvent(s));
        publishSession(s);
    };
    if (!pin.empty() && pin == fp) {  // already trusted
        s.attemptIdentityTrusted = true;
        decide(true);
        return;
    }
    if (!pin.empty()) {  // UC-017: changed identity, fail closed, never auto-accept
        audit(storage::AuditEventType::IdentityChanged, "identity.changed", s.endpointKey, s.key,
              {{"previous_fingerprint", pin}, {"fingerprint", fp}});
        count("identity_mismatches");
        decide(false);
        s.workerAwaitsIdentity = false;
        block(true);
        notify("error", "Peer identity changed; reconnect blocked until you review it", s.endpointKey);
        return;
    }
    if (obs.request_id() == 0) return;  // informational only; worker does not need a decision
    audit(storage::AuditEventType::IdentityFirstSeen, "identity.first_seen", s.endpointKey, s.key, {{"fingerprint", fp}});
    s.workerAwaitsIdentity = true;  // trust on first use: the user decides
    block(false);
}

Status Core::decideIdentity(const v1::CertificateDecisionRequest& req) {
    auto* sp = sessionByKey(req.session_id());
    if (!sp) return fail(ErrorCode::NotFound, "no such session");
    SessionRt& s = *sp;
    if (s.sm.state() != SessionState::IdentityBlocked || !s.identityPending)
        return fail(ErrorCode::InvalidArgument, "session has no pending identity decision");
    const std::string fp = lower(s.pendingIdentity.identity().fingerprint_sha256());
    if (req.decision().accept() && lower(req.decision().fingerprint_sha256()) != fp)
        return fail(ErrorCode::InvalidArgument, "accepting requires fingerprint_sha256 equal to the observed fingerprint");
    if (!req.decision().fingerprint_sha256().empty() && lower(req.decision().fingerprint_sha256()) != fp)
        return fail(ErrorCode::InvalidArgument, "decision does not match the observed fingerprint");
    // A CHANGED identity is never replaced implicitly: the decision must be an explicit
    // "replace pin" = accept + pin + the new fingerprint spelled out.
    if (req.decision().accept() && s.identityChanged &&
        (!req.decision().pin() || lower(req.decision().fingerprint_sha256()) != fp))
        return fail(ErrorCode::PermissionDenied,
                    "changed identity: replacing the pin requires accept=true, pin=true and fingerprint_sha256 set to the new fingerprint");
    v1::CoreToWorker m;
    auto* d = m.mutable_certificate_decision();
    d->set_request_id(s.pendingIdentity.request_id());
    d->set_accept(req.decision().accept());
    d->set_pin(req.decision().pin());
    d->set_fingerprint_sha256(fp);
    const bool waiting = s.workerAwaitsIdentity && s.worker && s.helloOk;
    s.identityPending = false;
    s.workerAwaitsIdentity = false;
    if (!req.decision().accept()) {
        if (waiting) sendToWorker(s, m);
        s.userStopped = true;
        teardownWorker(s, true);
        dropSurfaces(s);
        forceOffline(s);
        publishSession(s);
        return {};
    }
    if (req.decision().pin()) {
        if (auto st = persist::pinFingerprint(*store_, persist::idFromBytes<ConnectionProfileId>(s.profile.id()), fp); !st)
            return st;
        if (auto it = endpoints_.find(s.endpointKey); it != endpoints_.end()) {
            it->second.set_last_fingerprint_sha256(fp);
            (void)persist::saveEndpoint(*store_, it->second);
        }
        // An explicit pin in the profile would otherwise keep overriding the new decision.
        s.profile.mutable_security()->clear_pinned_fingerprint_sha256();
    }
    s.acceptedFingerprint = fp;
    s.attemptIdentityTrusted = s.attemptFingerprint == fp;
    audit(storage::AuditEventType::IdentityAccepted, "identity.accepted", s.endpointKey, s.key,
          {{"fingerprint", fp}, {"mode", req.decision().pin() ? "pinned" : "this_session"}});
    s.lastError.Clear();
    s.userStopped = false;
    s.sched.reset();
    applyEvent(s, SessionEvent::UserAcceptedIdentity);
    s.attemptWatchdog->start(options_.attemptTimeoutMs);
    if (waiting) sendToWorker(s, m);
    else beginAttempt(s);
    publishSession(s);
    return {};
}

Status Core::disconnectSession(SessionRt& s, v1::DisconnectReason reason) {
    s.userStopped = true;
    s.acceptedFingerprint.clear();
    s.reconnectTimer->stop();
    s.attemptWatchdog->stop();
    s.wakeTimer->stop();
    if (focused_ == s.key) releaseInput(s);
    const bool wasConnected = session::isConnected(s.sm.state());
    if (s.worker) {
        v1::CoreToWorker m;
        m.mutable_disconnect()->set_reason(reason);
        sendToWorker(s, m);
    }
    if (wasConnected) applyEvent(s, SessionEvent::DisconnectRequested);
    teardownWorker(s, true);
    dropSurfaces(s);
    forceOffline(s);
    s.connectedSinceMs = 0;
    s.reconnectAttempt = 0;
    s.pendingAuth.Clear();
    s.identityPending = false;
    if (wasConnected)
        audit(storage::AuditEventType::Disconnect, "session.disconnected", s.endpointKey, s.key,
              {{"reason", reason == v1::DISCONNECT_REASON_CONTROLLER_LOCK ? "controller_lock" : "user"}});
    publishSession(s);
    publishEndpoint(s.endpointKey);
    return {};
}

void Core::removeSession(const std::string& key) {
    auto it = sessions_.find(key);
    if (it == sessions_.end()) return;
    SessionRt& s = *it->second;
    disconnectSession(s, v1::DISCONNECT_REASON_USER);
    if (focused_ == key) setFocus({});
    publishSession(s, true);
    if (s.server) {
        s.server->close();
        s.server->deleteLater();
    }
    s.reconnectTimer->deleteLater();
    s.wakeTimer->deleteLater();
    s.attemptWatchdog->deleteLater();
    if (s.agentTimer) s.agentTimer->deleteLater();
    sessions_.erase(it);
}

v1::StateEvent Core::identityRequestEvent(const SessionRt& s) const {
    v1::StateEvent ev;
    auto* r = ev.mutable_identity_decision_requested();
    r->set_session_id(s.key);
    r->set_endpoint_id(s.endpointKey);
    *r->mutable_observed() = s.pendingIdentity;  // identity (fingerprint, subject, ...) + changed_from_pinned
    r->set_pinned_fingerprint_sha256(s.identityPin);
    return ev;
}

v1::StateEvent Core::credentialPromptEvent(const SessionRt& s) const {
    v1::StateEvent ev;
    auto* p = ev.mutable_credential_prompt_requested();
    p->set_session_id(s.key);
    p->set_endpoint_id(s.endpointKey);
    *p->mutable_request() = s.pendingAuth;
    p->set_credential_id(s.profile.credential_id());
    return ev;
}

// A client that subscribes late still learns about sessions waiting for a decision.
void Core::sendPendingPrompts(ClientState& c) {
    for (const auto& [k, s] : sessions_) {
        v1::StateEvent ev;
        if (s->sm.state() == SessionState::IdentityBlocked && s->identityPending) ev = identityRequestEvent(*s);
        else if (s->sm.state() == SessionState::AuthRequired && s->pendingAuth.request_id() != 0) ev = credentialPromptEvent(*s);
        else continue;
        ev.set_sequence(++eventSeq_);
        ev.set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
        v1::CoreToClient out;
        *out.mutable_event() = std::move(ev);
        (void)c.conn->send(out);
    }
}

// ---------------- visibility, audio, focus, input, shield ----------------

v1::VisibilityTier Core::effectiveTier(const SessionRt& s) const {
    if (shieldActive()) return v1::VISIBILITY_TIER_SHIELDED;
    if (focused_ == s.key) return v1::VISIBILITY_TIER_FOCUSED;
    if (s.outputSuppressedByUser) return v1::VISIBILITY_TIER_HIDDEN_PERSISTENT;
    if (s.requestedTier == v1::VISIBILITY_TIER_FOCUSED) return v1::VISIBILITY_TIER_VISIBLE;  // only core grants focus
    return s.requestedTier;
}

void Core::applyVisibility(SessionRt& s, bool force) {
    if (!session::isConnected(s.sm.state())) return;
    const auto tier = effectiveTier(s);
    const bool hidden = tier == v1::VISIBILITY_TIER_HIDDEN_PERSISTENT;
    if (hidden && s.sm.state() == SessionState::ConnectedBackground) applyEvent(s, SessionEvent::OutputSuppress);
    if (!hidden && tier != v1::VISIBILITY_TIER_SHIELDED && s.sm.state() == SessionState::OutputSuppressed)
        applyEvent(s, SessionEvent::OutputResume);
    if (!force && tier == s.appliedTier) return;
    v1::CoreToWorker m;
    m.mutable_set_visibility()->set_tier(tier);
    if (sendToWorker(s, m)) s.appliedTier = tier;
}

void Core::applyAudio() {
    for (auto& [k, s] : sessions_) {
        if (!session::isConnected(s->sm.state())) continue;
        const std::string& owner = audioPinned_.empty() ? focused_ : audioPinned_;
        const int play = (!shieldActive() && !muteAll_ && owner == k) ? 1 : 0;
        if (s->audioSent == play) continue;
        v1::CoreToWorker m;
        auto* p = m.mutable_set_audio_policy()->mutable_policy();
        p->set_mode(play ? (audioPinned_.empty() ? v1::AUDIO_MODE_FOLLOW_FOCUS : v1::AUDIO_MODE_PINNED)
                         : v1::AUDIO_MODE_MUTED);
        p->set_playback_enabled(play == 1);
        p->set_volume(play ? 1.0f : 0.0f);
        if (sendToWorker(*s, m)) s->audioSent = play;
    }
}

void Core::releaseInput(SessionRt& s) {
    v1::CoreToWorker m;
    m.mutable_release_all_input()->set_session_id(s.key);
    sendToWorker(s, m);
}

void Core::setFocus(const std::string& sessionKeyIn, const v1::FocusState* reported) {
    std::string key = sessionKeyIn;
    if (!key.empty() && (shieldActive() || !sessionByKey(key))) key.clear();  // fail closed
    if (reported) reportedFocus_ = *reported;
    else reportedFocus_.Clear();
    const std::string old = focused_;
    if (old != key) {
        // Safe transition (§13, Appendix B): release everything on the old target first.
        if (auto* o = sessionByKey(old)) {
            releaseInput(*o);
            focused_.clear();
            applyEvent(*o, SessionEvent::FocusLeft);
            applyVisibility(*o);
            publishSession(*o);
        }
        focused_ = key;
        if (auto* n = sessionByKey(key)) {
            if (n->sm.state() == SessionState::OutputSuppressed) {
                n->outputSuppressedByUser = false;
                applyEvent(*n, SessionEvent::OutputResume);
            }
            applyEvent(*n, SessionEvent::FocusEntered);
            applyVisibility(*n);
            publishSession(*n);
        }
        count("focus_switches");
        applyAudio();
    }
    v1::StateEvent ev;
    *ev.mutable_focus_changed()->mutable_focus() = focusState();
    broadcast(std::move(ev));
}

void Core::routeInput(const v1::InputEnvelope& input) {
    std::string key;
    switch (input.event_case()) {
        case v1::InputEnvelope::kKeyboard: key = input.keyboard().session_id(); break;
        case v1::InputEnvelope::kPointer: key = input.pointer().session_id(); break;
        case v1::InputEnvelope::kReleaseAll: key = input.release_all().session_id(); break;
        default: return;
    }
    auto* s = sessionByKey(key);
    if (!s) {
        count("input_dropped");
        return;
    }
    if (input.event_case() == v1::InputEnvelope::kReleaseAll) {  // releasing is always safe
        releaseInput(*s);
        return;
    }
    if (!inputEligible(*s)) {
        ++s->inputDropped;
        count("input_dropped");
        return;
    }
    v1::CoreToWorker m;
    *m.mutable_input() = input;
    if (sendToWorker(*s, m)) {
        ++s->inputForwarded;
        count("input_forwarded");
    }
}

void Core::setShield(bool manual, bool controllerLocked) {
    const bool was = shieldActive();
    const bool lockChanged = controllerLocked != controllerLocked_;
    shieldManual_ = manual;
    controllerLocked_ = controllerLocked;
    const bool now = shieldActive();
    if (lockChanged) {
        if (controllerLocked)
            for (auto& [k, s] : sessions_) s->acceptedFingerprint.clear();
        if (vault_) {
            if (controllerLocked) (void)vault_->onControllerLocked(vault::ControllerLockPolicy::ShieldedPersistence);
            else vault_->onControllerUnlocked();
        }
        audit(controllerLocked ? storage::AuditEventType::ControllerLock : storage::AuditEventType::ControllerUnlock,
              controllerLocked ? "controller.locked" : "controller.unlocked", {}, {});
    }
    if (was != now) {
        if (now) {
            // §14.6: block input first, then suppress output, mute, and drop clipboard history.
            for (auto& [k, s] : sessions_) releaseInput(*s);
            const std::string old = focused_;
            focused_.clear();
            reportedFocus_.Clear();
            for (auto& [k, s] : sessions_) {
                if (k == old) applyEvent(*s, SessionEvent::FocusLeft);
                applyEvent(*s, SessionEvent::Shield);
                applyVisibility(*s);
            }
            broker_.onControllerLocked(clipboard::Clock::now());
            deliveries_.clear();
            count("shield_activations");
        } else {
            // §5.11: restore output, but the input target stays "none" until the user focuses.
            for (auto& [k, s] : sessions_) {
                applyEvent(*s, SessionEvent::Unshield);
                applyVisibility(*s);
            }
        }
        applyAudio();
        log::info(kLog, "shield.changed", {{"active", now}, {"controller_locked", controllerLocked_}});
    }
    if (controllerLocked && lockChanged) {
        std::vector<std::string> toDrop;
        for (auto& [k, s] : sessions_)
            if (s->profile.persistence_policy() == v1::PERSISTENCE_POLICY_SENSITIVE_DISCONNECT_ON_LOCK &&
                s->sm.state() != SessionState::Offline)
                toDrop.push_back(k);
        for (const auto& k : toDrop)
            if (auto* s = sessionByKey(k)) disconnectSession(*s, v1::DISCONNECT_REASON_CONTROLLER_LOCK);
    }
    if (was != now || lockChanged) {
        v1::StateEvent ev;
        ev.mutable_shield_changed()->set_shield_active(now);
        ev.mutable_shield_changed()->set_controller_locked(controllerLocked_);
        ev.mutable_shield_changed()->set_vault_locked(!vault_ || !vault_->isUnlocked());
        broadcast(std::move(ev));
        v1::StateEvent fe;
        *fe.mutable_focus_changed()->mutable_focus() = focusState();
        broadcast(std::move(fe));
        for (auto& [k, s] : sessions_) publishSession(*s);
    }
}

// ---------------- wake + reachability ----------------

Status Core::wake(const v1::Endpoint& e, ResultMap* result) {
    if (!e.has_wake_on_lan() || e.wake_on_lan().mac_address().empty())
        return fail(ErrorCode::InvalidArgument, "endpoint has no Wake-on-LAN configuration");
    const auto& w = e.wake_on_lan();
    if (!w.relay_id().empty() || !w.relay_address().empty())
        // rws::companion_client needs an enrolled controller identity (certificate + key in the vault
        // and the relay's pinned fingerprint). Core has no enrolment API/storage for that yet, so this
        // stays an explicit refusal rather than a half-wired path.
        return fail(ErrorCode::Unsupported,
                    "relay wake needs an enrolled relay identity; rws-core has no relay enrolment data yet "
                    "(configure direct Wake-on-LAN or wake via the companion tooling)");
    auto mac = wol::MacAddress::parse(w.mac_address());
    if (!mac) return std::unexpected(mac.error());
    auto sr = ensureSession(e);
    if (!sr) return std::unexpected(sr.error());
    SessionRt& s = **sr;
    if (s.sm.state() != SessionState::Offline) return fail(ErrorCode::AlreadyExists, "session is already active");
    s.userStopped = false;
    s.sched.reset();
    s.lastError.Clear();
    applyEvent(s, SessionEvent::WakeRequested);
    publishSession(s);
    publishEndpoint(s.endpointKey);

    wol::WakeRequest req;
    req.mac = *mac;
    if (w.port() != 0 && w.port() <= 65535) req.ports = {static_cast<std::uint16_t>(w.port())};
    if (!w.broadcast_address().empty()) req.extraAddresses.push_back(w.broadcast_address());
    const int timeoutS = w.wake_timeout_s() ? static_cast<int>(std::min<std::uint32_t>(w.wake_timeout_s(), 3600))
                                            : options_.defaultWakeTimeoutS;
    const std::string key = s.key;
    QPointer<Core> self(this);
    QThreadPool::globalInstance()->start([self, key, req, timeoutS] {
        auto report = wol::sendWake(req);
        const bool sent = report && report->anyPacketSent();
        const int packets = report ? report->packetsSent : 0;
        const std::string reason = report ? "no wake packet could be sent" : report.error().message;
        if (!self) return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, key, sent, packets, reason, timeoutS] {
                if (!self) return;
                auto* sp = self->sessionByKey(key);
                if (!sp || sp->sm.state() != SessionState::Waking) return;
                if (!sent) {
                    sp->lastError.set_code(v1::ERROR_CODE_IO_ERROR);
                    sp->lastError.set_message(reason);
                    self->forceOffline(*sp);
                    self->publishSession(*sp);
                    return;
                }
                // Packets left the controller; that says nothing about the endpoint being awake.
                self->audit(storage::AuditEventType::EndpointWake, "endpoint.wake_sent", sp->endpointKey, sp->key,
                            {{"mechanism", "direct"}, {"byte_count", std::to_string(packets)}});
                self->count("wake_packets_sent", packets);
                self->applyEvent(*sp, SessionEvent::WakePacketSent);
                sp->wakeDeadlineMs = self->uptime_.elapsed() + qint64{timeoutS} * 1000;
                sp->wakeTimer->start(self->options_.wakeProbeIntervalMs);
                self->publishSession(*sp);
                self->probeTick(*sp);
            },
            Qt::QueuedConnection);
    });
    (*result)["status"] = "wake_requested";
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
        publishSession(s);
        publishEndpoint(s.endpointKey);
        return;
    }
    auto eit = endpoints_.find(s.endpointKey);
    if (eit == endpoints_.end()) return;
    if (s.profile.protocol() == v1::PROTOCOL_FAKE) {  // simulated endpoint: nothing to probe
        s.wakeTimer->stop();
        beginAttempt(s);
        return;
    }
    if (s.probeInFlight) return;
    s.probeInFlight = true;
    auto [host, port] = targetOf(eit->second, s.profile);
    const std::string key = s.key;
    QPointer<Core> self(this);
    QThreadPool::globalInstance()->start([self, key, host, port] {
        network::ProbeOptions po;
        po.timeout = std::chrono::milliseconds(1000);
        auto r = network::tcpProbe(host, port, po);
        const bool ok = r && r->serviceReachable();
        if (!self) return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, key, ok] {
                if (!self) return;
                auto* sp = self->sessionByKey(key);
                if (!sp) return;
                sp->probeInFlight = false;
                self->count("wake_probes");
                if (!ok || sp->sm.state() != SessionState::Probing || sp->workerLive) return;
                sp->wakeTimer->stop();
                self->beginAttempt(*sp);
            },
            Qt::QueuedConnection);
    });
}

// ---------------- clipboard ----------------

clipboard::TrustZone Core::zoneOf(const std::string& endpointKey) const {
    auto it = endpoints_.find(endpointKey);
    if (it == endpoints_.end()) return clipboard::TrustZone::Untrusted;
    switch (it->second.trust_zone()) {
        case v1::TRUST_ZONE_PERSONAL: return clipboard::TrustZone::Personal;
        case v1::TRUST_ZONE_WORK: return clipboard::TrustZone::Work;
        case v1::TRUST_ZONE_RESTRICTED: return clipboard::TrustZone::Production;
        case v1::TRUST_ZONE_CUSTOM: return clipboard::TrustZone::Lab;
        default: return clipboard::TrustZone::Untrusted;
    }
}

void Core::onWorkerClipboardOffer(SessionRt& s, const v1::ClipboardOffer& offer) {
    if (shieldActive() || offer.formats_size() > 16 || offer.offer_id().size() > 64) return;
    clipboard::OfferAnnouncement ann;
    ann.endpoint = persist::idFromBytes<EndpointId>(s.endpointKey);
    ann.session = s.id;
    ann.zone = zoneOf(s.endpointKey);
    ann.sizeBytes = offer.total_size_bytes();
    ann.sensitive = offer.sensitive();
    for (const auto& f : offer.formats()) {
        switch (f.format()) {
            case v1::CLIPBOARD_FORMAT_TEXT_UTF8: ann.formats.push_back(clipboard::ClipboardFormat::PlainText); break;
            case v1::CLIPBOARD_FORMAT_HTML: ann.formats.push_back(clipboard::ClipboardFormat::Html); break;
            case v1::CLIPBOARD_FORMAT_IMAGE_PNG: ann.formats.push_back(clipboard::ClipboardFormat::Image); break;
            case v1::CLIPBOARD_FORMAT_FILE_LIST: ann.formats.push_back(clipboard::ClipboardFormat::FileList); break;
            default: ann.formats.push_back(clipboard::ClipboardFormat::Other); break;
        }
    }
    const auto r = broker_.announceOffer(ann, clipboard::Clock::now());
    count(std::string("clipboard_offer_") + clipboard::toString(r.disposition));
    if (r.disposition != clipboard::OfferDisposition::Accepted &&
        r.disposition != clipboard::OfferDisposition::AcceptedNoText)
        return;
    offers_[r.entry] = OfferRef{r.entry, s.key, offer.offer_id()};
    while (offers_.size() > 64) offers_.erase(offers_.begin());
    if (r.needsContentFetch) {
        v1::CoreToWorker m;
        auto* q = m.mutable_clipboard_request();
        q->set_offer_id(offer.offer_id());
        q->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
        q->set_max_bytes(broker_.config().policy.maxTextBytes);
        sendToWorker(s, m);
    }
    v1::StateEvent ev;  // origin-tagged, content-free
    auto* o = ev.mutable_clipboard_offer();
    std::string id(16, '\0');
    for (int i = 0; i < 8; ++i) id[static_cast<std::size_t>(i)] = static_cast<char>((r.entry >> (8 * i)) & 0xff);
    o->set_offer_id(id);
    o->set_origin_session_id(s.key);
    o->set_origin_endpoint_id(s.endpointKey);
    *o->mutable_formats() = offer.formats();
    if (auto it = endpoints_.find(s.endpointKey); it != endpoints_.end()) {
        o->set_trust_zone(it->second.trust_zone());
        o->set_trust_zone_name(it->second.trust_zone_name());
    }
    o->set_total_size_bytes(offer.total_size_bytes());
    o->set_sensitive(offer.sensitive());
    broadcast(std::move(ev));
}

void Core::onWorkerClipboardData(SessionRt& s, const v1::ClipboardData& data) {
    if (data.error().code() != v1::ERROR_CODE_OK) return;
    for (auto& [entry, ref] : offers_) {
        if (ref.sessionKey != s.key || ref.workerOfferId != data.offer_id()) continue;
        auto r = broker_.provideContent(entry, data.data(), clipboard::Clock::now());
        count(r ? "clipboard_content_fetched" : "clipboard_content_rejected");
        return;
    }
}

void Core::onWorkerClipboardRequest(SessionRt& s, const v1::ClipboardRequest& req) {
    v1::CoreToWorker m;
    auto* d = m.mutable_clipboard_data();
    d->set_offer_id(req.offer_id());
    d->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
    auto it = deliveries_.find(req.offer_id());
    if (it == deliveries_.end() || it->second.targetSession != s.key || shieldActive() ||
        req.format() != v1::CLIPBOARD_FORMAT_TEXT_UTF8) {
        d->mutable_error()->set_code(v1::ERROR_CODE_NOT_FOUND);
        d->mutable_error()->set_message("no clipboard delivery pending for this session");
        sendToWorker(s, m);
        return;
    }
    d->set_data(std::string(it->second.text.view()));
    sendToWorker(s, m);
    vault::secureZero(d->mutable_data()->data(), d->data().size());
    deliveries_.erase(it);
    count("clipboard_deliveries");
}

Status Core::clipboardPaste(const Args& args, ResultMap* result) {
    if (shieldActive()) return fail(ErrorCode::Locked, "shield is active");
    auto* s = sessionByKey(focused_);
    if (!s || !session::isConnected(s->sm.state())) return fail(ErrorCode::Unavailable, "no connected focused endpoint");
    auto cur = broker_.current();
    if (!cur) return fail(ErrorCode::NotFound, "clipboard broker holds no item");
    auto cit = args.find("confirm");
    const bool confirmed = cit != args.end() && cit->second == "true";
    clipboard::PasteTarget target{persist::idFromBytes<EndpointId>(s->endpointKey), s->id, zoneOf(s->endpointKey)};
    auto out = broker_.requestPaste(cur->id, target, confirmed, clipboard::Clock::now());
    if (!out) return std::unexpected(out.error());
    (*result)["status"] = clipboard::toString(out->status);
    (*result)["origin_zone"] = clipboard::toString(out->origin.zone);
    (*result)["target_zone"] = clipboard::toString(target.zone);
    switch (out->status) {
        case clipboard::PasteStatus::Delivered: {
            auto id = ipc::generateToken(16);
            if (!id) return std::unexpected(id.error());
            v1::CoreToWorker m;
            auto* o = m.mutable_offer_clipboard();
            o->set_offer_id(*id);
            o->set_origin_endpoint_id(out->origin.endpoint.value.toBytes());
            auto* f = o->add_formats();
            f->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
            f->set_size_bytes(out->text.size());
            o->set_total_size_bytes(out->text.size());
            const std::uint64_t size = out->text.size();
            deliveries_.clear();  // one pending delivery at a time
            deliveries_[*id] = Delivery{std::move(out->text), s->key};
            if (!sendToWorker(*s, m)) return fail(ErrorCode::Unavailable, "worker not reachable");
            if (out->decision.crossesZones)
                audit(storage::AuditEventType::ClipboardCrossZone, "clipboard.crossed_zone", s->endpointKey, s->key,
                      {{"source_zone", clipboard::toString(out->origin.zone)},
                       {"target_zone", clipboard::toString(target.zone)},
                       {"format", "text"},
                       {"byte_count", std::to_string(size)}});
            return {};
        }
        case clipboard::PasteStatus::NeedsConfirmation:
            (*result)["status"] = "needs_confirmation";  // re-invoke with confirm=true after the user approved
            (*result)["accepted"] = "false";
            notify("warning", "Clipboard paste crosses trust zones and needs confirmation", s->endpointKey);
            return {};
        case clipboard::PasteStatus::SuppressedSameOrigin:
            (*result)["accepted"] = "false";
            return {};
        case clipboard::PasteStatus::Denied:
            return fail(ErrorCode::PermissionDenied, "clipboard transfer denied by trust-zone policy: " + out->decision.reason);
        case clipboard::PasteStatus::ContentNotFetched:
            return fail(ErrorCode::Unavailable, "clipboard content has not been fetched from its origin yet");
        default:
            return fail(ErrorCode::Unsupported, "clipboard format not supported");
    }
}

void Core::clipboardClear() {
    broker_.clearAll(clipboard::Clock::now());
    offers_.clear();
    deliveries_.clear();
    count("clipboard_clears");
}

}  // namespace rws::core
