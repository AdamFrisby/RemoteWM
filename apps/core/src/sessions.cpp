// Session manager, worker supervisor, focus/input routing, shield, wake, clipboard.
// frame_ring.h has a member named `slots`; it must precede Qt headers (Qt keyword macro).
#include <QCoreApplication>
#include <QFileInfo>
#include <QPointer>
#include <QThreadPool>
#include <algorithm>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/paths.h"
#include "remotewm/network/probe.h"
#include "remotewm/seamless/agent_client.h"
#include "remotewm/vault/credential_delivery.h"
#include "remotewm/wol/sender.h"
#include "worker_sandbox.h"

namespace remotewm::core {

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
        if (out.size() >= max)
            break;
        if (c >= 0x20 && c != 0x7f)
            out.push_back(static_cast<char>(c));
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
    // The endpoint's own session; projection transports of the same endpoint are separate sessions.
    for (auto& [k, s] : sessions_)
        if (s->endpointKey == endpointKey && s->projectionKey.empty())
            return s.get();
    return nullptr;
}

// Not shown by the active workspace? A projection is shown by a tile naming it (Tile.projection_id).
bool Core::hiddenByActiveWorkspace(const SessionRt& s) const {
    if (activeWorkspace_.empty())
        return false;
    if (s.projectionKey.empty())
        return !inActiveWorkspace(s.endpointKey);
    auto wit = workspaces_.find(activeWorkspace_);
    if (wit == workspaces_.end())
        return false;
    for (const auto& t : wit->second.tiles())
        if (t.projection_id() == s.projectionKey)
            return false;
    return true;
}

bool Core::inputEligible(const SessionRt& s) const {
    if (shieldActive() || focused_ != s.key || !s.sm.inputAllowed())
        return false;
    if (s.agentOnly ? !s.agent : (!s.worker || !s.helloOk))
        return false;                // agent only: its connection is the transport
    if (!s.projectionKey.empty()) {  // §14.8: input only into a Live projection (not while the endpoint is locked)
        auto pit = projections_.find(s.projectionKey);
        if (pit == projections_.end() || pit->second->p.state() != v1::PROJECTION_STATE_LIVE ||
            pit->second->p.view_only())
            return false;
    }
    auto it = s.profile.protocol_options().find("view_only");
    return it == s.profile.protocol_options().end() || it->second != "true";
}

v1::Session Core::toProto(const SessionRt& s, const ClientState* viewer) const {
    v1::Session out;
    out.set_id(s.key);
    out.set_endpoint_id(s.endpointKey);
    out.set_connection_profile_id(s.profile.id());
    out.set_projection_id(s.projectionKey);
    out.set_seamless_mode(s.seamlessMode);
    out.set_seamless_input(s.seamlessInput);
    out.set_seamless_protocol(static_cast<std::uint32_t>(std::max(0, s.agentProtocol)));
    out.set_can_drag_out(s.agent && s.agent->protocolVersion() >= 4 && s.agent->capabilities().dragOut);
    out.set_seamless_multi_input(s.agentMultiInput);
    out.set_desktop_channel(s.desktopChannel);
    out.set_process_playback(s.processPlayback);
    out.set_can_receive_microphone(microphoneAllowed(s));
    out.set_web_links_ready(webLinksAllowed(s) && (s.desktopAllowed & 8));
    out.set_microphone_ready((s.desktopAllowed & 4) != 0);
    out.set_playback_window(s.playbackWindow);
    out.set_playback_source_failed(s.playbackFailed);
    out.set_host_clipboard_ready((s.desktopAllowed & 1) != 0);
    out.set_host_sound_ready((s.desktopAllowed & 2) != 0);
    out.set_can_control_app_audio(s.agentProtocol >= 3 && s.agentAppAudio);
    out.set_can_launch_apps(s.agentApps || (railActive(s) && remoteAppProfile(s.endpointKey) != nullptr));
    out.set_seamless_source(s.agent && !s.seamlessMode.empty() && s.seamlessMode != "unsupported" ? "agent"
                            : railActive(s)                                                       ? "rail"
                                                                                                  : "");
    out.set_rail_state(s.railState);
    out.set_connect_detail(s.connectDetail);
    out.set_rail_detail(s.railDetail);
    out.set_state(static_cast<v1::SessionState>(static_cast<int>(s.sm.state()) + 1));
    out.set_visibility(session::isConnected(s.sm.state()) ? effectiveTier(s) : v1::VISIBILITY_TIER_DISCONNECTED);
    if (s.haveCaps)
        *out.mutable_capabilities() = s.caps;
    // A legacy shell (no accepts_fd_rings) cannot open an fd-only surface: do not list it.
    const bool hideFd = hidesFdSurfaces(viewer);
    for (const auto& [k, surf] : s.surfaces)
        if (!hideFd || !s.surfaceFds.count(k))
            *out.add_surfaces() = surf;
    if (s.lastError.code() != v1::ERROR_CODE_OK)
        *out.mutable_last_error() = s.lastError;
    if (s.haveIdentity)
        *out.mutable_peer_identity() = s.identity;
    *out.mutable_metrics() = s.metrics;
    out.set_remote_locked(s.remoteLocked);
    out.set_remote_console(s.remoteConsole);
    out.set_input_enabled(inputEligible(s));
    out.set_reconnect_attempt(s.reconnectAttempt);
    out.set_connected_since_unix_ms(s.connectedSinceMs);
    if (s.proc && s.proc->state() == QProcess::Running)
        out.set_worker_pid(static_cast<std::uint32_t>(s.proc->processId()));
    if (s.sm.state() == SessionState::AuthRequired)
        out.set_pending_auth_request_id(s.pendingAuth.request_id());
    if (s.sm.state() == SessionState::IdentityBlocked)
        out.set_pending_identity_request_id(std::max<std::uint64_t>(1, s.pendingIdentity.request_id()));
    // Clients that present window surfaces learn which surface backs each window (the surface
    // itself follows as surface_changed, with its descriptor).
    const bool windowIds = viewer && viewer->subscribed && viewer->windowSurfaces;
    for (const auto& [id, w] : s.windows) {
        auto* win = out.add_windows();
        *win = w;
        if (windowIds)
            if (auto it = s.windowSurfaceIds.find(id); it != s.windowSurfaceIds.end())
                win->set_surface_id(it->second);
    }
    // Freshness (§10.3): shells must never present cached pixels as live.
    session::FreshnessInputs fi;
    fi.state = s.sm.state();
    fi.shielded = shieldActive();
    fi.now = session::Millis{uptime_.elapsed()};
    if (s.lastFrameMs >= 0)
        fi.lastFrameAt = session::Millis{s.lastFrameMs};
    fi.showCachedWhenOffline = true;
    const auto fr = session::classifyFreshness(fi);
    out.set_freshness(std::string(session::toString(fr.freshness)));
    out.set_stale(!fr.looksLive);
    out.set_last_frame_age_ms(
        s.lastFrameMs >= 0 ? static_cast<std::uint64_t>(std::max<qint64>(0, uptime_.elapsed() - s.lastFrameMs)) : 0);
    out.set_reconnect_count(s.reconnectCount);
    if (s.audioRegistered)
        *out.mutable_audio() = s.audio;
    if (s.haveAudioOutput && session::isConnected(s.sm.state())) {
        static const char* kStates[] = {"", "idle", "playing", "muted", "no_audio_server", "not_built"};
        auto* a = out.mutable_audio();
        const int st = static_cast<int>(s.audioOutput.output_state());
        a->set_output_state(st >= 0 && st <= 5 ? kStates[st] : "");
        a->set_output_muted(s.audioOutput.muted());
        a->set_output_volume(s.audioOutput.volume());
        a->set_output_detail(s.audioOutput.detail());
        a->set_sample_rate(s.audioOutput.sample_rate());
        a->set_channels(s.audioOutput.channels());
    }
    out.set_drive_directory(s.driveDirectory);
    out.set_drive_read_only(s.driveReadOnly);
    if (s.haveMonitorLayout)
        *out.mutable_monitor_layout() = s.monitorLayout;
    if (s.haveDisplayResult)
        *out.mutable_last_display_result() = s.displayResult;
    out.set_hidden_by_workspace(s.hiddenByWorkspace);
    out.set_target_fps(session::isConnected(s.sm.state()) ? s.targetFpsSent : 0);
    if (auto eit = endpoints_.find(s.endpointKey); eit != endpoints_.end())
        out.set_persistence_policy(
            static_cast<v1::PersistencePolicy>(static_cast<int>(persistenceOf(eit->second, s.profile)) + 1));
    return out;
}

// session_changed is built per kind of viewer (legacy shell / window-surface client), once each.
void Core::publishSession(SessionRt& s, bool removed) {
    scheduleSaveWantedSessions();
    const std::uint64_t seq = ++eventSeq_;
    const auto now = static_cast<std::uint64_t>(uptime_.nsecsElapsed());
    std::optional<v1::CoreToClient> variants[4];
    for (auto& [conn, c] : clients_) {
        if (!c.subscribed)
            continue;
        auto& out = variants[(hidesFdSurfaces(&c) ? 2 : 0) + (c.windowSurfaces ? 1 : 0)];
        if (!out) {
            out.emplace();
            auto* ev = out->mutable_event();
            ev->set_sequence(seq);
            ev->set_monotonic_time_ns(now);
            *ev->mutable_session_changed()->mutable_session() = toProto(s, &c);
            ev->mutable_session_changed()->set_removed(removed);
        }
        (void)conn->send(*out);
    }
}

bool Core::applyEvent(SessionRt& s, SessionEvent e) {
    auto r = s.sm.apply(e);
    if (!r)
        return false;
    if (r->stateChanged)
        noteState(s);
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
    s.acceptedGatewayFingerprint.clear();
    static const SessionEvent order[] = {SessionEvent::Disconnected,  SessionEvent::DisconnectRequested,
                                         SessionEvent::TransportLost, SessionEvent::ReconnectExhausted,
                                         SessionEvent::ProbeTimeout,  SessionEvent::WorkerCrashed};
    for (int round = 0; round < 4 && s.sm.state() != SessionState::Offline; ++round)
        for (auto e : order)
            if (s.sm.state() != SessionState::Offline && s.sm.canApply(e)) {
                applyEvent(s, e);
                break;
            }
    if (s.sm.state() != SessionState::Offline)
        s.sm = session::SessionStateMachine(SessionState::Offline, shieldActive());
}

Result<SessionRt*> Core::ensureSession(const v1::Endpoint& e) {
    const v1::ConnectionProfile* profile = nullptr;
    for (const auto& p : e.profiles())
        if (p.is_default() || !profile)
            profile = (p.is_default() || !profile) ? &p : profile;
    // Tier 1 (ADR 0011): an endpoint reached only through its companion's seamless tunnel needs no profile.
    v1::ConnectionProfile hostProfile;
    if (!profile) {
        const auto comp = companionForEndpoint(e.id());
        std::string view;
        for (const auto& tag : e.tags())
            if (tag.starts_with("remotewm:view="))
                view = tag.substr(14);
        for (const auto& tag : e.tags()) {
            if (tag == "remotewm:clipboard") {
                hostProfile.mutable_clipboard_policy()->set_direction(v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL);
                hostProfile.mutable_clipboard_policy()->set_allow_text(true);
            }
        }
        const bool windows = comp && comp->record.has(companion_client::Scope::SeamlessWindows);
        const bool desktop = comp && comp->record.has(companion_client::Scope::Stream);
        if ((!windows && view != "desktop") || (!desktop && (view == "desktop" || view == "both")))
            return fail(ErrorCode::InvalidArgument, "endpoint needs a profile or an enrolled Host with the requested scopes");
        if (view == "apps")
            (*hostProfile.mutable_protocol_options())["desktop_session"] = "off";
        if (view == "desktop")
            (*hostProfile.mutable_protocol_options())["seamless_agent"] = "off";
        profile = &hostProfile;
    }
    if (auto* existing = sessionForEndpoint(e.id())) {
        if (existing->sm.state() == SessionState::Offline)
            existing->profile = *profile;
        return existing;
    }
    auto* raw = createSession(e.id(), *profile);
    if (auto it = tierByEndpoint_.find(e.id()); it != tierByEndpoint_.end())
        raw->requestedTier = it->second;
    publishEndpoint(e.id());
    return raw;
}

SessionRt* Core::createSession(const std::string& endpointKey, const v1::ConnectionProfile& profile) {
    auto s = std::make_unique<SessionRt>();
    s->id = SessionId::generate();
    s->key = s->id.value.toBytes();
    s->endpointKey = endpointKey;
    s->profile = profile;
    s->sm = session::SessionStateMachine(SessionState::Offline, shieldActive());
    {
        session::ReconnectPolicy policy;
        policy.slowRetryFloor = session::Millis{std::max(100, options_.slowRetryFloorMs)};
        s->sched = session::ReconnectScheduler(policy);
    }
    const std::string key = s->key;
    s->reconnectTimer = new QTimer(this);
    s->reconnectTimer->setSingleShot(true);
    connect(s->reconnectTimer, &QTimer::timeout, this, [this, key] {
        if (auto* sp = sessionByKey(key); sp && !sp->userStopped && !sleeping_ &&  // asleep: the resume pass retries

                                          (sp->sm.state() == SessionState::Reconnecting ||
                                           (sp->sm.state() == SessionState::Probing && !sp->workerLive))) {
            count("reconnect_attempts");
            beginAttempt(*sp);
        }
    });
    s->wakeTimer = new QTimer(this);
    connect(s->wakeTimer, &QTimer::timeout, this, [this, key] {
        if (auto* sp = sessionByKey(key))
            probeTick(*sp);
    });
    s->attemptWatchdog = new QTimer(this);
    s->attemptWatchdog->setSingleShot(true);
    connect(s->attemptWatchdog, &QTimer::timeout, this, [this, key] {
        auto* sp = sessionByKey(key);
        if (!sp)
            return;
        const auto st = sp->sm.state();
        if (st != SessionState::Probing && st != SessionState::Authenticating && st != SessionState::Connecting &&
            st != SessionState::Reconnecting)
            return;
        if (st == SessionState::Probing && sp->wakeTimer->isActive())
            return;  // wake has its own deadline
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
    return raw;
}

std::pair<std::string, std::uint16_t> Core::targetOf(const v1::Endpoint& e, const v1::ConnectionProfile& p) {
    std::string host = p.host();
    if (host.empty() && e.addresses_size() > 0)
        host = e.addresses(0);
    std::uint32_t port = p.port();
    if (port == 0)
        port = p.protocol() == v1::PROTOCOL_RDP ? 3389 : 5900;
    return {host, static_cast<std::uint16_t>(std::min<std::uint32_t>(port, 65535))};
}

Status Core::connectEndpoint(const v1::Endpoint& e, bool userRequested) {
    auto sr = ensureSession(e);
    if (!sr)
        return std::unexpected(sr.error());
    SessionRt& s = **sr;
    if (userRequested) {  // explicit user action: lifts every "stay disconnected" latch
        s.userRequested = true;
        s.userDisconnected = false;
        s.endOfDay = false;
    }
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
    if (s.sm.state() != SessionState::Offline)
        return {};  // already active: idempotent
    s.userStopped = false;
    s.sched.reset();
    s.hadStableConnection = false;
    s.reconnectAttempt = 0;
    s.lastError.Clear();
    s.pendingAuth.Clear();
    s.identityPending = false;
    bool warnRdp = false;
    s.agentOnly = s.projectionKey.empty() && agentOnlyFor(e, s.profile, s.desktopRequested, &warnRdp);
    // ADR 0013: a companion that grants `stream` shows the desktop through the native stream (RDP/VNC as fallback).
    s.streamActive = false;
    s.streamSecret.reset();
    s.streamState.clear();
    s.streamDetail.clear();
    s.streamEverUp = false;
    s.streamWanted = s.projectionKey.empty() && streamWantedFor(e, s.profile, &s.streamDetail);
    if (!s.streamWanted && !s.agentOnly && s.profile.protocol() == v1::PROTOCOL_UNSPECIFIED)
        return fail(ErrorCode::Unavailable, "RemoteWM Host desktop unavailable: " + s.streamDetail);
    if (s.streamWanted) {
        s.agentOnly = false;
        warnRdp = false;  // the stream mirrors the console session; no RDP login takes it over
    }
    if (warnRdp)
        notify(
            "warning",
            "Opening an RDP session to " + e.display_name().substr(0, 80) +
                " although remotewm-host is installed there: on client Windows an RDP login as the same user takes "
                "over the "
                "console session that remotewm-host shows (its windows go away until you sign in at the console again)",
            e.id());
    applyEvent(s, SessionEvent::ConnectRequested);
    beginAttempt(s);
    publishSession(s);
    return {};
}

void Core::beginAttempt(SessionRt& s) {
    s.attemptWatchdog->start(options_.attemptTimeoutMs);
    if (s.agentOnly)
        return beginAgentOnlyAttempt(s);  // tier 1: the companion's seamless tunnel is the transport
    if (s.streamWanted && s.streamState != "fallback")
        return beginStreamAttempt(s);  // ADR 0013 (stream.cpp)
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
        case v1::PROTOCOL_RDP:
            exe = "remotewm-rdp-worker";
            break;
        case v1::PROTOCOL_VNC:
        case v1::PROTOCOL_COMPANION_RFB:
            exe = "remotewm-vnc-worker";
            break;
        case v1::PROTOCOL_REMOTEWM_STREAM:
            exe = "remotewm-stream-worker";
            break;
        case v1::PROTOCOL_FAKE:
            exe = "remotewm-mock-worker";
            break;
        default:
            return fail(ErrorCode::InvalidArgument, "connection profile has no protocol");
    }
    const QString dir = options_.workerDir.isEmpty() ? QCoreApplication::applicationDirPath() : options_.workerDir;
    const QString path = workerExecutablePath(dir, exe);
    if (!QFileInfo(path).isExecutable())
        return fail(ErrorCode::Unavailable, std::string("worker executable not found: ") + exe);
    auto token = ipc::generateToken();
    if (!token)
        return std::unexpected(token.error());
    s.token = *token;
    const std::string key = s.key;
    if (!s.server) {
        s.server = new ipc::Server(this);
        connect(s.server, &ipc::Server::newConnection, this, [this, key](ipc::Connection* conn) {
            if (auto* sp = sessionByKey(key))
                onWorkerConnection(*sp, conn);
            else
                conn->deleteLater();
        });
    }
    const QString sock = ipc::workerSocketPath(s.id);
    if (!s.server->isListening())
        if (auto st = s.server->listen(sock); !st)
            return st;

    auto* proc = new QProcess(this);
    s.proc = proc;
    proc->setProgram(path);
    proc->setArguments({"--session-id", QString::fromStdString(s.id.toString()), "--ipc", sock, "--token-stdin"});
    // Worker log lines (stderr) go to core's stderr (the journal under systemd) and into the ring that
    // `remotewm diagnostics collect` / "Report a problem" bundle, redacted like core's own lines.
    proc->setProcessChannelMode(QProcess::SeparateChannels);
    proc->setStandardOutputFile(QProcess::nullDevice());
    // canReadLine()/readLine() below work on the current read channel: it must be stderr, or nothing drains the
    // pipe and a chatty worker (FreeRDP's WLog) blocks on a full stderr pipe.
    proc->setReadChannel(QProcess::StandardError);
    prepareWorkerProcess(proc);  // Windows: job object + process creation policies (ADR 0016)
    connect(proc, &QProcess::readyReadStandardError, this, [proc] {
        while (proc->canReadLine())
            appendLogLine(proc->readLine(4096).trimmed().toStdString());
        if (proc->bytesAvailable() > 4096)  // a line without end: do not let it grow
            appendLogLine(proc->read(4096).toStdString());
    });
    connect(proc, &QProcess::finished, this, [this, key, proc](int, QProcess::ExitStatus) {
        if (auto* sp = sessionByKey(key); sp && sp->proc == proc)
            onWorkerGone(*sp, true);
    });
    connect(proc, &QProcess::errorOccurred, this, [this, key, proc](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart)
            return;
        if (auto* sp = sessionByKey(key); sp && sp->proc == proc)
            onWorkerGone(*sp, true);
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
        if (auto* sp = sessionByKey(key); sp && sp->proc == proc && !sp->helloOk)
            onWorkerGone(*sp, true);
    });
    return {};
}

void Core::teardownWorker(SessionRt& s, bool graceful) {
    transfersSessionGone(s, false, {});  // RDP file clipboard transfers end with the worker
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
            if (graceful)
                QTimer::singleShot(1500, p, [p] { p->kill(); });
            else
                p->kill();
        } else {
            p->deleteLater();
        }
    }
    s.helloOk = false;
    s.workerLive = false;
    s.workerFdCredentials = s.workerFdRings = s.warnedInlineCredential = false;
    s.haveAudioOutput = s.haveMonitorLayout = s.haveDisplayResult = false;
    s.workerAwaitsIdentity = false;
    s.appliedTier = v1::VISIBILITY_TIER_UNSPECIFIED;
    s.audioSent.clear();
    s.targetFpsSent = 0;
}

bool Core::sendToWorker(SessionRt& s, v1::CoreToWorker& msg, bool sensitive) {
    if (!s.worker || !s.worker->isOpen())
        return false;
    msg.set_sequence(++s.txSeq);
    return (sensitive ? s.worker->sendSensitive(msg) : s.worker->send(msg)).has_value();
}

// AUTH-006/007 (security review 2026-12-05 finding 3): the secret travels through the one-shot
// descriptor attached to ProvideCredential. A worker that did not declare support is refused at
// its hello; only a core started with the test switch (Options::allowInlineWorkerCredentials)
// still serves it the inline form (wiped frame buffer), with a warning.
bool Core::sendCredentialToWorker(SessionRt& s, v1::CoreToWorker& msg, vault::SecureBuffer secret) {
    if (!s.worker || !s.worker->isOpen() || !msg.has_provide_credential())
        return false;
    msg.set_sequence(++s.txSeq);
    if (s.workerFdCredentials) {
        if (auto sent = vault::sendCredentialOneShot(*s.worker, msg, std::move(secret)); !sent) {
            log::warn(kLog, "credential.delivery_failed",
                      {{"session", s.id.toString()}, {"reason", sent.error().message}});
            count("credential_delivery_failures");
            return false;
        }
        count("credentials_delivered_fd");
        return true;
    }
    if (!options_.allowInlineWorkerCredentials) {  // unreachable: such a worker never passes its hello
        count("credential_delivery_failures");
        return false;
    }
    if (!s.warnedInlineCredential) {
        s.warnedInlineCredential = true;
        log::warn(
            kLog, "credential.inline_delivery_deprecated",
            {{"session", s.id.toString()},
             {"hint", "TEST MODE (--allow-inline-worker-credentials): worker did not declare accepts_fd_credentials"}});
    }
    auto* pc = msg.mutable_provide_credential();
    pc->set_inline_secret(secret.data(), secret.size());
    const bool ok = s.worker->sendSensitive(msg).has_value();
    vault::secureZero(pc->mutable_inline_secret()->data(), pc->inline_secret().size());
    count("credentials_delivered_inline");
    return ok;
}

void Core::sendConnect(SessionRt& s) {
    auto eit = endpoints_.find(s.endpointKey);
    if (eit == endpoints_.end())
        return;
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
    if (pin.empty())
        pin = persist::pinnedFingerprint(*store_, persist::idFromBytes<ConnectionProfileId>(p.id()));
    if (!s.acceptedFingerprint.empty())
        pin = s.acceptedFingerprint;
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
    if (!p.gateway_host().empty()) {  // UC-110: own account and own pin, never "the same credentials"
        c->set_gateway_username(p.gateway_username().empty() ? p.username() : p.gateway_username());
        c->set_gateway_domain(p.gateway_domain().empty() ? p.domain() : p.gateway_domain());
        std::string gpin = lower(gatewayPin(p.id()));
        if (!s.acceptedGatewayFingerprint.empty())
            gpin = s.acceptedGatewayFingerprint;
        c->set_gateway_pinned_fingerprint_sha256(gpin);
    }
    fillDriveRedirection(s, c);
    applyZoneClipboardPolicy(s, c->mutable_clipboard_policy());
    s.gatewayFingerprint.clear();
    s.gatewayTrusted = false;
    s.gatewayCredentialReleased = false;
    c->set_seamless_windows(p.seamless_windows());
    adjustConnectForRail(s, c);
    adjustConnectForStream(s, c);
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
    conn->onMessageWithFds<v1::WorkerToCore>(this,
                                             [this, key, conn](const v1::WorkerToCore& msg, ipc::ReceivedFds& fds) {
                                                 if (auto* sp = sessionByKey(key); sp && sp->worker == conn)
                                                     onWorkerMessage(*sp, msg, fds);
                                             });
    connect(conn, &ipc::Connection::disconnected, this, [this, key, conn] {
        auto* sp = sessionByKey(key);
        if (!sp || sp->worker != conn)
            return;
        sp->worker = nullptr;
        conn->deleteLater();
        onWorkerGone(*sp, true);
    });
}

void Core::onWorkerGone(SessionRt& s, bool crashed) {
    if (!s.workerLive)
        return;
    log::warn(kLog, "worker.gone", {{"session", s.id.toString()}, {"state", session::toString(s.sm.state())}});
    count("worker_exits");
    if (crashed && !s.userStopped)
        ++s.workerRestarts;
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
        // A killed worker cannot unlink a named ring; do it here so shm objects do not leak.
        // (A memfd ring has no name: it disappears with the last descriptor / mapping.)
        if (frame::isValidRingName(surf.shm().shm_name()))
            (void)frame::unlinkRing(surf.shm().shm_name());
        auto fit = s.surfaceFds.find(k);
        announceSurface(surf, fit != s.surfaceFds.end() ? fit->second.get() : -1, true);
    }
    s.surfaces.clear();
    s.surfaceFds.clear();
    for (auto& [id, w] : s.windows) {
        v1::StateEvent ev;
        ev.mutable_window_removed()->set_session_id(s.key);
        ev.mutable_window_removed()->set_window_id(id);
        broadcast(std::move(ev));
    }
    s.windows.clear();
}

void Core::onWorkerMessage(SessionRt& s, const v1::WorkerToCore& msg, ipc::ReceivedFds& fds) {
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
        // Secrets only travel through the one-shot descriptor (security review 2026-12-05 finding 3).
        // A worker that cannot take it is refused before it is told anything about the endpoint;
        // the inline path only exists behind the explicit test switch.
        if (!msg.hello().accepts_fd_credentials() && !options_.allowInlineWorkerCredentials) {
            hr->set_accepted(false);
            hr->mutable_error()->set_code(v1::ERROR_CODE_UNSUPPORTED);
            hr->mutable_error()->set_message(
                "worker must declare accepts_fd_credentials (one-shot credential descriptors)");
            sendToWorker(s, reply);
            s.worker->flush(200);
            count("workers_rejected_no_fd_credentials");
            log::error(kLog, "worker.fd_credentials_required",
                       {{"session", s.id.toString()},
                        {"hint",
                         "the worker did not declare WorkerHello.accepts_fd_credentials; inline secrets are test-only "
                         "(remotewm-core --allow-inline-worker-credentials)"}});
            v1::Error err;
            err.set_code(v1::ERROR_CODE_UNSUPPORTED);
            err.set_message(
                "worker does not accept one-shot credential descriptors; refusing to run it (inline secrets are "
                "test-only)");
            teardownWorker(s, false);
            dropSurfaces(s);
            onTransportDown(s, err, false, false);
            return;
        }
        hr->set_schema_version(*ver);
        sendToWorker(s, reply);
        s.helloOk = true;
        s.workerFdCredentials = msg.hello().accepts_fd_credentials();
        s.workerFdRings = msg.hello().publishes_fd_rings();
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
                case v1::WORKER_CONNECTION_STATE_AUTHENTICATING: {
                    const std::string detail = clean(c.detail(), 240);
                    const bool detailChanged = detail != s.connectDetail;
                    s.connectDetail = detail;
                    if (s.sm.state() == SessionState::Probing) {
                        applyEvent(s, SessionEvent::EndpointReachable);
                        publishSession(s);
                    } else if (detailChanged) {
                        publishSession(s);
                    }
                    break;
                }
                case v1::WORKER_CONNECTION_STATE_CONNECTED:
                    s.connectDetail.clear();
                    onTransportConnected(s);
                    break;
                case v1::WORKER_CONNECTION_STATE_DISCONNECTED:
                case v1::WORKER_CONNECTION_STATE_FAILED: {
                    // The worker gave up this attempt (e.g. its own timeout while the user was still
                    // reviewing the identity): it no longer waits for a CertificateDecision, so a later
                    // accept must start a fresh attempt instead of answering a dead request.
                    s.workerAwaitsIdentity = false;
                    s.connectDetail.clear();
                    v1::Error err = c.error();
                    err.set_message(clean(err.message()));
                    if (err.code() == v1::ERROR_CODE_OK) {
                        err.set_code(v1::ERROR_CODE_UNAVAILABLE);
                        err.set_message(c.detail().empty() ? "transport closed" : clean(c.detail()));
                    }
                    onTransportDown(s, err, c.state() == v1::WORKER_CONNECTION_STATE_DISCONNECTED || c.retryable(),
                                    false);
                    break;
                }
                default:
                    break;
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
            if (session::isConnected(s.sm.state())) {
                audioSessionUp(s);  // capability may have changed (e.g. audio renegotiated)
                applyVisibility(s);
            }
            publishSession(s);
            break;
        case W::kFrameSurfaceCreated: {
            const auto& f = msg.frame_surface_created();
            // Two transports, selected per worker: a sealed memfd attached to this very message
            // (ring_fd_attached; mandatory once the hello declared publishes_fd_rings), or the
            // legacy named POSIX shm ring. Never both, never a descriptor on a named announcement.
            const bool viaFd = f.ring_fd_attached();
            bool ok = f.surface_id().size() == 16 && f.width() != 0 && f.height() != 0 && f.width() <= 16384 &&
                      f.height() <= 16384 && f.buffer_count() != 0 && f.buffer_count() <= 16 &&
                      (s.surfaces.size() < 160 || s.surfaces.count(f.surface_id()));
            if (viaFd)
                ok = ok && f.shm_name().empty() && fds.size() == 1 &&
                     frame::checkRingFd(fds.peek(0), f.shm_size_bytes()).has_value();
            else
                ok = ok && !s.workerFdRings && fds.empty() && frame::isValidRingName(f.shm_name());
            if (!ok) {
                count("worker_protocol_violations");
                s.worker->reject(QStringLiteral("invalid surface announcement"));
                return;
            }
            v1::SurfaceInfo info;
            info.set_surface_id(f.surface_id());
            info.set_session_id(s.key);
            *info.mutable_shm() = f;
            info.mutable_shm()->set_ring_fd_attached(
                false);  // stored form: Snapshot / SessionChanged carry no descriptor
            // Window surfaces are core's own (seamless agent), except a RemoteApp window's own GFX surface that
            // the RDP worker publishes (ADR 0011): kept only for a window this session reported.
            if (!(f.window_id() != 0 && !s.agent && s.windows.count(f.window_id())))
                info.mutable_shm()->set_window_id(0);
            info.set_scale_percent(100);
            if (!s.projectionKey.empty())
                info.set_projection_id(s.projectionKey);
            s.surfaces[f.surface_id()] = info;
            int ringFd = -1;
            if (viaFd) {
                auto& slot = s.surfaceFds[f.surface_id()];
                // Replaces (closes) the previous generation's descriptor. Windows: the copy core keeps and relays has
                // only the rights a reader needs (ADR 0016).
                slot = vault::UniqueFd(frame::readerRingFd(fds.take(0)));
                if (!slot.valid()) {
                    s.surfaceFds.erase(f.surface_id());
                    s.surfaces.erase(f.surface_id());
                    count("worker_protocol_violations");
                    s.worker->reject(QStringLiteral("frame ring descriptor cannot be relayed"));
                    return;
                }
                ringFd = slot.get();
                count("surface_fds_received");
            } else {
                s.surfaceFds.erase(f.surface_id());
            }
            announceSurface(info, ringFd);
            break;
        }
        case W::kFrameSurfaceDestroyed: {
            auto it = s.surfaces.find(msg.frame_surface_destroyed().surface_id());
            if (it != s.surfaces.end() && it->second.shm().generation() == msg.frame_surface_destroyed().generation()) {
                auto fit = s.surfaceFds.find(it->first);
                announceSurface(it->second, fit != s.surfaceFds.end() ? fit->second.get() : -1, true);
                if (fit != s.surfaceFds.end())
                    s.surfaceFds.erase(fit);
                s.surfaces.erase(it);
            }
            break;
        }
        case W::kFrameReady: {
            const auto& f = msg.frame_ready();
            auto it = s.surfaces.find(f.surface_id());
            if (it == s.surfaces.end() || f.dirty_rects_size() > 64)
                break;
            it->second.set_last_frame_sequence(f.frame_sequence());
            if (!s.projectionKey.empty())
                projectionFrame(s);
            count("frames_relayed");
            noteFrame(s);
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
            if (it == s.surfaces.end())
                break;
            if (r.scale_percent() != 0)
                it->second.set_scale_percent(r.scale_percent());
            v1::StateEvent ev;  // metadata only (ring_fd_attached == false): the ring itself is unchanged
            *ev.mutable_surface_changed()->mutable_surface() = it->second;
            broadcast(std::move(ev));
            break;
        }
        case W::kMetricsUpdated:
            s.metrics = msg.metrics_updated();
            publishSession(s);
            break;
        case W::kRemoteSessionLocked: {
            // §14.5: reported, never "solved" by core: the remote OS lock is the endpoint's business. ADR 0014: a
            // stream from the host service shows the lock / logon screen itself; the user unlocks through it.
            const auto& rl = msg.remote_session_locked();
            const std::string console = consoleStateOf(rl);
            const bool consoleChanged = console != s.remoteConsole;
            const std::string before = s.remoteConsole;
            s.remoteConsole = console;
            if (s.remoteLocked != rl.locked()) {
                s.remoteLocked = rl.locked();
                count(s.remoteLocked ? "remote_lock_reports" : "remote_unlock_reports");
                if (s.remoteLocked && console.empty())
                    notify("info", "Remote session is showing its lock screen", s.endpointKey);
                if (!s.projectionKey.empty())
                    projectionRemoteLock(s);
            }
            if (consoleChanged)
                remoteConsoleChanged(s, before);
            publishSession(s);
            publishEndpoint(s.endpointKey);
            break;
        }
        case W::kFatalProtocolError:
            s.lastError = msg.fatal_protocol_error().error();
            s.lastError.set_message(clean(s.lastError.message()));
            count("worker_fatal_errors");
            log::error(
                kLog, "worker.fatal_protocol_error",
                {{"session", s.id.toString()}, {"hostile", msg.fatal_protocol_error().hostile_input_suspected()}});
            publishSession(s);
            break;
        case W::kWorkerExiting:
            log::info(kLog, "worker.exiting",
                      {{"session", s.id.toString()}, {"code", msg.worker_exiting().exit_code()}});
            break;
        case W::kClipboardOffer:
            onWorkerClipboardOffer(s, msg.clipboard_offer());
            break;
        case W::kClipboardData:
            onWorkerClipboardData(s, msg.clipboard_data());
            break;
        case W::kClipboardRequest:
            onWorkerClipboardRequest(s, msg.clipboard_request());
            break;
        case W::kAudioFormatChanged:
            onAudioFormat(s, msg.audio_format_changed());
            break;
        case W::kRemoteMonitorLayoutChanged:
            onMonitorLayout(s, msg.remote_monitor_layout_changed());
            break;
        case W::kDisplayRequestResult:
            onDisplayResult(s, msg.display_request_result());
            break;
        case W::kRailStatus:
            onRailStatus(s, msg.rail_status());
            break;
        case W::kRemoteAppLaunchResult:
            onRemoteAppLaunchResult(s, msg.remote_app_launch_result());
            break;
        case W::kWindowIcon:
            onWorkerWindowIcon(s, msg.window_icon());
            break;
        case W::kFileClipboardStatus:
        case W::kRemoteFileList:
        case W::kRemoteFileData:
            onWorkerFileMessage(s, msg);
            break;  // file drag and drop (transfers.cpp)
        case W::kWindowAdded:
        case W::kWindowChanged: {
            v1::RemoteWindow w =
                msg.event_case() == W::kWindowAdded ? msg.window_added().window() : msg.window_changed().window();
            if (s.windows.size() >= 1024 && !s.windows.count(w.window_id()))
                break;
            w.set_title(clean(w.title(), 512));
            w.set_app_id(clean(w.app_id(), 256));
            w.set_session_id(s.key);
            const bool isNew = !s.windows.count(w.window_id());
            s.windows[w.window_id()] = w;
            v1::StateEvent ev;
            if (isNew)
                *ev.mutable_window_added()->mutable_window() = w;
            else
                *ev.mutable_window_changed()->mutable_window() = w;
            broadcast(std::move(ev));
            break;
        }
        case W::kWindowRemoved: {
            if (s.windows.erase(msg.window_removed().window_id()) == 0)
                break;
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
    if (s.sm.state() == SessionState::Authenticating)
        applyEvent(s, SessionEvent::CredentialsAccepted);
    if (s.sm.state() == SessionState::Connecting)
        applyEvent(s,
                   focused_ == s.key && !shieldActive() ? SessionEvent::ReadyFocused : SessionEvent::ReadyBackground);
    if (!session::isConnected(s.sm.state())) {
        log::warn(kLog, "session.unexpected_connected", {{"session", s.id.toString()}});
        return;
    }
    s.attemptWatchdog->stop();
    s.reconnectTimer->stop();
    s.wakeTimer->stop();
    streamConnected(s);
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
    if (wasReconnect)
        ++s.reconnectCount;
    s.remoteLocked = false;
    s.remoteConsole.clear();
    applyVisibility(s, true);
    {
        v1::CoreToWorker refresh;  // make sure a first full frame follows every (re)connect
        refresh.mutable_request_full_refresh();
        sendToWorker(s, refresh);
    }
    audioSessionUp(s);
    if (!s.agentOnly)
        startAgent(s);  // agent only: the agent connection that just came up IS the transport
    applyRailSeamless(s);
    publishSession(s);
    publishEndpoint(s.endpointKey);
    if (s.projectionKey.empty())
        kickStaleProjections(s.endpointKey);  // the endpoint is back: so may be its companion
}

void Core::enterAuthRequired(SessionRt& s) {
    s.reconnectTimer->stop();
    s.attemptWatchdog->stop();  // waiting for the user is not a hang
    if (s.sm.state() == SessionState::Probing || s.sm.state() == SessionState::Reconnecting)
        applyEvent(s, SessionEvent::EndpointReachable);
    if (s.sm.state() == SessionState::Authenticating)
        applyEvent(s, SessionEvent::AuthNeeded);
    if (focused_ == s.key)
        releaseInput(s);
}

void Core::enterIdentityBlocked(SessionRt& s) {
    s.reconnectTimer->stop();
    s.attemptWatchdog->stop();  // waiting for the user is not a hang
    if (s.sm.state() == SessionState::Probing || s.sm.state() == SessionState::Reconnecting)
        applyEvent(s, SessionEvent::EndpointReachable);
    if (s.sm.state() == SessionState::Authenticating)
        applyEvent(s, SessionEvent::IdentityMismatch);
}

void Core::onTransportDown(SessionRt& s, const v1::Error& err, bool retryable, bool crashed) {
    // ADR 0013: a native-stream attempt that fails before it is up falls back to the profile's transport at once.
    // ADR 0014: unless the stream was up in this session and is reconnecting (the host is rebooting, waking or briefly
    // away): then the ordinary reconnect policy retries the stream, which is what shows the sign-in screen afterwards.
    if (s.streamActive && !session::isConnected(s.sm.state())) {
        if (streamKeepsRetrying(s)) {
            ++s.streamEpoch;
            s.streamSecret.reset();
            teardownWorker(s, false);
            dropSurfaces(s);  // the next worker announces its own surface; a stale one would hide it
            s.streamState = "retrying";
            s.streamDetail = (err.message().empty() ? std::string("the stream failed") : err.message()).substr(0, 240);
            count("stream_retries");
        } else if (streamFallback(s, err.message().empty() ? std::string("the stream failed") : err.message())) {
            return;
        }
    }
    railSessionReset(s, "the session was disconnected");
    transfersSessionGone(s, false, {});  // RDP file clipboard transfers do not survive the transport
    const SessionState st = s.sm.state();
    if (st == SessionState::Offline || st == SessionState::AuthRequired || st == SessionState::IdentityBlocked) {
        if (crashed && st != SessionState::Offline)
            publishSession(s);  // worker pid changed
        return;
    }
    if (s.userStopped || st == SessionState::Disconnecting) {
        forceOffline(s);
        publishSession(s);
        return;
    }
    if (!s.projectionKey.empty()) {  // a projection transport never reconnects on its own (§14.8)
        projectionSessionDown(s, err);
        return;
    }
    using session::FailureCategory;
    FailureCategory cat = crashed ? FailureCategory::WorkerCrashed : FailureCategory::NetworkUnavailable;
    if (err.code() == v1::ERROR_CODE_IDENTITY_MISMATCH)
        cat = FailureCategory::CertificateChanged;
    else if (err.code() == v1::ERROR_CODE_UNAUTHENTICATED || err.code() == v1::ERROR_CODE_PERMISSION_DENIED)
        cat = FailureCategory::CredentialRejected;
    else if (!crashed && !retryable)
        cat = FailureCategory::ProtocolIncompatible;
    s.lastError = err;

    if (cat == FailureCategory::CredentialRejected) {
        audit(storage::AuditEventType::AuthenticationFailure, "session.auth_failed", s.endpointKey, s.key);
        enterAuthRequired(s);
        if (s.sm.state() != SessionState::AuthRequired)
            forceOffline(s);
        publishSession(s);
        return;
    }
    if (cat == FailureCategory::CertificateChanged) {
        enterIdentityBlocked(s);
        if (s.sm.state() != SessionState::IdentityBlocked)
            forceOffline(s);
        publishSession(s);
        return;
    }
    if (session::isConnected(st) && s.connectedSinceMs > 0 &&
        persist::nowMs() - s.connectedSinceMs >= options_.stableConnectionMs)
        s.hadStableConnection = true;
    // Linux VM finding 9: after an endpoint reboot its server may answer but refuse for a while (Krfb until the
    // portal consent is given again). A refusal is final only for a session that never worked stably with this
    // profile; one that did is retried at the slow cadence with the reason shown.
    if (cat == FailureCategory::ProtocolIncompatible && s.hadStableConnection &&
        (session::isConnected(st) || st == SessionState::Reconnecting)) {
        cat = FailureCategory::ServerBusy;
        count("reconnect_refusals_retried");
        log::info(kLog, "session.refusal_retried_slowly",
                  {{"session", s.id.toString()}, {"reason", err.message().substr(0, 160)}});
    }
    if (session::isConnected(st)) {
        stopAgent(s);
        audioSessionDown(s);
        if (focused_ == s.key)
            releaseInput(s);
        applyEvent(s, crashed ? SessionEvent::WorkerCrashed : SessionEvent::TransportLost);
        s.connectedSinceMs = 0;
    }
    // Persistence policy (§14.2): e.g. NeverAutoConnect does not reconnect on its own.
    if (auto eit = endpoints_.find(s.endpointKey);
        eit != endpoints_.end() && !persistenceDecision(eit->second, &s).autoReconnect) {
        log::info(kLog, "session.reconnect_not_allowed_by_policy", {{"session", s.id.toString()}});
        count("reconnects_denied_by_policy");
        forceOffline(s);
        publishSession(s);
        publishEndpoint(s.endpointKey);
        return;
    }
    if (s.sm.state() != SessionState::Reconnecting) {
        // Never-connected attempt failed. Transient failures (Unavailable / Timeout) are retried
        // with the same bounded backoff, at most kInitialRetries times; everything else stops.
        constexpr int kInitialRetries = 5;
        const bool transient = (cat == FailureCategory::NetworkUnavailable || cat == FailureCategory::WorkerCrashed) &&
                               (err.code() == v1::ERROR_CODE_UNAVAILABLE || err.code() == v1::ERROR_CODE_TIMEOUT);
        if (transient && s.reconnectTimer->isActive())
            return;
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
    if (s.reconnectTimer->isActive())
        return;  // a retry is already scheduled for this failure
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
    if (!s.projectionKey.empty())
        return projectionAuth(s, reqIn);  // one-time password, never the vault or a prompt
    if (s.streamActive)
        return streamAuth(s, reqIn);  // TLS-exporter session secret, never the vault or a prompt
    v1::AuthenticationRequested req = reqIn;
    req.set_prompt(clean(req.prompt()));
    req.set_username_hint(clean(req.username_hint()));
    req.set_domain_hint(clean(req.domain_hint()));
    if (s.sm.state() == SessionState::Probing)
        applyEvent(s, SessionEvent::EndpointReachable);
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
    // The gateway secret is a different credential, released only to a gateway whose own identity
    // is pinned / accepted (the target's identity is not known yet at that point).
    const bool gateway = req.kind() == v1::CREDENTIAL_KIND_GATEWAY_PASSWORD;
    const bool identityOk = gateway ? (s.gatewayFingerprint.empty() || s.gatewayTrusted)
                                    : (s.attemptFingerprint.empty() || s.attemptIdentityTrusted);
    bool& released = gateway ? s.gatewayCredentialReleased : s.credentialReleased;
    if (!stateOk || s.identityPending || s.userStopped || !identityOk || released) {
        count("credentials_withheld");
        log::warn(kLog, "credential.withheld",
                  {{"session", s.id.toString()},
                   {"state", session::toString(st)},
                   {"identity_ok", identityOk},
                   {"already_released", released},
                   {"gateway", gateway}});
        if (released && stateOk && !s.identityPending && identityOk)
            prompt();
        return;
    }
    const std::string credentialKey = gateway ? s.profile.gateway_credential_id() : s.profile.credential_id();
    const auto cred = persist::idFromBytes<CredentialId>(credentialKey);
    if (!cred.isNil() && options_.vaultSealer == "secret-service" && !(vault_ && vault_->isUnlocked()) &&
        !vaultOpenRedispatch_) {
        startVaultOpen("session credential");
        if (vaultOpening_) {  // the saved password is used once the keyring answered (finishVaultOpen)
            vaultWaitingSessions_.emplace_back(s.key, reqIn);
            return;
        }
    }
    if (cred.isNil() || !vault_ || !vault_->isUnlocked()) {
        prompt();
        return;
    }
    const auto endpoint = persist::idFromBytes<EndpointId>(s.endpointKey);
    std::vector<EndpointId> allowed;
    std::string username = gateway ? s.profile.gateway_username() : s.profile.username();
    std::string domain = gateway ? s.profile.gateway_domain() : s.profile.domain();
    if (auto creds = persist::loadCredentials(*store_)) {
        for (const auto& c : *creds) {
            if (c.id() != credentialKey)
                continue;
            for (const auto& raw : c.allowed_endpoint_ids())
                allowed.push_back(persist::idFromBytes<EndpointId>(raw));
            if (username.empty())
                username = c.username();
            if (domain.empty())
                domain = c.domain();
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
    const auto kind =
        req.kind() == v1::CREDENTIAL_KIND_VNC_PASSWORD ? vault::SecretKind::VncPassword : vault::SecretKind::Password;
    auto secret = vault_->get(cred, kind, access);
    // The account password may stand in for a VNC password only over a transport the worker
    // reported as encrypted.
    if (!secret && secret.error().code == ErrorCode::NotFound && kind != vault::SecretKind::Password && !gateway &&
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
    if (!sendCredentialToWorker(s, m, std::move(*secret)))
        return;  // the attempt watchdog / worker timeout handles the rest
    released = true;
    count(gateway ? "gateway_credentials_delivered" : "credentials_delivered");
}

void Core::onIdentityObserved(SessionRt& s, const v1::PeerIdentityObserved& obs) {
    const std::string fp = lower(obs.identity().fingerprint_sha256());
    if (fp.empty() || fp.size() > 128)
        return;
    // An RDP Gateway presents its own certificate (obs.gateway): reviewed and pinned separately,
    // and never mixed up with the target host's identity (Session.peer_identity stays the target's).
    const bool gateway = obs.gateway();
    v1::PeerIdentity ident = obs.identity();
    ident.set_fingerprint_sha256(fp);
    ident.set_subject(clean(ident.subject()));
    ident.set_issuer(clean(ident.issuer()));
    std::string pin;
    if (gateway) {
        s.gatewayFingerprint = fp;
        s.gatewayTrusted = false;
        pin = lower(gatewayPin(s.profile.id()));
        if (!s.acceptedGatewayFingerprint.empty())
            pin = s.acceptedGatewayFingerprint;
    } else {
        s.identity = ident;
        s.haveIdentity = true;
        s.attemptFingerprint = fp;
        s.attemptIdentityTrusted = false;
        pin = lower(s.profile.security().pinned_fingerprint_sha256());
        if (pin.empty())
            pin = lower(persist::pinnedFingerprint(*store_, persist::idFromBytes<ConnectionProfileId>(s.profile.id())));
        if (!s.acceptedFingerprint.empty())
            pin = s.acceptedFingerprint;
    }
    bool& trusted = gateway ? s.gatewayTrusted : s.attemptIdentityTrusted;
    auto decide = [&](bool accept) {
        if (obs.request_id() == 0)
            return;
        v1::CoreToWorker m;
        auto* d = m.mutable_certificate_decision();
        d->set_request_id(obs.request_id());
        d->set_accept(accept);
        d->set_fingerprint_sha256(fp);
        sendToWorker(s, m);
    };
    auto block = [&](bool changed) {
        s.pendingIdentity = obs;
        *s.pendingIdentity.mutable_identity() = ident;  // sanitised copy
        s.pendingIdentity.set_changed_from_pinned(changed);
        s.pendingIdentity.set_matches_pinned(false);
        s.identityPending = true;
        s.identityChanged = changed;
        s.identityGateway = gateway;
        s.identityPin = pin;
        // The two cases are distinguishable everywhere the session is published (never both "changed").
        s.lastError.set_code(changed ? v1::ERROR_CODE_IDENTITY_MISMATCH : v1::ERROR_CODE_PERMISSION_DENIED);
        s.lastError.set_message(
            std::string(gateway ? "gateway " : "") +
            (changed ? "changed: pinned fingerprint mismatch" : "unverified: first connection, awaiting review"));
        enterIdentityBlocked(s);
        broadcast(identityRequestEvent(s));
        publishSession(s);
    };
    if (!s.projectionKey.empty()) {
        // The peer is the endpoint-loopback RFB service behind the companion tunnel; the
        // tunnel's mutually pinned TLS identity is the trust anchor (VDESK-010), there is
        // nothing for the user to review.
        trusted = true;
        decide(true);
        return;
    }
    if (!pin.empty() && pin == fp) {  // already trusted
        trusted = true;
        decide(true);
        return;
    }
    if (!pin.empty()) {  // UC-017: changed identity, fail closed, never auto-accept
        audit(storage::AuditEventType::IdentityChanged, "identity.changed", s.endpointKey, s.key,
              {{"previous_fingerprint", pin}, {"fingerprint", fp}, {"peer", gateway ? "gateway" : "target"}});
        count("identity_mismatches");
        decide(false);
        s.workerAwaitsIdentity = false;
        block(true);
        notify("error",
               gateway ? "RDP Gateway identity changed; reconnect blocked until you review it"
                       : "Peer identity changed; reconnect blocked until you review it",
               s.endpointKey);
        return;
    }
    if (obs.request_id() == 0)
        return;  // informational only; worker does not need a decision
    audit(storage::AuditEventType::IdentityFirstSeen, "identity.first_seen", s.endpointKey, s.key,
          {{"fingerprint", fp}, {"peer", gateway ? "gateway" : "target"}});
    s.workerAwaitsIdentity = true;  // trust on first use: the user decides
    block(false);
}

Status Core::decideIdentity(const v1::CertificateDecisionRequest& req) {
    auto* sp = sessionByKey(req.session_id());
    if (!sp)
        return fail(ErrorCode::NotFound, "no such session");
    SessionRt& s = *sp;
    if (s.sm.state() != SessionState::IdentityBlocked || !s.identityPending)
        return fail(ErrorCode::InvalidArgument, "session has no pending identity decision");
    const std::string fp = lower(s.pendingIdentity.identity().fingerprint_sha256());
    if (req.decision().accept() && lower(req.decision().fingerprint_sha256()) != fp)
        return fail(ErrorCode::InvalidArgument,
                    "accepting requires fingerprint_sha256 equal to the observed fingerprint");
    if (!req.decision().fingerprint_sha256().empty() && lower(req.decision().fingerprint_sha256()) != fp)
        return fail(ErrorCode::InvalidArgument, "decision does not match the observed fingerprint");
    // A CHANGED identity is never replaced implicitly: the decision must be an explicit
    // "replace pin" = accept + pin + the new fingerprint spelled out.
    if (req.decision().accept() && s.identityChanged &&
        (!req.decision().pin() || lower(req.decision().fingerprint_sha256()) != fp))
        return fail(ErrorCode::PermissionDenied,
                    "changed identity: replacing the pin requires accept=true, pin=true and fingerprint_sha256 set to "
                    "the new fingerprint");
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
        if (waiting)
            sendToWorker(s, m);
        s.userStopped = true;
        teardownWorker(s, true);
        dropSurfaces(s);
        forceOffline(s);
        publishSession(s);
        return {};
    }
    if (s.identityGateway) {  // the gateway's own pin, kept apart from the target's
        if (req.decision().pin())
            if (auto st = setGatewayPin(s.profile.id(), fp); !st)
                return st;
        s.acceptedGatewayFingerprint = fp;
        s.gatewayTrusted = s.gatewayFingerprint == fp;
    } else {
        if (req.decision().pin()) {
            if (auto st =
                    persist::pinFingerprint(*store_, persist::idFromBytes<ConnectionProfileId>(s.profile.id()), fp);
                !st)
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
    }
    audit(storage::AuditEventType::IdentityAccepted, "identity.accepted", s.endpointKey, s.key,
          {{"fingerprint", fp},
           {"mode", req.decision().pin() ? "pinned" : "this_session"},
           {"peer", s.identityGateway ? "gateway" : "target"}});
    s.lastError.Clear();
    s.userStopped = false;
    s.sched.reset();
    applyEvent(s, SessionEvent::UserAcceptedIdentity);
    s.attemptWatchdog->start(options_.attemptTimeoutMs);
    if (waiting)
        sendToWorker(s, m);
    else
        beginAttempt(s);
    publishSession(s);
    return {};
}

Status Core::disconnectSession(SessionRt& s, v1::DisconnectReason reason) {
    s.userStopped = true;
    if (reason == v1::DISCONNECT_REASON_USER)
        s.userDisconnected = true;
    if (reason == v1::DISCONNECT_REASON_USER)
        s.desktopRequested = false;
    s.userRequested = false;
    audioSessionDown(s);
    s.acceptedFingerprint.clear();
    s.reconnectTimer->stop();
    s.attemptWatchdog->stop();
    s.wakeTimer->stop();
    if (focused_ == s.key)
        releaseInput(s);
    const bool wasConnected = session::isConnected(s.sm.state());
    if (s.worker) {
        v1::CoreToWorker m;
        m.mutable_disconnect()->set_reason(reason);
        sendToWorker(s, m);
    }
    if (wasConnected)
        applyEvent(s, SessionEvent::DisconnectRequested);
    teardownWorker(s, true);
    dropSurfaces(s);
    forceOffline(s);
    s.connectedSinceMs = 0;
    s.reconnectAttempt = 0;
    s.pendingAuth.Clear();
    s.identityPending = false;
    if (wasConnected)
        audit(storage::AuditEventType::Disconnect, "session.disconnected", s.endpointKey, s.key,
              {{"reason", reason == v1::DISCONNECT_REASON_CONTROLLER_LOCK ? "controller_lock"
                          : reason == v1::DISCONNECT_REASON_POLICY        ? "policy"
                                                                          : "user"}});
    if (!s.projectionKey.empty())
        projectionSessionClosed(s);
    publishSession(s);
    publishEndpoint(s.endpointKey);
    return {};
}

void Core::removeSession(const std::string& key) {
    auto it = sessions_.find(key);
    if (it == sessions_.end())
        return;
    SessionRt& s = *it->second;
    disconnectSession(s, v1::DISCONNECT_REASON_USER);
    if (s.audioRegistered) {
        (void)audio_.removeSession(s.id);
        s.audioRegistered = false;
    }
    if (focused_ == key)
        setFocus({});
    publishSession(s, true);
    if (s.server) {
        s.server->close();
        s.server->deleteLater();
    }
    s.reconnectTimer->deleteLater();
    s.wakeTimer->deleteLater();
    s.attemptWatchdog->deleteLater();
    if (s.agentTimer)
        s.agentTimer->deleteLater();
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
        if (s->sm.state() == SessionState::IdentityBlocked && s->identityPending)
            ev = identityRequestEvent(*s);
        else if (s->sm.state() == SessionState::AuthRequired && s->pendingAuth.request_id() != 0)
            ev = credentialPromptEvent(*s);
        else
            continue;
        ev.set_sequence(++eventSeq_);
        ev.set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
        v1::CoreToClient out;
        *out.mutable_event() = std::move(ev);
        (void)c.conn->send(out);
    }
}

// ---------------- visibility, audio, focus, input, shield ----------------

v1::VisibilityTier Core::effectiveTier(const SessionRt& s) const {
    if (shieldActive())
        return v1::VISIBILITY_TIER_SHIELDED;
    if (focused_ == s.key)
        return v1::VISIBILITY_TIER_FOCUSED;
    if (s.outputSuppressedByUser || s.hiddenByWorkspace)
        return v1::VISIBILITY_TIER_HIDDEN_PERSISTENT;
    if (s.requestedTier == v1::VISIBILITY_TIER_FOCUSED)
        return v1::VISIBILITY_TIER_VISIBLE;  // only core grants focus
    return s.requestedTier;
}

void Core::applyVisibility(SessionRt& s, bool force) {
    if (!session::isConnected(s.sm.state()))
        return;
    const auto tier = effectiveTier(s);
    const bool hidden = tier == v1::VISIBILITY_TIER_HIDDEN_PERSISTENT;
    if (hidden && s.sm.state() == SessionState::ConnectedBackground)
        applyEvent(s, SessionEvent::OutputSuppress);
    if (!hidden && tier != v1::VISIBILITY_TIER_SHIELDED && s.sm.state() == SessionState::OutputSuppressed)
        applyEvent(s, SessionEvent::OutputResume);
    // Frame policy for the tier (§14.3, PERF-005): background / thumbnail sessions are throttled,
    // hidden and shielded ones produce no frames at all while the transport stays up.
    const std::uint32_t fps = targetFpsFor(s, tier);
    if (!force && tier == s.appliedTier && fps == s.targetFpsSent)
        return;
    const bool reveal =
        (s.appliedTier == v1::VISIBILITY_TIER_HIDDEN_PERSISTENT || s.appliedTier == v1::VISIBILITY_TIER_SHIELDED) &&
        fps > 0;
    v1::CoreToWorker m;
    m.mutable_set_visibility()->set_tier(tier);
    m.mutable_set_visibility()->set_target_fps(fps);
    if (!sendToWorker(s, m))
        return;
    s.appliedTier = tier;
    s.targetFpsSent = fps;
    if (reveal) {  // §38.5: switching back shows the cached frame and requests a live refresh
        v1::CoreToWorker refresh;
        refresh.mutable_request_full_refresh();
        sendToWorker(s, refresh);
    }
}

void Core::releaseInput(SessionRt& s) {
    agentReleaseInput(s);  // keys / buttons held through the seamless agent
    v1::CoreToWorker m;
    m.mutable_release_all_input()->set_session_id(s.key);
    sendToWorker(s, m);
}

void Core::setFocus(const std::string& sessionKeyIn, const v1::FocusState* reported) {
    std::string key = sessionKeyIn;
    if (!key.empty() && (shieldActive() || !sessionByKey(key)))
        key.clear();  // fail closed
    if (reported)
        reportedFocus_ = *reported;
    else
        reportedFocus_.Clear();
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
        if (auto* n = sessionByKey(key); n && session::isConnected(n->sm.state()))
            (void)audio_.setFocus(n->id);
        else
            (void)audio_.setFocus(std::nullopt);
        syncAudio();
    }
    v1::StateEvent ev;
    *ev.mutable_focus_changed()->mutable_focus() = focusState();
    broadcast(std::move(ev));
}

void Core::routeInput(const v1::InputEnvelope& input) {
    std::string key;
    switch (input.event_case()) {
        case v1::InputEnvelope::kKeyboard:
            key = input.keyboard().session_id();
            break;
        case v1::InputEnvelope::kPointer:
            key = input.pointer().session_id();
            break;
        case v1::InputEnvelope::kReleaseAll:
            key = input.release_all().session_id();
            break;
        default:
            return;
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
    // Window-targeted input of a window with its own stream is injected by the seamless agent.
    if (routeWindowInput(*s, input))
        return;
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
        // Routing latency (§34.1): client timestamp (CLOCK_MONOTONIC) -> handed to the worker socket.
        const std::uint64_t t =
            input.has_keyboard() ? input.keyboard().monotonic_time_ns() : input.pointer().monotonic_time_ns();
        const std::uint64_t now = frame::monotonicNowNs();
        if (t != 0 && now >= t && now - t < 10'000'000'000ull) {
            const auto us = static_cast<std::uint32_t>((now - t) / 1000);
            s->routeLatencySumUs += us;
            ++s->routeLatencySamples;
            s->routeLatencyMaxUs = std::max(s->routeLatencyMaxUs, us);
        }
    }
}

void Core::setShieldState(bool manual, bool controllerLocked, bool sleepShield) {
    const bool was = shieldActive();
    const bool lockChanged = controllerLocked != controllerLocked_;
    shieldManual_ = manual;
    controllerLocked_ = controllerLocked;
    sleepShield_ = sleepShield;
    const bool now = shieldActive();
    if (was != now && now) {
        // §14.6 / §38.6: a lock has priority over everything. Block input first (release keys and
        // buttons, drop the input target), then suppress output, mute, and clear the clipboard.
        for (auto& [k, s] : sessions_)
            releaseInput(*s);
        const std::string old = focused_;
        focused_.clear();
        reportedFocus_.Clear();
        for (auto& [k, s] : sessions_) {
            if (k == old)
                applyEvent(*s, SessionEvent::FocusLeft);
            applyEvent(*s, SessionEvent::Shield);
            applyVisibility(*s);
        }
        (void)audio_.setFocus(std::nullopt);
        broker_.onControllerLocked(clipboard::Clock::now());
        deliveries_.clear();
        confirms_.clear();
        transfersShieldChanged();
        count("shield_activations");
    }
    if (lockChanged) {
        if (controllerLocked)
            for (auto& [k, s] : sessions_) {
                s->acceptedFingerprint.clear();
                s->acceptedGatewayFingerprint.clear();
            }
        if (vault_) {
            if (controllerLocked)
                (void)vault_->onControllerLocked(vault::ControllerLockPolicy::ShieldedPersistence);
            else
                vault_->onControllerUnlocked();
        }
        audit(controllerLocked ? storage::AuditEventType::ControllerLock : storage::AuditEventType::ControllerUnlock,
              controllerLocked ? "controller.locked" : "controller.unlocked", {}, {},
              {{"policy", std::string(domain::toString(lockPolicy_))}});
    }
    if (was != now) {
        if (!now) {
            // §5.10 / §5.11: restore output, but the input target stays "none" until the user focuses.
            for (auto& [k, s] : sessions_) {
                applyEvent(*s, SessionEvent::Unshield);
                applyVisibility(*s);
            }
        }
        (void)audio_.setControllerLocked(now);  // AUD-003
        updateWindowStreamDemand();             // per-window streams pause under the shield
        syncAudio();
        log::info(kLog, "shield.changed",
                  {{"active", now}, {"controller_locked", controllerLocked_}, {"sleep", sleepShield_}});
    }
    if (controllerLocked && lockChanged)
        applyLockPolicy();
    if (was != now || lockChanged) {
        v1::StateEvent ev;
        ev.mutable_shield_changed()->set_shield_active(now);
        ev.mutable_shield_changed()->set_controller_locked(controllerLocked_);
        ev.mutable_shield_changed()->set_vault_locked(!vault_ || !vault_->isUnlocked());
        broadcast(std::move(ev));
        v1::StateEvent fe;
        *fe.mutable_focus_changed()->mutable_focus() = focusState();
        broadcast(std::move(fe));
        for (auto& [k, s] : sessions_)
            publishSession(*s);
    }
    // Unlock: sessions the lock policy closed (and anything else the policy wants) come back.
    if (!controllerLocked && lockChanged)
        evaluatePersistence("controller unlocked", true);
}

}  // namespace remotewm::core
