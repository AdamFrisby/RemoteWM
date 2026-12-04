#include "core_backend.h"

#include <QGuiApplication>
#include <QRegularExpression>
#include <QScreen>
#include <algorithm>

#include "rws/base/ids.h"
#include "rws/base/log.h"
#include "rws/input/keymap.h"
#include "rws/ipc/auth.h"
#include "rws/ipc/framing.h"
#include "rws/ipc/paths.h"
#include "rws/layout/focus.h"
#include "rws/layout/zones.h"
#include "rws/render/frame_source_registry.h"

namespace v1 = rws::v1;
using rws::render::FrameSourceRegistry;

namespace {
QString S(const char* s) { return QString::fromUtf8(s); }
QString Q(const std::string& s) { return QString::fromStdString(s); }
QString hexId(const std::string& bytes) {
    if (bytes.empty()) return {};
    if (auto u = rws::Uuid::fromBytes(bytes)) return Q(u->toString());
    return QString::fromLatin1(QByteArray::fromStdString(bytes).toHex());
}
std::string bytesId(const QString& text) {
    if (auto u = rws::Uuid::parse(text.toStdString())) return u->toBytes();
    return QByteArray::fromHex(text.toLatin1()).toStdString();
}
QString surfaceKey(const std::string& surfaceId) { return surfaceId.empty() ? QString() : S("surface:") + hexId(surfaceId); }
void wipe(std::string& s) {
    volatile char* p = s.data();
    for (std::size_t i = 0; i < s.size(); ++i) p[i] = 0;
    s.clear();
}
bool isLive(v1::SessionState s) {
    return s == v1::SESSION_STATE_CONNECTED_FOCUSED || s == v1::SESSION_STATE_CONNECTED_BACKGROUND;
}
QString stateLabel(v1::SessionState s) {
    switch (s) {
        case v1::SESSION_STATE_WAKING: return S("Waking");
        case v1::SESSION_STATE_PROBING: return S("Probing");
        case v1::SESSION_STATE_AUTHENTICATING: return S("Authenticating");
        case v1::SESSION_STATE_AUTH_REQUIRED: return S("Authentication required");
        case v1::SESSION_STATE_IDENTITY_BLOCKED: return S("Identity not trusted");
        case v1::SESSION_STATE_CONNECTING: return S("Connecting");
        case v1::SESSION_STATE_CONNECTED_FOCUSED: return S("Live");
        case v1::SESSION_STATE_CONNECTED_BACKGROUND: return S("Live");
        case v1::SESSION_STATE_OUTPUT_SUPPRESSED: return S("Output paused");
        case v1::SESSION_STATE_RECONNECTING: return S("Reconnecting");
        case v1::SESSION_STATE_DISCONNECTING: return S("Offline");
        default: return S("Offline");
    }
}
QString zoneName(v1::TrustZone z, const std::string& custom) {
    switch (z) {
        case v1::TRUST_ZONE_PERSONAL: return S("personal");
        case v1::TRUST_ZONE_WORK: return S("work");
        case v1::TRUST_ZONE_RESTRICTED: return S("production");  // UI label for the restricted/protected zone
        case v1::TRUST_ZONE_UNTRUSTED: return S("Untrusted");
        case v1::TRUST_ZONE_CUSTOM: return custom.empty() ? S("Custom") : Q(custom);
        default: return S("work");
    }
}
QString fitName(v1::FitMode f) {
    switch (f) {
        case v1::FIT_MODE_COVER: return S("cover");
        case v1::FIT_MODE_STRETCH: return S("stretch");
        case v1::FIT_MODE_ONE_TO_ONE: return S("oneToOne");
        default: return S("contain");
    }
}
QString errorText(const v1::Error& e) {
    const QString m = Q(e.message()).left(300);
    switch (e.code()) {
        case v1::ERROR_CODE_UNSUPPORTED: return S("Not supported: ") + m;
        case v1::ERROR_CODE_LOCKED: return S("Locked: ") + m;
        case v1::ERROR_CODE_PERMISSION_DENIED: return S("Not permitted: ") + m;
        case v1::ERROR_CODE_UNAVAILABLE: return S("Unavailable: ") + m;
        case v1::ERROR_CODE_NOT_FOUND: return S("Not found: ") + m;
        default: return m.isEmpty() ? S("Request failed (code %1)").arg(static_cast<int>(e.code())) : m;
    }
}
}  // namespace

CoreBackend::CoreBackend(const QString& socketPath, QObject* parent)
    : ShellBackend(parent), m_client(socketPath.isEmpty() ? rws::ipc::coreSocketPath() : socketPath) {
    setCoreState(S("connecting"));
    connect(&m_client, &rws::ipc::Client::connected, this, &CoreBackend::onConnected);
    connect(&m_client, &rws::ipc::Client::disconnected, this, &CoreBackend::onDisconnected);
    connect(&m_client, &rws::ipc::Client::messageReceived, this, &CoreBackend::onMessage);
    connect(&m_client, &rws::ipc::Client::protocolError, this, [this](const QString& reason) {
        rws::log::warn("shell.core", "protocol_error", {{"reason", reason.left(200).toStdString()}});
    });
    m_rebuildTimer.setSingleShot(true);
    m_rebuildTimer.setInterval(0);
    connect(&m_rebuildTimer, &QTimer::timeout, this, &CoreBackend::rebuild);
    // Safety net when FrameReady notifications are missed or coalesced: cheap poll of the mapped rings.
    m_pollTimer.setInterval(50);
    connect(&m_pollTimer, &QTimer::timeout, this, [this] {
        for (auto& [id, s] : m_surfaces)
            if (s.source) s.source->notifyFrameReady();
    });
    m_pollTimer.start();
    if (auto* app = qGuiApp) {
        connect(app, &QGuiApplication::screenAdded, this, &CoreBackend::reportTopology);
        connect(app, &QGuiApplication::screenRemoved, this, &CoreBackend::reportTopology);
    }
    // Shell-local commands always available; core commands are appended after connect.
    m_client.setAutoReconnect(true, 200, 3000);
    m_client.start();
    rebuild();
}

CoreBackend::~CoreBackend() {
    // Counts only (never contents): lets headless runs confirm that input reached the worker.
    std::uint64_t workerBytesSent = 0;
    for (const auto& [id, sess] : m_sessions) workerBytesSent += sess.metrics().bytes_sent();
    rws::log::info("shell.core", "input_stats", {{"envelopes_sent", std::to_string(m_inputSequence)}, {"sessions_bytes_sent_metric", std::to_string(workerBytesSent)}});
    for (auto it = m_pendingEndpoints.begin(); it != m_pendingEndpoints.end(); ++it) wipe(it->secret);
    if (auto* reg = FrameSourceRegistry::instance())
        for (auto& [id, s] : m_surfaces) reg->remove(surfaceKey(id));
}

// ---------------- transport ----------------

void CoreBackend::request(v1::ClientToCore& msg, Reply reply) {
    const quint64 id = m_nextRequest++;
    msg.set_request_id(id);
    if (reply) m_replies.insert(id, std::move(reply));
    if (auto s = m_client.send(msg); !s) m_replies.remove(id);
}

void CoreBackend::fire(v1::ClientToCore& msg) {
    if (!m_ready) return;
    msg.set_request_id(0);
    (void)m_client.send(msg);
}

void CoreBackend::onConnected() {
    v1::ClientToCore hello;
    auto* h = hello.mutable_hello();
    h->set_schema_version(rws::ipc::kSchemaVersion);
    h->set_min_schema_version(rws::ipc::kSchemaVersion);
    h->set_client_kind(v1::CLIENT_KIND_SHELL);
    h->set_client_version("0.1.0");
    if (const QByteArray token = qgetenv("RWS_SHELL_TOKEN"); !token.isEmpty()) h->set_token(token.toStdString());
    request(hello, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) {
            emit notification(S("error"), S("rws-core refused the shell"), errorText(r.error()));
            return;
        }
        m_ready = true;
        setCoreState(S("connected"));
        v1::ClientToCore sub;
        sub.mutable_subscribe()->set_include_snapshot(true);
        sub.mutable_subscribe()->set_frame_notifications(true);
        request(sub, [this](const v1::Response& sr) {
            if (sr.error().code() != v1::ERROR_CODE_OK) emit notification(S("error"), S("Subscribe failed"), errorText(sr.error()));
        });
        reportTopology();
    });
}

void CoreBackend::onDisconnected() {
    const bool was = m_ready;
    m_ready = false;
    m_replies.clear();
    for (auto it = m_pendingEndpoints.begin(); it != m_pendingEndpoints.end(); ++it) wipe(it->secret);
    m_pendingEndpoints.clear();
    m_identity.clear();
    m_reviewEndpoint.clear();
    setCoreState(was ? S("lost") : S("connecting"));
    if (was) emit notification(S("error"), S("Lost connection to rws-core"), S("Tiles show their last frame and are not live. Input is not forwarded. Reconnecting…"));
    m_focusId.clear();
    m_focusSession.clear();
    m_reportedTier.clear();
    setFocus({}, {});  // no input target while core is away
    setClipboardOffer({});
    scheduleRebuild();
}

void CoreBackend::onMessage(const QByteArray& payload) {
    auto parsed = rws::ipc::parseMessage<v1::CoreToClient>(payload);
    if (!parsed) return;
    if (parsed->has_response()) {
        const v1::Response& r = parsed->response();
        if (auto it = m_replies.find(r.request_id()); it != m_replies.end()) {
            Reply cb = std::move(it.value());
            m_replies.erase(it);
            cb(r);
        }
    } else if (parsed->has_event()) {
        onEvent(parsed->event());
    }
}

// ---------------- state ----------------

void CoreBackend::applySnapshot(const v1::Snapshot& snap) {
    m_epMap.clear();
    m_wsMap.clear();
    m_projectionsById.clear();
    m_windows.clear();
    std::map<std::string, v1::Session> sessions;
    for (const auto& e : snap.endpoints()) m_epMap[e.id()] = e;
    for (const auto& w : snap.workspaces()) m_wsMap[w.id()] = w;
    for (const auto& p : snap.projections()) m_projectionsById[p.id()] = p;
    for (const auto& s : snap.sessions()) sessions[s.id()] = s;
    // Drop surfaces that no longer exist, then (re)map the announced ones.
    for (auto it = m_surfaces.begin(); it != m_surfaces.end();) {
        bool found = false;
        for (const auto& [sid, s] : sessions)
            for (const auto& su : s.surfaces()) found = found || su.surface_id() == it->first;
        if (!found) {
            FrameSourceRegistry::instance()->remove(surfaceKey(it->first));
            it = m_surfaces.erase(it);
        } else ++it;
    }
    m_sessions = std::move(sessions);
    for (const auto& [sid, s] : m_sessions) {
        for (const auto& su : s.surfaces()) syncSurface(su, false);
        for (const auto& w : s.windows()) m_windows[s.id() + ':' + std::to_string(w.window_id())] = w;
    }
    m_activeWorkspace = snap.status().active_workspace_id();
    for (const auto& [id, w] : m_wsMap)
        if (w.active()) m_activeWorkspace = id;
    applyCoreFocus(snap.status().focus());
    setShielded(snap.status().shield_active() || snap.status().controller_locked());
    scheduleRebuild();
}

void CoreBackend::syncSurface(const v1::SurfaceInfo& info, bool removed) {
    const std::string& id = info.surface_id();
    if (id.empty() || id.size() > 64) return;
    auto* reg = FrameSourceRegistry::instance();
    if (removed) {
        if (m_surfaces.erase(id)) reg->remove(surfaceKey(id));
        return;
    }
    Surface& s = m_surfaces[id];
    const auto& shm = info.shm();
    if (s.source && s.shmName == shm.shm_name() && s.generation == shm.generation()) return;
    s.shmName = shm.shm_name();
    s.generation = shm.generation();
    std::string err;
    s.source = shm.shm_name().empty() ? nullptr : rws::render::ShmFrameSource::open(shm.shm_name(), &err);
    if (!s.source) {
        rws::log::warn("shell.core", "surface_open_failed", {{"reason", err.empty() ? "no shm name (fd passing is not supported by the shell yet)" : err}});
        reg->remove(surfaceKey(id));
        return;
    }
    // The announcement is advisory; the ring header is the (validated) source of truth for geometry.
    reg->add(surfaceKey(id), s.source);
}

void CoreBackend::onEvent(const v1::StateEvent& ev) {
    using E = v1::StateEvent;
    switch (ev.event_case()) {
        case E::kSnapshot: applySnapshot(ev.snapshot()); break;
        case E::kEndpointChanged:
            if (ev.endpoint_changed().removed()) m_epMap.erase(ev.endpoint_changed().endpoint().id());
            else m_epMap[ev.endpoint_changed().endpoint().id()] = ev.endpoint_changed().endpoint();
            scheduleRebuild();
            break;
        case E::kSessionChanged: {
            const v1::Session& s = ev.session_changed().session();
            if (ev.session_changed().removed()) {
                if (auto it = m_sessions.find(s.id()); it != m_sessions.end()) {
                    for (const auto& su : it->second.surfaces()) syncSurface(su, true);
                    m_sessions.erase(it);
                }
                std::erase_if(m_windows, [&](const auto& kv) { return kv.second.session_id() == s.id(); });
                m_identity.erase(s.id());
            } else {
                if (auto it = m_sessions.find(s.id()); it != m_sessions.end())
                    for (const auto& old : it->second.surfaces()) {
                        bool kept = false;
                        for (const auto& su : s.surfaces()) kept = kept || su.surface_id() == old.surface_id();
                        if (!kept) syncSurface(old, true);
                    }
                m_sessions[s.id()] = s;
                for (const auto& su : s.surfaces()) syncSurface(su, false);
                if (s.state() != v1::SESSION_STATE_IDENTITY_BLOCKED && s.pending_identity_request_id() == 0) m_identity.erase(s.id());
            }
            scheduleRebuild();
            break;
        }
        case E::kWorkspaceChanged: {
            const auto& wc = ev.workspace_changed();
            if (wc.removed()) m_wsMap.erase(wc.workspace().id());
            else m_wsMap[wc.workspace().id()] = wc.workspace();
            if (wc.activated() || wc.workspace().active()) {
                m_activeWorkspace = wc.workspace().id();
                for (auto& [id, w] : m_wsMap) w.set_active(id == m_activeWorkspace);
            }
            scheduleRebuild();
            break;
        }
        case E::kFocusChanged:
            if (!ev.focus_changed().focus().workspace_id().empty() && m_wsMap.count(ev.focus_changed().focus().workspace_id()))
                m_activeWorkspace = ev.focus_changed().focus().workspace_id();
            applyCoreFocus(ev.focus_changed().focus());
            scheduleRebuild();
            break;
        case E::kShieldChanged: setShielded(ev.shield_changed().shield_active() || ev.shield_changed().controller_locked()); break;
        case E::kProjectionChanged:
            if (ev.projection_changed().removed()) m_projectionsById.erase(ev.projection_changed().projection().id());
            else m_projectionsById[ev.projection_changed().projection().id()] = ev.projection_changed().projection();
            scheduleRebuild();
            break;
        case E::kSurfaceChanged: {
            const auto& sc = ev.surface_changed();
            syncSurface(sc.surface(), sc.removed());
            if (auto it = m_sessions.find(sc.surface().session_id()); it != m_sessions.end()) {
                auto* list = it->second.mutable_surfaces();
                for (int i = list->size() - 1; i >= 0; --i)
                    if (list->Get(i).surface_id() == sc.surface().surface_id()) list->DeleteSubrange(i, 1);
                if (!sc.removed()) *list->Add() = sc.surface();
            }
            scheduleRebuild();
            break;
        }
        case E::kFrameReady:
            if (auto it = m_surfaces.find(ev.frame_ready().frame().surface_id()); it != m_surfaces.end() && it->second.source)
                it->second.source->notifyFrameReady();
            break;
        case E::kCursorChanged: {
            const auto& c = ev.cursor_changed().cursor();
            auto it = m_surfaces.find(c.surface_id());
            if (it == m_surfaces.end() || !it->second.source) break;
            auto& src = *it->second.source;
            if (c.has_shape()) src.setCursorShape(c.shape().width(), c.shape().height(), static_cast<int>(c.shape().hotspot_x()), static_cast<int>(c.shape().hotspot_y()), c.shape().bgra());
            if (c.has_hidden() && c.hidden()) src.setCursorPosition(c.position().x(), c.position().y(), false);
            else if (c.has_system_default() && c.system_default()) src.setCursorShape(0, 0, 0, 0, {}), src.setCursorPosition(c.position().x(), c.position().y(), true);
            else if (c.has_position()) src.setCursorPosition(c.position().x(), c.position().y(), true);
            break;
        }
        case E::kWindowAdded: m_windows[ev.window_added().window().session_id() + ':' + std::to_string(ev.window_added().window().window_id())] = ev.window_added().window(); scheduleRebuild(); break;
        case E::kWindowChanged: m_windows[ev.window_changed().window().session_id() + ':' + std::to_string(ev.window_changed().window().window_id())] = ev.window_changed().window(); scheduleRebuild(); break;
        case E::kWindowRemoved: m_windows.erase(ev.window_removed().session_id() + ':' + std::to_string(ev.window_removed().window_id())); scheduleRebuild(); break;
        case E::kClipboardOffer: m_lastOffer = ev.clipboard_offer(); break;
        case E::kIdentityDecisionRequested:
            m_identity[ev.identity_decision_requested().session_id()] = ev.identity_decision_requested();
            scheduleRebuild();
            break;
        case E::kCredentialPromptRequested: {
            const auto it = m_epMap.find(ev.credential_prompt_requested().endpoint_id());
            emit notification(S("warn"), S("Authentication required"),
                              (it != m_epMap.end() ? Q(it->second.display_name()) : S("An endpoint")) +
                                  S(" needs a credential. The in-shell credential prompt is not implemented yet; use `rws credential set`."));
            break;
        }
        case E::kNotification: {
            const QString sev = Q(ev.notification().severity()).toLower();
            emit notification(sev == S("error") || sev == S("warn") || sev == S("success") ? sev : (sev == S("warning") ? S("warn") : S("info")),
                              Q(ev.notification().text()).left(160), {});
            break;
        }
        case E::kUiCommand: {
            QVariantMap args;
            for (const auto& [k, v] : ev.ui_command().args()) args.insert(Q(k), Q(v));
            emit uiCommandRequested(Q(ev.ui_command().command_id()), args);
            break;
        }
        default: break;
    }
}

const v1::Session* CoreBackend::sessionForEndpoint(const std::string& endpointId) const {
    const v1::Session* best = nullptr;
    for (const auto& [id, s] : m_sessions)
        if (s.endpoint_id() == endpointId && (!best || isLive(s.state()))) best = &s;
    return best;
}

const v1::Workspace* CoreBackend::activeWorkspace() const {
    if (auto it = m_wsMap.find(m_activeWorkspace); it != m_wsMap.end()) return &it->second;
    return m_wsMap.empty() ? nullptr : &m_wsMap.begin()->second;
}

QVariantMap CoreBackend::endpointRow(const v1::Endpoint& e) const {
    const v1::Session* s = sessionForEndpoint(e.id());
    const v1::ConnectionProfile* profile = nullptr;
    for (const auto& p : e.profiles())
        if (!profile || p.is_default() || (s && p.id() == s->connection_profile_id())) profile = &p;
    const bool connected = coreState() == S("connected");
    QString state = S("Offline"), fresh = S("none"), detail, identityState;
    QString surface;
    if (s) {
        state = stateLabel(s->state());
        for (const auto& su : s->surfaces())
            if (su.projection_id().empty() && su.shm().window_id() == 0 && m_surfaces.count(su.surface_id()) && surface.isEmpty()) surface = surfaceKey(su.surface_id());
        if (s->state() == v1::SESSION_STATE_IDENTITY_BLOCKED) fresh = S("blocked");
        else if (surface.isEmpty()) fresh = S("none");
        else if (isLive(s->state())) fresh = S("live");
        else if (s->state() == v1::SESSION_STATE_OUTPUT_SUPPRESSED) fresh = S("suppressed");
        else if (s->state() == v1::SESSION_STATE_RECONNECTING) fresh = S("stale");
        else fresh = S("cached");
        if (s->last_error().code() != v1::ERROR_CODE_OK) detail = errorText(s->last_error());
        if (s->state() == v1::SESSION_STATE_IDENTITY_BLOCKED) {
            identityState = identityChanged(*s) ? S("changed") : S("unverified");
            state = identityState == S("changed") ? S("Identity changed") : S("Identity not trusted");
            detail = identityState == S("changed") ? S("The server presented a different identity from the pinned one. Nothing is sent until you review it.")
                                                   : S("First connection: this server's identity has not been confirmed yet. Review it to connect.");
        }
        if (s->reconnect_attempt() > 0 && s->state() == v1::SESSION_STATE_RECONNECTING) detail = S("Attempt %1").arg(s->reconnect_attempt()) + (detail.isEmpty() ? QString() : S(" · ") + detail);
        if (s->remote_locked() && isLive(s->state())) detail = S("Remote session is locked");
    } else if (e.status().reachability() == v1::REACHABILITY_WAKING) state = S("Waking");
    else if (e.status().reachability() == v1::REACHABILITY_OFFLINE && !e.wake_on_lan().mac_address().empty()) state = S("Sleeping");
    if (!s && e.status().last_error().code() != v1::ERROR_CODE_OK) detail = errorText(e.status().last_error());
    if (!connected) {  // core is gone: nothing may look live (§10.3)
        if (fresh == S("live") || fresh == S("suppressed")) fresh = S("stale");
        if (state == S("Live")) { state = S("Offline"); detail = S("rws-core is not reachable"); }
    }
    const bool console = profile && profile->session_mode() != v1::SESSION_MODE_SESSION && profile->session_mode() != v1::SESSION_MODE_UNKNOWN;
    const QString proto = !profile ? S("?") : profile->protocol() == v1::PROTOCOL_RDP ? S("RDP") : profile->protocol() == v1::PROTOCOL_VNC ? S("VNC")
                        : profile->protocol() == v1::PROTOCOL_FAKE ? S("FAKE") : S("RFB");
    const int rtt = s && isLive(s->state()) && s->metrics().round_trip_ms() > 0 ? static_cast<int>(s->metrics().round_trip_ms()) : -1;
    QVariantList caps;
    if (s && s->has_capabilities()) {
        const auto& c = s->capabilities();
        auto cap = [&](const char* key, const char* label, bool ok) {
            caps.push_back(QVariantMap{{S("key"), S(key)}, {S("label"), S(label)}, {S("supported"), ok}, {S("reason"), ok ? QString() : S("Not supported by this endpoint mode")}});
        };
        cap("video", "Remote display", c.has_video());
        cap("input", "Keyboard and pointer", c.has_input());
        cap("clipboard", "Clipboard", c.has_clipboard());
        cap("audio", "Remote audio", c.has_audio());
        cap("session", "Session persistence", c.has_session());
        cap("projection", "Virtual desktop projection", c.has_virtual_desktops());
        cap("seamless", "Seamless application windows", c.seamless_windows());
    }
    const QString os = e.os_family() == v1::OS_FAMILY_WINDOWS ? S("windows") : e.os_family() == v1::OS_FAMILY_MACOS ? S("macos") : e.os_family() == v1::OS_FAMILY_LINUX ? S("linux") : S("other");
    static const QRegularExpression colourRe(S("^#[0-9A-Fa-f]{6}$"));
    const QString colour = colourRe.match(Q(e.colour())).hasMatch() ? Q(e.colour()) : S("#7C89A6");
    QSize size;
    if (s) for (const auto& su : s->surfaces()) if (surfaceKey(su.surface_id()) == surface) size = QSize(static_cast<int>(su.shm().width()), static_cast<int>(su.shm().height()));
    return {{S("id"), hexId(e.id())}, {S("name"), Q(e.display_name()).left(64)}, {S("alias"), Q(e.alias()).left(32)}, {S("os"), os}, {S("protocol"), proto},
            {S("sessionMode"), console ? S("console") : S("session")}, {S("sessionModeLabel"), console ? S("Console mirror") : S("Session")},
            {S("state"), state}, {S("stateDetail"), detail}, {S("freshness"), fresh}, {S("acceptsInput"), connected && s && isLive(s->state()) && !shielded()},
            {S("trustZone"), zoneName(e.trust_zone(), e.trust_zone_name())}, {S("protectedZone"), e.trust_zone() == v1::TRUST_ZONE_RESTRICTED},
            {S("slot"), static_cast<int>(std::min<quint32>(e.slot(), 9))}, {S("colour"), colour}, {S("latencyMs"), rtt},
            {S("health"), rtt < 0 ? S("unknown") : rtt < 20 ? S("good") : rtt < 60 ? S("degraded") : S("bad")}, {S("frameAgeSec"), 0},
            {S("address"), profile && !profile->host().empty() ? Q(profile->host()) + (profile->port() ? S(":%1").arg(profile->port()) : QString()) : (e.addresses_size() ? Q(e.addresses(0)) : QString())},
            {S("surfaceId"), surface}, {S("sessionId"), s ? hexId(s->id()) : QString()}, {S("canWake"), !e.wake_on_lan().mac_address().empty()},
            {S("identityState"), identityState}, {S("capabilities"), caps}, {S("virtualDesktops"), QVariantList{}}, {S("remoteWidth"), size.width()}, {S("remoteHeight"), size.height()}};
}

void CoreBackend::scheduleRebuild() {
    if (!m_rebuildTimer.isActive()) m_rebuildTimer.start();
}

void CoreBackend::rebuild() {
    QVariantList eps;
    std::vector<const v1::Endpoint*> ordered;
    for (const auto& [id, e] : m_epMap) ordered.push_back(&e);
    std::stable_sort(ordered.begin(), ordered.end(), [](auto* a, auto* b) { return (a->slot() ? a->slot() : 99u) < (b->slot() ? b->slot() : 99u); });
    for (auto* e : ordered) eps.push_back(endpointRow(*e));
    syncEndpoints(eps);
    refreshIdentityPrompt();

    const v1::Workspace* active = activeWorkspace();
    auto solve = [](const v1::Workspace& w, const v1::Tile& t) {
        QRectF zone(0, 0, 1, 1);
        for (const auto& z : w.zones())
            if (z.id() == t.zone_id() && z.rect().width() > 0 && z.rect().height() > 0) zone = QRectF(z.rect().x(), z.rect().y(), z.rect().width(), z.rect().height());
        QRectF r(0, 0, 1, 1);
        if (t.rect().width() > 0 && t.rect().height() > 0) r = QRectF(t.rect().x(), t.rect().y(), t.rect().width(), t.rect().height());
        QRectF out(zone.x() + r.x() * zone.width(), zone.y() + r.y() * zone.height(), r.width() * zone.width(), r.height() * zone.height());
        return out.intersected(QRectF(0, 0, 1, 1));
    };
    QVariantList wsRows, tiles, zones;
    QString maximised;
    for (const auto& [id, w] : m_wsMap) {
        QVariantList minis;
        bool restricted = false;
        for (const auto& t : w.tiles()) {
            const QRectF r = solve(w, t);
            minis.push_back(QVariantMap{{S("endpointId"), hexId(t.endpoint_id())}, {S("x"), r.x()}, {S("y"), r.y()}, {S("w"), r.width()}, {S("h"), r.height()}});
            if (auto it = m_epMap.find(t.endpoint_id()); it != m_epMap.end()) restricted = restricted || it->second.trust_zone() == v1::TRUST_ZONE_RESTRICTED;
        }
        wsRows.push_back(QVariantMap{{S("id"), hexId(id)}, {S("name"), Q(w.name()).left(64)}, {S("slot"), static_cast<int>(w.slot())}, {S("trustZone"), restricted ? S("production") : S("work")},
                                     {S("protectedZone"), restricted}, {S("bannerText"), restricted ? S("RESTRICTED ZONE · clipboard and file transfer into this zone require confirmation") : QString()},
                                     {S("active"), active && active->id() == id}, {S("templateName"), S("%1 zones").arg(w.zones_size())}, {S("tiles"), minis}});
    }
    if (active) {
        int zi = 0;
        for (const auto& z : active->zones())
            zones.push_back(QVariantMap{{S("id"), hexId(z.id())}, {S("index"), zi++}, {S("x"), z.rect().x()}, {S("y"), z.rect().y()}, {S("w"), z.rect().width()}, {S("h"), z.rect().height()}});
        int ti = 0;
        for (const auto& t : active->tiles()) {
            const QRectF r = solve(*active, t);
            QString surface = !t.surface_id().empty() && m_surfaces.count(t.surface_id()) ? surfaceKey(t.surface_id()) : QString();
            if (surface.isEmpty())
                if (const v1::Session* s = sessionForEndpoint(t.endpoint_id()))
                    for (const auto& su : s->surfaces())
                        if (surface.isEmpty() && su.shm().window_id() == 0 && m_surfaces.count(su.surface_id())) surface = surfaceKey(su.surface_id());
            tiles.push_back(QVariantMap{{S("id"), hexId(t.id())}, {S("endpointId"), hexId(t.endpoint_id())}, {S("surfaceId"), surface}, {S("displayId"), S("display-1")},
                                        {S("zoneIndex"), ti++}, {S("x"), r.x()}, {S("y"), r.y()}, {S("w"), r.width()}, {S("h"), r.height()}, {S("fitMode"), fitName(t.fit_mode())}});
            if (t.zoomed()) maximised = hexId(t.id());
        }
    }
    m_zones.sync(zones);
    if (tiles.isEmpty()) {
        // Fresh install / empty workspace: show every endpoint that has a session (else all) in a default grid so a
        // newly added endpoint is immediately visible. Nothing is persisted; ids are "auto:<endpoint>".
        std::vector<const v1::Endpoint*> shown;
        for (auto* e : ordered) if (sessionForEndpoint(e->id())) shown.push_back(e);
        if (shown.empty()) shown = ordered;
        if (shown.size() > 9) shown.resize(9);
        const int n = static_cast<int>(shown.size());
        const int cols = n <= 1 ? 1 : n <= 2 ? 2 : n <= 6 ? 3 : 3, rowsN = n == 0 ? 1 : (n + cols - 1) / cols;
        // Up to three endpoints use rws::layout templates chosen for the primary display's aspect (ultrawide gets
        // a main + side split instead of equal halves); larger sets keep the grid whose last row stretches.
        std::vector<rws::layout::Zone> zonesT;
        if (n >= 1 && n <= 3) {
            const QScreen* ps = QGuiApplication::primaryScreen();
            const double aspect = ps && ps->geometry().height() > 0 ? static_cast<double>(ps->geometry().width()) / ps->geometry().height() : 16.0 / 9.0;
            const bool ultrawide = aspect >= 21.0 / 9.0 - 0.02;
            const char* name = n == 1 ? "full" : n == 2 ? (ultrawide ? "66/34" : "50/50") : (ultrawide ? "33/34/33" : "main+two-stacked-right");
            if (auto z = rws::layout::makeTemplate(name, "primary", aspect); z && static_cast<int>(z->size()) >= n) zonesT = std::move(*z);
        }
        for (int i = 0; i < n; ++i) {
            const QString ep = hexId(shown[i]->id());
            if (!zonesT.empty()) {
                const rws::layout::NormRect& r = zonesT[static_cast<std::size_t>(i)].rect;
                tiles.push_back(QVariantMap{{S("id"), S("auto:") + ep}, {S("endpointId"), ep}, {S("surfaceId"), endpoint(ep).value(S("surfaceId"))}, {S("displayId"), S("display-1")},
                                            {S("zoneIndex"), i}, {S("x"), r.x}, {S("y"), r.y}, {S("w"), r.w}, {S("h"), r.h}, {S("fitMode"), S("contain")}});
                continue;
            }
            const int inRow = (i / cols == rowsN - 1) ? n - cols * (rowsN - 1) : cols;  // last row stretches
            tiles.push_back(QVariantMap{{S("id"), S("auto:") + ep}, {S("endpointId"), ep}, {S("surfaceId"), endpoint(ep).value(S("surfaceId"))}, {S("displayId"), S("display-1")},
                                        {S("zoneIndex"), i}, {S("x"), static_cast<double>(i % cols) / inRow}, {S("y"), static_cast<double>(i / cols) / rowsN},
                                        {S("w"), 1.0 / inRow}, {S("h"), 1.0 / rowsN}, {S("fitMode"), S("contain")}});
        }
    }
    for (QVariant& tv : tiles) {
        QVariantMap t = tv.toMap();
        if (m_fitOverride.contains(t.value(S("id")).toString())) { t[S("fitMode")] = m_fitOverride.value(t.value(S("id")).toString()); tv = t; }
    }
    m_tiles.sync(tiles);
    syncWorkspaces(wsRows, active ? hexId(active->id()) : QString());

    // Core tracks focus per session; map it onto the tile showing that session.
    if (m_tiles.indexOfId(m_focusId) < 0 && !m_focusSession.empty())
        for (const QVariantMap& t : m_tiles.rows())
            if (endpoint(t.value(S("endpointId")).toString()).value(S("sessionId")).toString() == hexId(m_focusSession)) { m_focusId = t.value(S("id")).toString(); break; }
    QString focus = m_focusId;
    if (coreState() != S("connected") || m_tiles.indexOfId(focus) < 0) focus.clear();
    setFocus(focus, m_tiles.indexOfId(m_prevId) >= 0 ? m_prevId : QString());
    if (maximised.isEmpty() && m_localMax && !focus.isEmpty()) maximised = focus;
    setMaximisedTileId(maximised);
    // Visibility tiers (§14.3) so core can throttle background sessions.
    if (m_ready)
        for (const QVariantMap& t : m_tiles.rows()) {
            const QString id = t.value(S("id")).toString();
            const int tier = id == focus ? v1::VISIBILITY_TIER_FOCUSED : (maximised.isEmpty() || maximised == id) ? v1::VISIBILITY_TIER_VISIBLE : v1::VISIBILITY_TIER_HIDDEN_PERSISTENT;
            if (m_reportedTier.value(id, 0) == tier) continue;
            m_reportedTier.insert(id, tier);
            v1::ClientToCore msg;
            auto* g = msg.mutable_report_tile_geometry();
            g->set_tile_id(id.startsWith(S("auto:")) ? bytesId(id.mid(5)) : bytesId(id));  // auto tiles are addressed by endpoint id
            g->set_visibility(static_cast<v1::VisibilityTier>(tier));
            g->set_scale(1.0);
            fire(msg);
        }

    QVariantList projections;
    for (const auto& [id, p] : m_projectionsById) {
        const auto it = m_epMap.find(p.endpoint_id());
        projections.push_back(QVariantMap{{S("id"), hexId(id)}, {S("endpointId"), hexId(p.endpoint_id())}, {S("endpointName"), it != m_epMap.end() ? Q(it->second.display_name()) : QString()},
                                          {S("name"), Q(p.alias())}, {S("mode"), S("mode %1").arg(static_cast<int>(p.negotiated_mode()))}, {S("state"), S("state %1").arg(static_cast<int>(p.state()))}});
    }
    m_projections.sync(projections);

    QVariantList wins;
    int cascade = 0;
    QHash<std::string, int> hostIndex;
    for (const auto& [key, w] : m_windows) {
        const auto sit = m_sessions.find(w.session_id());
        if (sit == m_sessions.end() || (w.state_flags() != 0 && !(w.state_flags() & v1::WINDOW_STATE_FLAG_VISIBLE)) || (w.state_flags() & v1::WINDOW_STATE_FLAG_POPUP)) continue;
        if (w.rect().width() < 8 || w.rect().height() < 8 || w.rect().width() > 16384 || w.rect().height() > 16384) continue;
        QString surface = !w.surface_id().empty() && m_surfaces.count(w.surface_id()) ? surfaceKey(w.surface_id()) : QString();
        const bool dedicated = !surface.isEmpty();
        if (surface.isEmpty())
            for (const auto& su : sit->second.surfaces())
                if (surface.isEmpty() && su.shm().window_id() == 0 && m_surfaces.count(su.surface_id())) surface = surfaceKey(su.surface_id());
        const QString id = hexId(w.session_id()) + QLatin1Char(':') + QString::number(w.window_id());
        if (!hostIndex.contains(sit->second.endpoint_id())) hostIndex.insert(sit->second.endpoint_id(), static_cast<int>(hostIndex.size()));
        const int shift = hostIndex.value(sit->second.endpoint_id()) * 56;  // cascade hosts so equal remote layouts do not hide each other
        const QRect local = m_windowGeometry.value(id, QRect(std::max(0, w.rect().x()) + 40 + shift, std::max(0, w.rect().y()) + 60 + shift, static_cast<int>(w.rect().width()) + 6, static_cast<int>(w.rect().height()) + 30));
        ++cascade;
        wins.push_back(QVariantMap{{S("id"), id}, {S("endpointId"), hexId(sit->second.endpoint_id())}, {S("surfaceId"), surface}, {S("title"), Q(w.title()).left(200)}, {S("app"), Q(w.app_id()).left(80)},
                                   {S("sx"), dedicated ? 0 : w.rect().x()}, {S("sy"), dedicated ? 0 : w.rect().y()}, {S("sw"), static_cast<int>(w.rect().width())}, {S("sh"), static_cast<int>(w.rect().height())},
                                   {S("x"), local.x()}, {S("y"), local.y()}, {S("w"), local.width()}, {S("h"), local.height()},
                                   {S("state"), (w.state_flags() & v1::WINDOW_STATE_FLAG_MINIMIZED) ? S("minimised") : S("normal")}});
    }
    m_remoteWindows.sync(wins);

    // Command list: shell-local view commands + the core command ids the shell knows how to address.
    if (m_commands.count() == 0) {
        struct C { const char* id; const char* title; const char* cat; const char* key; };
        static const C cmds[] = {
            {"view.overview.toggle", "Overview", "Navigate", "Space"}, {"view.palette.open", "Command palette", "Navigate", "P"}, {"view.workspaces.toggle", "Workspace switcher", "Navigate", "N"},
            {"focus.direction", "Focus left / down / up / right", "Navigate", "H J K L"}, {"focus.previous", "Previous endpoint", "Navigate", "`"}, {"focus.cycleRecent", "Cycle recent endpoints", "Navigate", "Tab"},
            {"focus.clear", "Clear input focus", "Navigate", "0"}, {"input.escape", "Release capture / cancel", "Navigate", "Esc"}, {"tile.maximise.toggle", "Maximise / restore", "Tile", "Enter"},
            {"tile.peek", "Temporary peek", "Tile", "Z"}, {"tile.move", "Move tile mode", "Tile", "M"}, {"tile.pip.toggle", "Picture-in-picture", "Tile", "I"}, {"tile.fit.cycle", "Cycle fit mode", "Tile", "F"},
            {"view.zoneEdit.toggle", "Edit zones / templates", "Tile", "T"}, {"view.seamless.toggle", "Seamless windows mode", "Tile", "X"}, {"layout.save", "Save layout", "Tile", ""},
            {"endpoint.wake", "Wake endpoint", "Session", "W"}, {"endpoint.connect", "Connect / reconnect", "Session", "R"}, {"endpoint.disconnect", "Disconnect transport", "Session", "D"},
            {"view.inspector.toggle", "Endpoint inspector", "Session", "E"}, {"output.suppress.toggle", "Suppress / resume output", "Session", "Q"}, {"key.special", "Send Ctrl+Alt+Del", "Session", "S"},
            {"security.shield.toggle", "Shield (hide remote pixels)", "Session", "⌫"}, {"view.addEndpoint.open", "Add endpoint…", "Session", ""}, {"view.identity.review", "Review server identity", "Session", ""},
            {"audio.followFocus.toggle", "Audio follows focus", "Media & data", "A"}, {"audio.pin.toggle", "Pin focused audio", "Media & data", "⇧ A"}, {"audio.muteAll.toggle", "Mute all remote audio", "Media & data", "U"},
            {"clipboard.history", "Clipboard provenance", "Media & data", "C"}, {"clipboard.paste", "Paste into focused endpoint", "Media & data", "V"}, {"clipboard.clear", "Clear clipboard", "Media & data", ""},
            {"clipboard.offer.accept", "Clipboard: allow pending transfer", "Media & data", ""}, {"clipboard.offer.reject", "Clipboard: block pending transfer", "Media & data", ""}};
        QVariantList rows;
        for (const C& c : cmds)
            rows.push_back(QVariantMap{{S("id"), S(c.id)}, {S("title"), S(c.title)}, {S("category"), S(c.cat)}, {S("binding"), *c.key ? S("<Leader> ") + S(c.key) : QString()}, {S("enabled"), true}, {S("reason"), QString()}});
        m_commands.sync(rows);
    }
    setAudio({{S("followFocus"), true}, {S("pinnedEndpointId"), QString()}, {S("mutedAll"), false}, {S("sourceEndpointId"), QString()}, {S("sourceName"), QString()}});
}

// Changed = core says the fingerprint differs from a pin. Accept every shape core has published: the decision
// event flag, a pinned fingerprint that differs, or the session's IDENTITY_MISMATCH error.
bool CoreBackend::identityChanged(const v1::Session& s) const {
    if (auto it = m_identity.find(s.id()); it != m_identity.end()) {
        const auto& r = it->second;
        if (r.observed().changed_from_pinned()) return true;
        if (!r.pinned_fingerprint_sha256().empty() && r.pinned_fingerprint_sha256() != r.observed().identity().fingerprint_sha256()) return true;
        return false;
    }
    return s.last_error().code() == v1::ERROR_CODE_IDENTITY_MISMATCH;
}

void CoreBackend::refreshIdentityPrompt() {
    if (m_reviewEndpoint.empty()) { setIdentityPrompt({}); return; }
    const v1::Session* s = sessionForEndpoint(m_reviewEndpoint);
    const auto eit = m_epMap.find(m_reviewEndpoint);
    if (!s || eit == m_epMap.end()) { m_reviewEndpoint.clear(); setIdentityPrompt({}); return; }
    const auto req = m_identity.find(s->id());
    const bool pending = s->state() == v1::SESSION_STATE_IDENTITY_BLOCKED && (req != m_identity.end() || (s->pending_identity_request_id() != 0 && s->has_peer_identity()));
    if (!pending) {
        if (!m_reviewAwaitingCore) m_reviewEndpoint.clear();  // decided elsewhere or no longer blocked
        setIdentityPrompt({});
        return;
    }
    m_reviewAwaitingCore = false;
    const v1::PeerIdentity& id = req != m_identity.end() ? req->second.observed().identity() : s->peer_identity();
    const QVariantMap row = endpoint(hexId(m_reviewEndpoint));
    setIdentityPrompt({{S("active"), true}, {S("sessionId"), hexId(s->id())}, {S("endpointId"), hexId(m_reviewEndpoint)},
                       {S("endpointName"), Q(eit->second.display_name()).left(64)}, {S("address"), row.value(S("address"))}, {S("protocol"), row.value(S("protocol"))},
                       {S("fingerprint"), Q(id.fingerprint_sha256()).left(128)},
                       {S("pinnedFingerprint"), req != m_identity.end() ? Q(req->second.pinned_fingerprint_sha256()).left(128) : Q(eit->second.last_fingerprint_sha256()).left(128)},
                       {S("subject"), Q(id.subject()).left(200)}, {S("changed"), identityChanged(*s)}});
}

void CoreBackend::reviewIdentity(const QString& endpointId) {
    const std::string ep = bytesId(endpointId);
    const v1::Session* s = sessionForEndpoint(ep);
    if (!m_ready || !m_epMap.count(ep)) return;
    m_reviewEndpoint = ep;
    const bool pending = s && s->state() == v1::SESSION_STATE_IDENTITY_BLOCKED && (m_identity.count(s->id()) || (s->pending_identity_request_id() != 0 && s->has_peer_identity()));
    if (!pending) {
        // Nothing to decide yet: reconnect so the server presents its identity again; the prompt opens when core asks.
        m_reviewAwaitingCore = true;
        coreCommand("session.reconnect", {{"endpoint", endpointId.toStdString()}}, S("Reconnect to review identity"));
    }
    refreshIdentityPrompt();
}

void CoreBackend::decideIdentity(const QString& sessionId, bool accept, bool pin) {
    const std::string sid = bytesId(sessionId);
    const auto sit = m_sessions.find(sid);
    if (sit == m_sessions.end()) return;
    const auto it = m_identity.find(sid);
    const quint64 requestId = it != m_identity.end() ? it->second.observed().request_id() : sit->second.pending_identity_request_id();
    const std::string fingerprint = it != m_identity.end() ? it->second.observed().identity().fingerprint_sha256() : sit->second.peer_identity().fingerprint_sha256();
    if (fingerprint.empty()) return;
    v1::ClientToCore msg;
    auto* d = msg.mutable_certificate_decision();
    d->set_session_id(sid);
    d->mutable_decision()->set_request_id(requestId);
    d->mutable_decision()->set_accept(accept);
    d->mutable_decision()->set_pin(accept && pin);
    d->mutable_decision()->set_fingerprint_sha256(fingerprint);  // the decision is bound to exactly what was shown
    const QString name = endpoint(hexId(sit->second.endpoint_id())).value(S("name")).toString();
    request(msg, [this, accept, name](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) emit notification(S("error"), S("Identity decision failed"), errorText(r.error()));
        else emit notification(accept ? S("success") : S("info"), accept ? S("Identity trusted") : S("Identity rejected"), name);
    });
    if (it != m_identity.end()) m_identity.erase(it);
    m_reviewEndpoint.clear();
    m_reviewAwaitingCore = false;
    setIdentityPrompt({});
}

// ---------------- reports ----------------

void CoreBackend::applyCoreFocus(const v1::FocusState& f) {
    m_focusSession = f.session_id();
    QString next;
    if (!f.tile_id().empty() && m_tiles.indexOfId(hexId(f.tile_id())) >= 0) next = hexId(f.tile_id());
    else if (!f.session_id().empty())
        for (const QVariantMap& t : m_tiles.rows())
            if (endpoint(t.value(S("endpointId")).toString()).value(S("sessionId")).toString() == hexId(f.session_id())) {
                // Keep the user's tile when several tiles show the same session.
                if (next.isEmpty() || t.value(S("id")).toString() == m_focusId) next = t.value(S("id")).toString();
            }
    if (f.session_id().empty() && f.tile_id().empty()) next.clear();
    else if (next.isEmpty()) return;  // tile not known yet; rebuild() resolves it from m_focusSession
    if (next != m_focusId) {
        if (!m_focusId.isEmpty()) m_prevId = m_focusId;
        m_focusId = next;
    }
}

void CoreBackend::reportFocus() {}

void CoreBackend::reportTopology() {
    v1::ClientToCore msg;
    auto* topo = msg.mutable_report_display_topology()->mutable_topology();
    for (QScreen* s : QGuiApplication::screens()) {
        auto* d = topo->add_displays();
        d->set_key((s->manufacturer() + QLatin1Char('/') + s->model() + QLatin1Char('/') + s->serialNumber() + QLatin1Char('/') + s->name()).toStdString());
        d->set_name(s->name().toStdString());
        d->set_manufacturer(s->manufacturer().toStdString());
        d->set_model(s->model().toStdString());
        d->set_serial(s->serialNumber().toStdString());
        const QRect g = s->geometry();
        d->mutable_geometry()->set_x(g.x());
        d->mutable_geometry()->set_y(g.y());
        d->mutable_geometry()->set_width(static_cast<quint32>(g.width()));
        d->mutable_geometry()->set_height(static_cast<quint32>(g.height()));
        d->set_scale(s->devicePixelRatio());
        d->set_primary(s == QGuiApplication::primaryScreen());
        d->mutable_physical_mm()->set_width(static_cast<quint32>(std::max(0.0, s->physicalSize().width())));
        d->mutable_physical_mm()->set_height(static_cast<quint32>(std::max(0.0, s->physicalSize().height())));
        d->set_refresh_mhz(static_cast<quint32>(std::max(0.0, s->refreshRate() * 1000)));
    }
    fire(msg);
}

void CoreBackend::setLocalFocus(const QString& tileId) {
    if (tileId == m_focusId) return;
    if (!m_focusId.isEmpty()) {
        releaseAllInput(m_focusId);
        m_prevId = m_focusId;
    }
    m_focusId = tileId;
    const QString ep = m_tiles.byId(tileId).value(S("endpointId")).toString();
    m_focusSession = tileId.isEmpty() ? std::string() : bytesId(endpoint(ep).value(S("sessionId")).toString());
    // Core owns the safe transition and input eligibility; it answers with FocusChanged.
    if (tileId.isEmpty()) coreCommand("tile.focus.clear", {}, S("Clear focus"));
    else coreCommand("tile.focus.endpoint", {{"endpoint", ep.toStdString()}}, S("Focus"));
    rebuild();
}

bool CoreBackend::focusDirectionLocal(const QString& dir) {
    const QVariantMap cur = m_tiles.byId(m_focusId);
    if (cur.isEmpty()) {
        if (m_tiles.count() == 0) return false;
        setLocalFocus(m_tiles.get(0).value(S("id")).toString());
        return true;
    }
    // §11.6 via rws::layout: candidates in workspace logical units (normalised rects scaled by the display aspect).
    const QScreen* ps = QGuiApplication::primaryScreen();
    const double aspect = ps && ps->geometry().height() > 0 ? static_cast<double>(ps->geometry().width()) / ps->geometry().height() : 16.0 / 9.0;
    std::vector<rws::layout::FocusCandidate> candidates;
    std::vector<QString> ids;
    rws::TileId current{};
    for (const QVariantMap& t : m_tiles.rows()) {
        rws::layout::FocusCandidate c;
        c.id = rws::TileId::generate();
        c.rect = {t.value(S("x")).toDouble() * aspect * 1000, t.value(S("y")).toDouble() * 1000, t.value(S("w")).toDouble() * aspect * 1000, t.value(S("h")).toDouble() * 1000};
        if (t.value(S("id")).toString() == m_prevId) c.lastFocusSeq = 1;
        if (t.value(S("id")) == cur.value(S("id"))) current = c.id;
        ids.push_back(t.value(S("id")).toString());
        candidates.push_back(c);
    }
    const auto d = dir == S("left") ? rws::layout::Direction::Left : dir == S("right") ? rws::layout::Direction::Right : dir == S("up") ? rws::layout::Direction::Up : rws::layout::Direction::Down;
    QString best;
    if (const auto hit = rws::layout::directionalFocus(candidates, current, d))
        for (std::size_t k = 0; k < candidates.size(); ++k)
            if (candidates[k].id == *hit) best = ids[k];
    if (best.isEmpty()) return false;
    setLocalFocus(best);
    return true;
}

// ---------------- commands ----------------

bool CoreBackend::coreCommand(const std::string& id, const std::map<std::string, std::string>& args, const QString& what, Reply extra) {
    if (!m_ready) {
        emit notification(S("error"), S("rws-core is not connected"), what + S(" was not sent"));
        return false;
    }
    v1::ClientToCore msg;
    auto* c = msg.mutable_invoke_command();
    c->set_command_id(id);
    for (const auto& [k, v] : args) (*c->mutable_args())[k] = v;
    request(msg, [this, what, extra](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) emit notification(r.error().code() == v1::ERROR_CODE_UNSUPPORTED ? S("warn") : S("error"), what, errorText(r.error()));
        else if (r.has_invoke_command() && !r.invoke_command().accepted()) emit notification(S("warn"), what, S("rws-core did not accept the command"));
        if (extra) extra(r);
    });
    return true;
}

bool CoreBackend::invokeCommand(const QString& id, const QVariantMap& args) {
    auto endpointArg = [&]() -> std::map<std::string, std::string> {
        QString ep = args.value(S("endpointId")).toString();
        if (ep.isEmpty()) ep = focusedEndpoint().value(S("id")).toString();
        return ep.isEmpty() ? std::map<std::string, std::string>{} : std::map<std::string, std::string>{{"endpoint", ep.toStdString()}};
    };
    const std::string dir = args.value(S("direction")).toString().toStdString();
    // Shell-owned focus (§20.2): applied locally, reported to core, which performs the safe transition.
    if (id == S("focus.tile")) { setLocalFocus(args.value(S("tileId")).toString()); return true; }
    if (id == S("focus.endpoint")) {
        const QString ep = args.value(S("endpointId")).toString();
        for (const QVariantMap& t : m_tiles.rows())
            if (t.value(S("endpointId")).toString() == ep) { setLocalFocus(t.value(S("id")).toString()); return true; }
        return coreCommand("tile.focus.endpoint", {{"endpoint", ep.toStdString()}}, S("Focus endpoint"));
    }
    if (id == S("focus.clear")) { m_localMax = false; setLocalFocus({}); return true; }
    if (id == S("focus.slot")) {
        const int slot = args.value(S("slot")).toInt();
        for (const QVariantMap& t : m_tiles.rows())  // visible in this workspace: focus that tile directly
            if (endpoint(t.value(S("endpointId")).toString()).value(S("slot")).toInt() == slot) { setLocalFocus(t.value(S("id")).toString()); return true; }
        return coreCommand("tile.focus.slot", {{"slot", std::to_string(slot)}}, S("Focus slot"));
    }
    // Directional / recency focus and temporary geometry are presentation state: core only forwards these to the shell.
    if (id == S("focus.direction")) return focusDirectionLocal(args.value(S("direction")).toString());
    if (id == S("focus.previous")) { if (m_prevId.isEmpty() || m_tiles.indexOfId(m_prevId) < 0) return false; setLocalFocus(QString(m_prevId)); return true; }
    if (id == S("focus.cycleRecent")) {
        if (m_tiles.count() == 0) return false;
        setLocalFocus(m_tiles.get((m_tiles.indexOfId(m_focusId) + 1) % m_tiles.count()).value(S("id")).toString());
        return true;
    }
    if (id == S("input.escape")) { if (!m_focusId.isEmpty()) releaseAllInput(m_focusId); return true; }
    if (id == S("tile.maximise.toggle")) {
        if (m_focusId.isEmpty()) { emit notification(S("warn"), S("No target"), S("Focus a tile to maximise it")); return false; }
        m_localMax = !m_localMax;  // temporary geometry (§11.2): never written to the workspace
        rebuild();
        return true;
    }
    if (id == S("tile.fit.cycle")) {
        static const QStringList modes{S("contain"), S("cover"), S("oneToOne"), S("stretch")};
        const QVariantMap t = m_tiles.byId(m_focusId);
        if (t.isEmpty()) return false;
        m_fitOverride.insert(m_focusId, modes[(modes.indexOf(t.value(S("fitMode")).toString()) + 1) % modes.size()]);
        rebuild();
        return true;
    }
    if (id == S("tile.swap")) return coreCommand("tile.swap.direction", {{"direction", dir}}, S("Swap tile"));
    if (id == S("tile.resize")) return coreCommand("tile.resize", {{"direction", dir}}, S("Resize tile"));
    if (id == S("tile.peek") || id == S("tile.move") || id == S("tile.pip.toggle") || id == S("clipboard.history") || id == S("clipboard.clear") || id == S("projection.inspect"))
        return coreCommand(id.toStdString(), {}, id);
    if (id == S("workspace.lock.toggle")) return coreCommand("workspace.edit.toggle", {}, S("Workspace edit lock"));
    if (id == S("layout.save")) return coreCommand("workspace.layout.save", {}, S("Save layout"));
    if (id == S("workspace.activate")) {
        std::map<std::string, std::string> a;
        if (args.contains(S("slot"))) a["slot"] = std::to_string(args.value(S("slot")).toInt());
        else {
            const QVariantMap w = workspaces()->byId(args.value(S("id")).toString());
            if (w.value(S("slot")).toInt() > 0) a["slot"] = std::to_string(w.value(S("slot")).toInt());
            else a["name"] = w.value(S("name")).toString().toStdString();
        }
        return coreCommand("workspace.activate", a, S("Activate workspace"));
    }
    if (id == S("endpoint.wake")) return coreCommand("session.wake", endpointArg(), S("Wake"));
    if (id == S("endpoint.connect")) return coreCommand("session.connect", endpointArg(), S("Connect"));
    if (id == S("endpoint.disconnect")) return coreCommand("session.disconnect", endpointArg(), S("Disconnect"));
    if (id == S("output.suppress.toggle")) return coreCommand("session.output.toggle", {}, S("Output"));
    if (id == S("key.special")) return coreCommand("session.special_key.send", {{"key", args.value(S("key"), S("ctrl_alt_del")).toString().toStdString()}}, S("Special key"));
    if (id == S("audio.followFocus.toggle")) return coreCommand("audio.follow_focus", {}, S("Audio follows focus"));
    if (id == S("audio.pin.toggle")) return coreCommand("audio.pin.toggle", {}, S("Pin audio"));
    if (id == S("audio.muteAll.toggle")) return coreCommand("audio.mute_all", {}, S("Mute all"));
    if (id == S("security.shield.toggle") || id == S("security.shield.on") || id == S("security.shield.off")) {
        const bool on = id.endsWith(S("on")) ? true : id.endsWith(S("off")) ? false : !shielded();
        return coreCommand("security.shield", {{"enabled", on ? "true" : "false"}}, S("Shield"));
    }
    if (id == S("clipboard.paste") || id == S("clipboard.offer.accept")) {
        const bool confirm = id == S("clipboard.offer.accept");
        if (confirm && !clipboardOffer().value(S("active")).toBool()) return false;
        const QVariantMap target = focusedEndpoint();
        if (confirm) setClipboardOffer({});
        return coreCommand("clipboard.paste", confirm ? std::map<std::string, std::string>{{"confirm", "true"}} : std::map<std::string, std::string>{}, S("Paste"),
                           [this, target, confirm](const v1::Response& r) {
            if (r.error().code() != v1::ERROR_CODE_OK || !r.has_invoke_command()) return;
            const auto& res = r.invoke_command().result();
            const auto st = res.find("status");
            const QString status = st == res.end() ? QString() : Q(st->second);
            if (!confirm && status.contains(S("confirm"), Qt::CaseInsensitive)) {
                const auto oz = res.find("origin_zone"), tz = res.find("target_zone");
                const auto oe = m_epMap.find(m_lastOffer.origin_endpoint_id());
                setClipboardOffer({{S("active"), true}, {S("id"), hexId(m_lastOffer.offer_id())}, {S("originName"), oe != m_epMap.end() ? Q(oe->second.display_name()) : S("This controller")},
                                   {S("originZone"), oz == res.end() ? QString() : Q(oz->second)}, {S("targetName"), target.value(S("name"))}, {S("targetZone"), tz == res.end() ? QString() : Q(tz->second)},
                                   {S("kind"), S("Text")}, {S("sizeLabel"), m_lastOffer.total_size_bytes() ? S("%1 bytes").arg(m_lastOffer.total_size_bytes()) : S("size unknown")}});
            } else if (!status.isEmpty() && !status.contains(S("deliver"), Qt::CaseInsensitive)) {
                emit notification(S("warn"), S("Clipboard not pasted"), status);
            }
        });
    }
    if (id == S("clipboard.offer.reject")) { setClipboardOffer({}); emit notification(S("info"), S("Clipboard transfer blocked"), {}); return true; }
    if (id == S("dev.fakeEndpoint")) {
        // Development helper (scripts only, not in the palette): simulated endpoint + one-tile workspace + connect.
        if (!m_ready) return false;
        v1::ClientToCore up;
        v1::Endpoint* e = up.mutable_upsert_endpoint()->mutable_endpoint();
        e->set_display_name("Mock Endpoint");
        e->set_alias("mock");
        e->set_os_family(v1::OS_FAMILY_LINUX);
        e->set_trust_zone(v1::TRUST_ZONE_WORK);
        e->set_slot(1);
        e->set_colour("#4FC3F7");
        auto* p = e->add_profiles();
        p->set_name("default");
        p->set_protocol(v1::PROTOCOL_FAKE);
        p->set_session_mode(v1::SESSION_MODE_SESSION);
        p->set_is_default(true);
        request(up, [this](const v1::Response& r) {
            if (r.error().code() != v1::ERROR_CODE_OK || !r.has_upsert_endpoint()) { emit notification(S("error"), S("dev.fakeEndpoint"), errorText(r.error())); return; }
            const std::string epId = r.upsert_endpoint().endpoint().id();
            v1::ClientToCore ws;
            v1::Workspace* w = ws.mutable_upsert_workspace()->mutable_workspace();
            w->set_name("Mock");
            w->set_slot(1);
            auto* z = w->add_zones();
            z->set_id(rws::ZoneId::generate().value.toBytes());
            z->set_name("main");
            z->mutable_rect()->set_width(1);
            z->mutable_rect()->set_height(1);
            auto* t = w->add_tiles();
            t->set_id(rws::TileId::generate().value.toBytes());
            t->set_endpoint_id(epId);
            t->set_zone_id(z->id());
            t->mutable_rect()->set_width(1);
            t->mutable_rect()->set_height(1);
            t->set_fit_mode(v1::FIT_MODE_CONTAIN);
            t->set_input_eligible(true);
            request(ws, [this, epId](const v1::Response& wr) {
                if (wr.error().code() != v1::ERROR_CODE_OK) { emit notification(S("error"), S("dev.fakeEndpoint workspace"), errorText(wr.error())); return; }
                coreCommand("workspace.activate", {{"slot", "1"}}, S("Activate workspace"));
                coreCommand("session.connect", {{"endpoint", hexId(epId).toStdString()}}, S("Connect"));
            });
        });
        return true;
    }
    if (id == S("view.seamless.toggle")) { setSeamless(!seamless()); return true; }  // presentation mode is shell-local
    if (id == S("layout.template.apply")) {
        emit notification(S("warn"), S("Not supported yet"), S("Applying zone templates through rws-core (UpsertWorkspace) is not wired in this build"));
        return false;
    }
    return coreCommand(id.toStdString(), {}, id);  // unknown ids are answered honestly by core (NotFound/Unsupported)
}

// ---------------- input ----------------

std::string CoreBackend::resolveTarget(const QString& target, quint64* windowId) const {
    if (target.startsWith(S("window:"))) {
        const QString rest = target.mid(7);
        const int colon = static_cast<int>(rest.lastIndexOf(QLatin1Char(':')));
        if (colon < 0) return {};
        const std::string sid = bytesId(rest.left(colon));
        if (windowId) *windowId = rest.mid(colon + 1).toULongLong();
        return m_sessions.count(sid) ? sid : std::string();
    }
    const QVariantMap tile = m_tiles.byId(target);
    const QString sid = endpoint(tile.value(S("endpointId")).toString()).value(S("sessionId")).toString();
    return sid.isEmpty() ? std::string() : bytesId(sid);
}

static quint32 modifierMask(int qtMods) {
    quint32 m = 0;
    if (qtMods & Qt::ShiftModifier) m |= v1::MODIFIER_MASK_SHIFT;
    if (qtMods & Qt::ControlModifier) m |= v1::MODIFIER_MASK_CONTROL;
    if (qtMods & Qt::AltModifier) m |= v1::MODIFIER_MASK_ALT;
    if (qtMods & Qt::MetaModifier) m |= v1::MODIFIER_MASK_SUPER;
    if (qtMods & Qt::GroupSwitchModifier) m |= v1::MODIFIER_MASK_ALTGR;
    return m;
}

void CoreBackend::sendKey(const QString& target, int qtKey, quint32 nativeScanCode, int modifiers, bool pressed, quint32 unicode) {
    Q_UNUSED(qtKey);
    quint64 window = 0;
    const std::string sid = resolveTarget(target, &window);
    if (sid.empty() || shielded()) return;
    const rws::input::Usage usage = rws::input::qtNativeScancodeLinuxToUsage(nativeScanCode);
    if (usage == rws::input::kNoUsage && nativeScanCode == 0 && unicode == 0) return;  // no identity at all: do not guess a key
    v1::ClientToCore msg;
    auto* k = msg.mutable_input()->mutable_keyboard();
    k->set_session_id(sid);
    k->set_sequence(++m_inputSequence);
    k->set_physical_usage(usage);
    k->set_platform_scancode(nativeScanCode);
    if (unicode >= 0x20 && unicode != 0x7f && unicode <= 0x10FFFF) k->set_unicode_scalar(unicode);  // text fallback for workers without a usage mapping
    k->set_pressed(pressed);
    k->set_active_modifiers(modifierMask(modifiers));
    k->set_window_id(window);
    fire(msg);
}

void CoreBackend::sendPointer(const QString& target, int kind, double x, double y, int buttons, int, double wheelDx, double wheelDy) {
    quint64 window = 0;
    const std::string sid = resolveTarget(target, &window);
    if (sid.empty() || shielded() || !(x >= 0) || !(y >= 0) || x > 65535 || y > 65535) return;
    v1::ClientToCore msg;
    auto* p = msg.mutable_input()->mutable_pointer();
    p->set_session_id(sid);
    p->set_sequence(++m_inputSequence);
    p->set_x(static_cast<int>(x));
    p->set_y(static_cast<int>(y));
    quint32 mask = 0;
    if (buttons & Qt::LeftButton) mask |= v1::POINTER_BUTTON_MASK_LEFT;
    if (buttons & Qt::RightButton) mask |= v1::POINTER_BUTTON_MASK_RIGHT;
    if (buttons & Qt::MiddleButton) mask |= v1::POINTER_BUTTON_MASK_MIDDLE;
    if (buttons & Qt::BackButton) mask |= v1::POINTER_BUTTON_MASK_BACK;
    if (buttons & Qt::ForwardButton) mask |= v1::POINTER_BUTTON_MASK_FORWARD;
    p->set_buttons(mask);
    if (kind == 3) {
        p->set_wheel_delta_x(static_cast<int>(std::clamp(wheelDx, -12000.0, 12000.0)));
        p->set_wheel_delta_y(static_cast<int>(std::clamp(wheelDy, -12000.0, 12000.0)));
    }
    p->set_window_id(window);
    fire(msg);
}

void CoreBackend::releaseAllInput(const QString& target) {
    const std::string sid = resolveTarget(target);
    if (sid.empty()) return;
    v1::ClientToCore msg;
    msg.mutable_input()->mutable_release_all()->set_session_id(sid);
    fire(msg);
}

// ---------------- endpoints and credentials ----------------

QString CoreBackend::addEndpoint(const QVariantMap& spec) {
    const QString name = spec.value(S("name")).toString().trimmed().left(64), host = spec.value(S("host")).toString().trimmed();
    const QString proto = spec.value(S("protocol")).toString(), mac = spec.value(S("wolMac")).toString().trimmed();
    const int port = spec.value(S("port")).toInt();
    static const QRegularExpression hostRe(S("^[A-Za-z0-9_.:\\-\\[\\]]{1,253}$")), macRe(S("^([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}$"));
    QString problem;
    if (!m_ready) problem = S("rws-core is not connected");
    else if (name.isEmpty()) problem = S("Name is required");
    else if (!hostRe.match(host).hasMatch()) problem = S("Host must be a DNS name or IP address");
    else if (proto != S("RDP") && proto != S("VNC")) problem = S("Protocol must be RDP or VNC");
    else if (port < 1 || port > 65535) problem = S("Port must be 1–65535");
    else if (!mac.isEmpty() && !macRe.match(mac).hasMatch()) problem = S("Wake-on-LAN MAC must look like 00:11:22:33:44:55");
    if (!problem.isEmpty()) { emit notification(S("error"), S("Cannot add endpoint"), problem); return {}; }
    const QString zone = spec.value(S("trustZone")).toString();
    PendingEndpoint pending;
    pending.vnc = proto == S("VNC");
    pending.username = spec.value(S("username")).toString().left(128).toStdString();
    v1::Endpoint& e = pending.endpoint;
    e.set_display_name(name.toStdString());
    e.set_alias(name.toLower().remove(QRegularExpression(S("[^a-z0-9_-]"))).left(32).toStdString());
    e.set_trust_zone(zone == S("production") ? v1::TRUST_ZONE_RESTRICTED : zone == S("personal") ? v1::TRUST_ZONE_PERSONAL : v1::TRUST_ZONE_WORK);
    e.add_addresses(host.toStdString());
    if (!mac.isEmpty()) e.mutable_wake_on_lan()->set_mac_address(mac.toLower().replace(QLatin1Char('-'), QLatin1Char(':')).toStdString());
    auto* p = e.add_profiles();
    p->set_name("default");
    p->set_protocol(pending.vnc ? v1::PROTOCOL_VNC : v1::PROTOCOL_RDP);
    p->set_host(host.toStdString());
    p->set_port(static_cast<quint32>(port));
    p->set_session_mode(spec.value(S("sessionMode")).toString() == S("console") ? v1::SESSION_MODE_CONSOLE_MIRROR : v1::SESSION_MODE_SESSION);
    p->set_username(pending.username);
    p->set_is_default(true);
    const QString requestId = S("add-%1").arg(m_nextRequest);
    m_pendingEndpoints.insert(requestId, std::move(pending));
    v1::ClientToCore msg;
    *msg.mutable_upsert_endpoint()->mutable_endpoint() = m_pendingEndpoints[requestId].endpoint;
    request(msg, [this, requestId, name](const v1::Response& r) {
        auto it = m_pendingEndpoints.find(requestId);
        if (it == m_pendingEndpoints.end()) return;
        if (r.error().code() != v1::ERROR_CODE_OK || !r.has_upsert_endpoint()) {
            wipe(it->secret);
            m_pendingEndpoints.erase(it);
            emit notification(S("error"), S("Endpoint was not added"), errorText(r.error()));
            return;
        }
        it->endpoint = r.upsert_endpoint().endpoint();
        it->endpointId = it->endpoint.id();
        emit notification(S("success"), S("Endpoint added"), name);
        finishEndpointCredential(requestId);
    });
    return requestId;
}

void CoreBackend::submitSecret(const QString& requestId, const QString& secret) {
    auto it = m_pendingEndpoints.find(requestId);
    if (it == m_pendingEndpoints.end()) return;
    it->secret = secret.toStdString();
    it->haveSecret = true;
    finishEndpointCredential(requestId);
}

void CoreBackend::finishEndpointCredential(const QString& requestId) {
    auto it = m_pendingEndpoints.find(requestId);
    if (it == m_pendingEndpoints.end() || !it->haveSecret || it->endpointId.empty()) return;
    if (it->secret.empty()) { m_pendingEndpoints.erase(it); return; }  // no password given: core will prompt on connect
    v1::ClientToCore msg;
    auto* sc = msg.mutable_set_credential();
    sc->mutable_credential()->set_name(it->endpoint.display_name());
    sc->mutable_credential()->set_username(it->username);
    sc->mutable_credential()->set_kind(it->vnc ? v1::CREDENTIAL_KIND_VNC_PASSWORD : v1::CREDENTIAL_KIND_PASSWORD);
    sc->mutable_credential()->add_allowed_endpoint_ids(it->endpointId);
    sc->mutable_secret()->set_secret(it->secret);
    sc->mutable_secret()->set_sensitive(true);
    sc->set_remember(true);
    wipe(it->secret);
    const v1::Endpoint endpoint = it->endpoint;
    m_pendingEndpoints.erase(it);
    request(msg, [this, endpoint](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK || !r.has_set_credential()) {
            emit notification(S("error"), S("Credential was not stored"), errorText(r.error()));
            return;
        }
        v1::ClientToCore link;  // reference the credential from the endpoint's default profile
        v1::Endpoint* e = link.mutable_upsert_endpoint()->mutable_endpoint();
        *e = endpoint;
        if (e->profiles_size() > 0) e->mutable_profiles(0)->set_credential_id(r.set_credential().credential().id());
        request(link, [this](const v1::Response& lr) {
            if (lr.error().code() != v1::ERROR_CODE_OK) emit notification(S("warn"), S("Credential stored but not linked"), errorText(lr.error()));
        });
    });
    // The serialized request held a copy of the secret; scrub ours.
    wipe(*sc->mutable_secret()->mutable_secret());
}

// ---------------- seamless windows ----------------

void CoreBackend::windowMoveRequested(const QString& windowId, int x, int y) {
    QRect r = m_windowGeometry.value(windowId, QRect(x, y, 0, 0));
    if (r.width() == 0) { const QVariantMap row = m_remoteWindows.byId(windowId); r.setSize(QSize(row.value(S("w")).toInt(), row.value(S("h")).toInt())); }
    r.moveTo(x, y);
    m_windowGeometry.insert(windowId, r);  // local placement only: the remote window keeps its remote position
    scheduleRebuild();
}

void CoreBackend::windowResizeRequested(const QString& windowId, int width, int height) {
    quint64 wid = 0;
    const std::string sid = resolveTarget(S("window:") + windowId, &wid);
    const QVariantMap row = m_remoteWindows.byId(windowId);
    QRect r(row.value(S("x")).toInt(), row.value(S("y")).toInt(), qBound(160, width, 8192), qBound(120, height, 8192));
    m_windowGeometry.insert(windowId, r);
    if (!sid.empty()) {
        v1::ClientToCore msg;
        auto* c = msg.mutable_window_command()->mutable_command();
        c->set_session_id(sid);
        c->set_window_id(wid);
        c->set_action(v1::WINDOW_ACTION_RESIZE);
        c->mutable_rect()->set_width(static_cast<quint32>(std::max(1, r.width() - 6)));   // minus the local frame
        c->mutable_rect()->set_height(static_cast<quint32>(std::max(1, r.height() - 30)));  // minus frame + title strip
        request(msg, [this](const v1::Response& resp) {
            if (resp.error().code() != v1::ERROR_CODE_OK) emit notification(S("warn"), S("Remote window was not resized"), errorText(resp.error()));
        });
    }
    scheduleRebuild();
}

void CoreBackend::windowCloseRequested(const QString& windowId) {
    quint64 wid = 0;
    const std::string sid = resolveTarget(S("window:") + windowId, &wid);
    if (sid.empty()) return;
    v1::ClientToCore msg;
    auto* c = msg.mutable_window_command()->mutable_command();
    c->set_session_id(sid);
    c->set_window_id(wid);
    c->set_action(v1::WINDOW_ACTION_CLOSE);
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) emit notification(S("warn"), S("Remote window was not closed"), errorText(r.error()));
    });
}

void CoreBackend::windowActivateRequested(const QString& windowId) {
    quint64 wid = 0;
    const std::string sid = resolveTarget(S("window:") + windowId, &wid);
    if (sid.empty()) return;
    v1::ClientToCore msg;
    auto* c = msg.mutable_window_command()->mutable_command();
    c->set_session_id(sid);
    c->set_window_id(wid);
    c->set_action(v1::WINDOW_ACTION_FOCUS);
    fire(msg);
    v1::ClientToCore focus;
    auto* f = focus.mutable_report_focus()->mutable_focus();
    f->set_workspace_id(m_activeWorkspace);
    f->set_session_id(sid);
    f->set_window_id(wid);
    fire(focus);
}
