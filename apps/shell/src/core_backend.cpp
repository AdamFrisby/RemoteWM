#include "core_backend.h"

#include <QRegularExpression>
#include <algorithm>
#include <cmath>

#include "rws/base/ids.h"
#include "rws/base/log.h"
#include "rws/ipc/auth.h"
#include "rws/ipc/framing.h"
#include "rws/ipc/paths.h"
#include "rws/render/frame_source_registry.h"

namespace v1 = rws::v1;
using rws::render::FrameSourceRegistry;

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
QString Q(const std::string& s) {
    return QString::fromStdString(s);
}
QString hexId(const std::string& bytes) {
    if (bytes.empty())
        return {};
    if (auto u = rws::Uuid::fromBytes(bytes))
        return Q(u->toString());
    return QString::fromLatin1(QByteArray::fromStdString(bytes).toHex());
}
std::string bytesId(const QString& text) {
    if (auto u = rws::Uuid::parse(text.toStdString()))
        return u->toBytes();
    return QByteArray::fromHex(text.toLatin1()).toStdString();
}
QString surfaceKey(const std::string& surfaceId) {
    return surfaceId.empty() ? QString() : S("surface:") + hexId(surfaceId);
}
void wipe(std::string& s) {
    volatile char* p = s.data();
    for (std::size_t i = 0; i < s.size(); ++i)
        p[i] = 0;
    s.clear();
}
bool isLive(v1::SessionState s) {
    return s == v1::SESSION_STATE_CONNECTED_FOCUSED || s == v1::SESSION_STATE_CONNECTED_BACKGROUND;
}
QString stateLabel(v1::SessionState s) {
    switch (s) {
        case v1::SESSION_STATE_WAKING:
            return S("Waking");
        case v1::SESSION_STATE_PROBING:
            return S("Probing");
        case v1::SESSION_STATE_AUTHENTICATING:
            return S("Authenticating");
        case v1::SESSION_STATE_AUTH_REQUIRED:
            return S("Authentication required");
        case v1::SESSION_STATE_IDENTITY_BLOCKED:
            return S("Identity not trusted");
        case v1::SESSION_STATE_CONNECTING:
            return S("Connecting");
        case v1::SESSION_STATE_CONNECTED_FOCUSED:
            return S("Live");
        case v1::SESSION_STATE_CONNECTED_BACKGROUND:
            return S("Live");
        case v1::SESSION_STATE_OUTPUT_SUPPRESSED:
            return S("Output paused");
        case v1::SESSION_STATE_RECONNECTING:
            return S("Reconnecting");
        case v1::SESSION_STATE_DISCONNECTING:
            return S("Offline");
        default:
            return S("Offline");
    }
}
QString zoneName(v1::TrustZone z, const std::string& custom) {
    switch (z) {
        case v1::TRUST_ZONE_PERSONAL:
            return S("personal");
        case v1::TRUST_ZONE_WORK:
            return S("work");
        case v1::TRUST_ZONE_RESTRICTED:
            return S("production");  // UI label for the restricted/protected zone
        case v1::TRUST_ZONE_UNTRUSTED:
            return S("Untrusted");
        case v1::TRUST_ZONE_CUSTOM:
            return custom.empty() ? S("Custom") : Q(custom);
        default:
            return S("work");
    }
}
rws::layout::FitMode fitFromProto(v1::FitMode f) {
    switch (f) {
        case v1::FIT_MODE_COVER:
            return rws::layout::FitMode::Cover;
        case v1::FIT_MODE_STRETCH:
            return rws::layout::FitMode::Stretch;
        case v1::FIT_MODE_ONE_TO_ONE:
            return rws::layout::FitMode::OneToOne;
        default:
            return rws::layout::FitMode::Contain;
    }
}
v1::FitMode fitToProto(rws::layout::FitMode f) {
    switch (f) {
        case rws::layout::FitMode::Cover:
            return v1::FIT_MODE_COVER;
        case rws::layout::FitMode::Stretch:
            return v1::FIT_MODE_STRETCH;
        case rws::layout::FitMode::OneToOne:
        case rws::layout::FitMode::SmartPan:
            return v1::FIT_MODE_ONE_TO_ONE;
        case rws::layout::FitMode::Contain:
            break;
    }
    return v1::FIT_MODE_CONTAIN;
}
template <typename Id>
Id idOf(const std::string& bytes) {
    if (auto u = rws::Uuid::fromBytes(bytes))
        return Id{*u};
    return Id{};
}
bool internalPanel(const std::string& name) {
    return name.starts_with("eDP") || name.starts_with("LVDS") || name.starts_with("DSI");
}

// ---- core <-> rws::layout conversions. Zone.display_key carries the topology-profile display alias. ----
rws::layout::WorkspaceLayout layoutFromProto(const v1::Workspace& w) {
    namespace L = rws::layout;
    L::WorkspaceLayout out;
    out.id = idOf<rws::WorkspaceId>(w.id());
    out.name = w.name().substr(0, 256);
    if (w.slot() > 0 && w.slot() <= 9)
        out.directSlot = static_cast<int>(w.slot());
    if (auto t = idOf<rws::TopologyProfileId>(w.topology_profile_id()); !t.isNil())
        out.preferredTopology = t;
    out.policy.privacyMode = w.privacy_mode();
    out.policy.layoutLocked = w.protected_layout();
    auto norm = [](const v1::RectF& r, L::NormRect fallback) {
        if (!(r.width() > 0) || !(r.height() > 0) || !std::isfinite(r.x()) || !std::isfinite(r.y()) ||
            !std::isfinite(r.width()) || !std::isfinite(r.height()))
            return fallback;
        const double x = std::clamp(r.x(), 0.0, 1.0), y = std::clamp(r.y(), 0.0, 1.0);
        return L::NormRect{x, y, std::clamp(r.width(), 0.001, 1.0 - x), std::clamp(r.height(), 0.001, 1.0 - y)};
    };
    for (const auto& z : w.zones()) {
        L::Zone zone;
        zone.id = idOf<rws::ZoneId>(z.id());
        zone.name = z.name().empty() ? "zone-" + std::to_string(out.zones.size() + 1) : z.name().substr(0, 128);
        zone.display = z.display_key().substr(0, 128);  // "" = primary display (resolved by the shell)
        zone.rect = norm(z.rect(), L::NormRect{0, 0, 1, 1});
        zone.floating = z.floating();
        out.zones.push_back(std::move(zone));
    }
    int n = 0;
    for (const auto& t : w.tiles()) {
        L::TilePlacement p;
        p.id = idOf<rws::TileId>(t.id());
        p.endpoint = idOf<rws::EndpointId>(t.endpoint_id());
        p.zoneId = idOf<rws::ZoneId>(t.zone_id());
        p.rectWithinZone = norm(t.rect(), L::NormRect{0, 0, 1, 1});
        p.fit = fitFromProto(t.fit_mode());
        p.zOrder = t.z_order();
        ++n;
        for (const auto& z : out.zones)
            if (!p.zoneId.isNil() && z.id == p.zoneId)
                p.zone = z.name;
        if (p.zone.empty()) {  // a tile without a zone gets an implicit one covering its rectangle
            L::Zone zone;
            zone.name = "tile-" + std::to_string(n);
            zone.rect = p.rectWithinZone;
            zone.id = rws::ZoneId{L::deterministicUuid("zone:" + out.id.toString() + "::" + zone.name)};
            p.zone = zone.name;
            p.zoneId = zone.id;
            p.rectWithinZone = L::NormRect{0, 0, 1, 1};
            out.zones.push_back(std::move(zone));
        }
        if (!p.id.isNil() && !p.endpoint.isNil())
            out.tiles.push_back(std::move(p));
    }
    return out;
}

rws::layout::TopologyProfile profileFromProto(const v1::TopologyProfile& t) {
    namespace L = rws::layout;
    L::TopologyProfile p;
    p.id = idOf<rws::TopologyProfileId>(t.id());
    p.name = t.name().substr(0, 256);
    p.savedFingerprint = t.fingerprint().substr(0, 64);
    for (const auto& d : t.topology().displays()) {
        if (p.displays.size() >= 32)
            break;
        L::ProfileDisplay pd;
        pd.alias = d.key().substr(0, 128);
        pd.saved.connector = pd.saved.name = d.name().substr(0, 128);
        pd.saved.vendor = d.manufacturer().substr(0, 128);
        pd.saved.product = d.model().substr(0, 128);
        pd.saved.serial = d.serial().substr(0, 128);
        pd.saved.scale = d.scale() > 0.2 && d.scale() < 16 ? d.scale() : 1.0;
        pd.saved.logical = {static_cast<double>(d.geometry().x()), static_cast<double>(d.geometry().y()),
                            static_cast<double>(d.geometry().width()), static_cast<double>(d.geometry().height())};
        pd.saved.pixels = {static_cast<std::int32_t>(std::lround(pd.saved.logical.w * pd.saved.scale)),
                           static_cast<std::int32_t>(std::lround(pd.saved.logical.h * pd.saved.scale))};
        pd.saved.primary = d.primary();
        pd.saved.internal = internalPanel(d.name());
        pd.saved.refreshHz = d.refresh_mhz() / 1000.0;
        pd.saved.rotation = d.rotation_degrees() == 90    ? L::Rotation::R90
                            : d.rotation_degrees() == 180 ? L::Rotation::R180
                            : d.rotation_degrees() == 270 ? L::Rotation::R270
                                                          : L::Rotation::R0;
        if (!pd.alias.empty() && !pd.saved.logical.empty())
            p.displays.push_back(std::move(pd));
    }
    for (const auto& z : t.zones()) {
        if (p.zones.size() >= 64 || !(z.rect().width() > 0) || !(z.rect().height() > 0))
            continue;
        L::Zone zone;
        zone.id = idOf<rws::ZoneId>(z.id());
        zone.name = z.name().substr(0, 128);
        zone.display = z.display_key().substr(0, 128);
        zone.rect = {z.rect().x(), z.rect().y(), z.rect().width(), z.rect().height()};
        zone.floating = z.floating();
        p.zones.push_back(std::move(zone));
    }
    return p;
}

void displayToProto(const rws::layout::DisplayInfo& d, const std::string& key, v1::DisplayInfo* out) {
    out->set_key(key);
    out->set_name(d.connector.empty() ? d.name : d.connector);
    out->set_manufacturer(d.vendor);
    out->set_model(d.product);
    out->set_serial(d.serial);
    out->mutable_geometry()->set_x(static_cast<int>(std::lround(d.logical.x)));
    out->mutable_geometry()->set_y(static_cast<int>(std::lround(d.logical.y)));
    out->mutable_geometry()->set_width(static_cast<quint32>(std::max(0.0, std::round(d.logical.w))));
    out->mutable_geometry()->set_height(static_cast<quint32>(std::max(0.0, std::round(d.logical.h))));
    out->set_scale(d.scale);
    out->set_primary(d.primary);
    out->set_refresh_mhz(static_cast<quint32>(std::max(0.0, d.refreshHz * 1000)));
    out->set_rotation_degrees(static_cast<quint32>(d.rotation));
}
QString errorText(const v1::Error& e) {
    const QString m = Q(e.message()).left(300);
    switch (e.code()) {
        case v1::ERROR_CODE_UNSUPPORTED:
            return S("Not supported: ") + m;
        case v1::ERROR_CODE_LOCKED:
            return S("Locked: ") + m;
        case v1::ERROR_CODE_PERMISSION_DENIED:
            return S("Not permitted: ") + m;
        case v1::ERROR_CODE_UNAVAILABLE:
            return S("Unavailable: ") + m;
        case v1::ERROR_CODE_NOT_FOUND:
            return S("Not found: ") + m;
        default:
            return m.isEmpty() ? S("Request failed (code %1)").arg(static_cast<int>(e.code())) : m;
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
            if (s.source)
                s.source->notifyFrameReady();
    });
    m_pollTimer.start();
    // Shell-local commands always available; core commands are appended after connect.
    m_client.setAutoReconnect(true, 200, 3000);
    m_client.start();
    rebuild();
}

CoreBackend::~CoreBackend() {
    // Counts only (never contents): lets headless runs confirm that input reached the worker.
    std::uint64_t workerBytesSent = 0;
    for (const auto& [id, sess] : m_sessions)
        workerBytesSent += sess.metrics().bytes_sent();
    rws::log::info("shell.core", "input_stats",
                   {{"envelopes_sent", std::to_string(m_inputSequence)},
                    {"sessions_bytes_sent_metric", std::to_string(workerBytesSent)}});
    for (auto it = m_pendingEndpoints.begin(); it != m_pendingEndpoints.end(); ++it)
        wipe(it->secret);
    if (auto* reg = FrameSourceRegistry::instance())
        for (auto& [id, s] : m_surfaces)
            reg->remove(surfaceKey(id));
}

// ---------------- transport ----------------

void CoreBackend::request(v1::ClientToCore& msg, Reply reply) {
    const quint64 id = m_nextRequest++;
    msg.set_request_id(id);
    if (reply)
        m_replies.insert(id, std::move(reply));
    if (auto s = m_client.send(msg); !s)
        m_replies.remove(id);
}

void CoreBackend::fire(v1::ClientToCore& msg) {
    if (!m_ready)
        return;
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
    if (const QByteArray token = qgetenv("RWS_SHELL_TOKEN"); !token.isEmpty())
        h->set_token(token.toStdString());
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
            if (sr.error().code() != v1::ERROR_CODE_OK)
                emit notification(S("error"), S("Subscribe failed"), errorText(sr.error()));
        });
    });
}

void CoreBackend::onDisconnected() {
    const bool was = m_ready;
    m_ready = false;
    m_replies.clear();
    for (auto it = m_pendingEndpoints.begin(); it != m_pendingEndpoints.end(); ++it)
        wipe(it->secret);
    m_pendingEndpoints.clear();
    m_identity.clear();
    m_reviewEndpoint.clear();
    setCoreState(was ? S("lost") : S("connecting"));
    if (was)
        emit notification(S("error"), S("Lost connection to rws-core"),
                          S("Tiles show their last frame and are not live. Input is not forwarded. Reconnecting…"));
    m_focusSession.clear();
    m_focusReportsInFlight = 0;
    m_reportedFocus.Clear();
    m_coreFocus.Clear();
    m_topologiesPublished = false;
    setClipboardOffer({});
    scheduleRebuild();
}

void CoreBackend::onMessage(const QByteArray& payload) {
    auto parsed = rws::ipc::parseMessage<v1::CoreToClient>(payload);
    if (!parsed)
        return;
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
    m_topologies.clear();
    m_projectionsById.clear();
    m_windows.clear();
    for (const auto& t : snap.topologies())
        m_topologies[t.id()] = t;
    std::map<std::string, v1::Session> sessions;
    for (const auto& e : snap.endpoints())
        m_epMap[e.id()] = e;
    for (const auto& w : snap.workspaces())
        m_wsMap[w.id()] = w;
    for (const auto& p : snap.projections())
        m_projectionsById[p.id()] = p;
    for (const auto& s : snap.sessions())
        sessions[s.id()] = s;
    // Drop surfaces that no longer exist, then (re)map the announced ones.
    for (auto it = m_surfaces.begin(); it != m_surfaces.end();) {
        bool found = false;
        for (const auto& [sid, s] : sessions)
            for (const auto& su : s.surfaces())
                found = found || su.surface_id() == it->first;
        if (!found) {
            FrameSourceRegistry::instance()->remove(surfaceKey(it->first));
            it = m_surfaces.erase(it);
        } else
            ++it;
    }
    m_sessions = std::move(sessions);
    for (const auto& [sid, s] : m_sessions) {
        for (const auto& su : s.surfaces())
            syncSurface(su, false);
        for (const auto& w : s.windows())
            m_windows[s.id() + ':' + std::to_string(w.window_id())] = w;
    }
    m_activeWorkspace = snap.status().active_workspace_id();
    for (const auto& [id, w] : m_wsMap)
        if (w.active())
            m_activeWorkspace = id;
    applyCoreFocus(snap.status().focus());
    setShielded(snap.status().shield_active() || snap.status().controller_locked());
    scheduleRebuild();
}

void CoreBackend::syncSurface(const v1::SurfaceInfo& info, bool removed) {
    const std::string& id = info.surface_id();
    if (id.empty() || id.size() > 64)
        return;
    auto* reg = FrameSourceRegistry::instance();
    if (removed) {
        if (m_surfaces.erase(id))
            reg->remove(surfaceKey(id));
        return;
    }
    Surface& s = m_surfaces[id];
    const auto& shm = info.shm();
    if (s.source && s.shmName == shm.shm_name() && s.generation == shm.generation())
        return;
    s.shmName = shm.shm_name();
    s.generation = shm.generation();
    std::string err;
    s.source = shm.shm_name().empty() ? nullptr : rws::render::ShmFrameSource::open(shm.shm_name(), &err);
    if (!s.source) {
        rws::log::warn("shell.core", "surface_open_failed",
                       {{"reason", err.empty() ? "no shm name (fd passing is not supported by the shell yet)" : err}});
        reg->remove(surfaceKey(id));
        return;
    }
    // The announcement is advisory; the ring header is the (validated) source of truth for geometry.
    reg->add(surfaceKey(id), s.source);
}

void CoreBackend::onEvent(const v1::StateEvent& ev) {
    using E = v1::StateEvent;
    switch (ev.event_case()) {
        case E::kSnapshot:
            applySnapshot(ev.snapshot());
            break;
        case E::kEndpointChanged:
            if (ev.endpoint_changed().removed())
                m_epMap.erase(ev.endpoint_changed().endpoint().id());
            else
                m_epMap[ev.endpoint_changed().endpoint().id()] = ev.endpoint_changed().endpoint();
            scheduleRebuild();
            break;
        case E::kSessionChanged: {
            const v1::Session& s = ev.session_changed().session();
            if (ev.session_changed().removed()) {
                if (auto it = m_sessions.find(s.id()); it != m_sessions.end()) {
                    for (const auto& su : it->second.surfaces())
                        syncSurface(su, true);
                    m_sessions.erase(it);
                }
                std::erase_if(m_windows, [&](const auto& kv) { return kv.second.session_id() == s.id(); });
                m_identity.erase(s.id());
            } else {
                if (auto it = m_sessions.find(s.id()); it != m_sessions.end())
                    for (const auto& old : it->second.surfaces()) {
                        bool kept = false;
                        for (const auto& su : s.surfaces())
                            kept = kept || su.surface_id() == old.surface_id();
                        if (!kept)
                            syncSurface(old, true);
                    }
                m_sessions[s.id()] = s;
                for (const auto& su : s.surfaces())
                    syncSurface(su, false);
                if (s.state() != v1::SESSION_STATE_IDENTITY_BLOCKED && s.pending_identity_request_id() == 0)
                    m_identity.erase(s.id());
            }
            scheduleRebuild();
            break;
        }
        case E::kWorkspaceChanged: {
            const auto& wc = ev.workspace_changed();
            if (wc.removed())
                m_wsMap.erase(wc.workspace().id());
            else
                m_wsMap[wc.workspace().id()] = wc.workspace();
            if (wc.activated() || wc.workspace().active()) {
                m_activeWorkspace = wc.workspace().id();
                for (auto& [id, w] : m_wsMap)
                    w.set_active(id == m_activeWorkspace);
            }
            scheduleRebuild();
            break;
        }
        case E::kFocusChanged:
            if (!ev.focus_changed().focus().workspace_id().empty() &&
                m_wsMap.count(ev.focus_changed().focus().workspace_id()))
                m_activeWorkspace = ev.focus_changed().focus().workspace_id();
            applyCoreFocus(ev.focus_changed().focus());
            scheduleRebuild();
            break;
        case E::kTopologyChanged:
            if (ev.topology_changed().removed())
                m_topologies.erase(ev.topology_changed().topology().id());
            else
                m_topologies[ev.topology_changed().topology().id()] = ev.topology_changed().topology();
            scheduleRebuild();
            break;
        case E::kShieldChanged:
            setShielded(ev.shield_changed().shield_active() || ev.shield_changed().controller_locked());
            scheduleRebuild();  // acceptsInput follows the shield
            break;
        case E::kProjectionChanged:
            if (ev.projection_changed().removed())
                m_projectionsById.erase(ev.projection_changed().projection().id());
            else
                m_projectionsById[ev.projection_changed().projection().id()] = ev.projection_changed().projection();
            scheduleRebuild();
            break;
        case E::kSurfaceChanged: {
            const auto& sc = ev.surface_changed();
            syncSurface(sc.surface(), sc.removed());
            if (auto it = m_sessions.find(sc.surface().session_id()); it != m_sessions.end()) {
                auto* list = it->second.mutable_surfaces();
                for (int i = list->size() - 1; i >= 0; --i)
                    if (list->Get(i).surface_id() == sc.surface().surface_id())
                        list->DeleteSubrange(i, 1);
                if (!sc.removed())
                    *list->Add() = sc.surface();
            }
            scheduleRebuild();
            break;
        }
        case E::kFrameReady:
            if (auto it = m_surfaces.find(ev.frame_ready().frame().surface_id());
                it != m_surfaces.end() && it->second.source)
                it->second.source->notifyFrameReady();
            break;
        case E::kCursorChanged: {
            const auto& c = ev.cursor_changed().cursor();
            auto it = m_surfaces.find(c.surface_id());
            if (it == m_surfaces.end() || !it->second.source)
                break;
            auto& src = *it->second.source;
            if (c.has_shape())
                src.setCursorShape(c.shape().width(), c.shape().height(), static_cast<int>(c.shape().hotspot_x()),
                                   static_cast<int>(c.shape().hotspot_y()), c.shape().bgra());
            if (c.has_hidden() && c.hidden())
                src.setCursorPosition(c.position().x(), c.position().y(), false);
            else if (c.has_system_default() && c.system_default())
                src.setCursorShape(0, 0, 0, 0, {}), src.setCursorPosition(c.position().x(), c.position().y(), true);
            else if (c.has_position())
                src.setCursorPosition(c.position().x(), c.position().y(), true);
            break;
        }
        case E::kWindowAdded:
            m_windows[ev.window_added().window().session_id() + ':' +
                      std::to_string(ev.window_added().window().window_id())] = ev.window_added().window();
            scheduleRebuild();
            break;
        case E::kWindowChanged:
            m_windows[ev.window_changed().window().session_id() + ':' +
                      std::to_string(ev.window_changed().window().window_id())] = ev.window_changed().window();
            scheduleRebuild();
            break;
        case E::kWindowRemoved:
            m_windows.erase(ev.window_removed().session_id() + ':' + std::to_string(ev.window_removed().window_id()));
            scheduleRebuild();
            break;
        case E::kClipboardOffer:
            m_lastOffer = ev.clipboard_offer();
            break;
        case E::kIdentityDecisionRequested:
            m_identity[ev.identity_decision_requested().session_id()] = ev.identity_decision_requested();
            scheduleRebuild();
            break;
        case E::kCredentialPromptRequested: {
            const auto it = m_epMap.find(ev.credential_prompt_requested().endpoint_id());
            emit notification(S("warn"), S("Authentication required"),
                              (it != m_epMap.end() ? Q(it->second.display_name()) : S("An endpoint")) +
                                  S(" needs a credential. The in-shell credential prompt is not implemented yet; use "
                                    "`rws credential set`."));
            break;
        }
        case E::kNotification: {
            const QString sev = Q(ev.notification().severity()).toLower();
            emit notification(sev == S("error") || sev == S("warn") || sev == S("success")
                                  ? sev
                                  : (sev == S("warning") ? S("warn") : S("info")),
                              Q(ev.notification().text()).left(160), {});
            break;
        }
        case E::kUiCommand: {
            QVariantMap args;
            for (const auto& [k, v] : ev.ui_command().args())
                args.insert(Q(k), Q(v));
            emit uiCommandRequested(Q(ev.ui_command().command_id()), args);
            break;
        }
        default:
            break;
    }
}

const v1::Session* CoreBackend::sessionForEndpoint(const std::string& endpointId) const {
    const v1::Session* best = nullptr;
    for (const auto& [id, s] : m_sessions)
        if (s.endpoint_id() == endpointId && (!best || isLive(s.state())))
            best = &s;
    return best;
}

const v1::Workspace* CoreBackend::activeWorkspace() const {
    if (auto it = m_wsMap.find(m_activeWorkspace); it != m_wsMap.end())
        return &it->second;
    return m_wsMap.empty() ? nullptr : &m_wsMap.begin()->second;
}

QVariantMap CoreBackend::endpointRow(const v1::Endpoint& e) const {
    const v1::Session* s = sessionForEndpoint(e.id());
    const v1::ConnectionProfile* profile = nullptr;
    for (const auto& p : e.profiles())
        if (!profile || p.is_default() || (s && p.id() == s->connection_profile_id()))
            profile = &p;
    const bool connected = coreState() == S("connected");
    QString state = S("Offline"), fresh = S("none"), detail, identityState;
    QString surface;
    if (s) {
        state = stateLabel(s->state());
        for (const auto& su : s->surfaces())
            if (su.projection_id().empty() && su.shm().window_id() == 0 && m_surfaces.count(su.surface_id()) &&
                surface.isEmpty())
                surface = surfaceKey(su.surface_id());
        if (s->state() == v1::SESSION_STATE_IDENTITY_BLOCKED)
            fresh = S("blocked");
        else if (surface.isEmpty())
            fresh = S("none");
        else if (isLive(s->state()))
            fresh = S("live");
        else if (s->state() == v1::SESSION_STATE_OUTPUT_SUPPRESSED)
            fresh = S("suppressed");
        else if (s->state() == v1::SESSION_STATE_RECONNECTING)
            fresh = S("stale");
        else
            fresh = S("cached");
        if (s->last_error().code() != v1::ERROR_CODE_OK)
            detail = errorText(s->last_error());
        if (s->state() == v1::SESSION_STATE_IDENTITY_BLOCKED) {
            identityState = identityChanged(*s) ? S("changed") : S("unverified");
            state = identityState == S("changed") ? S("Identity changed") : S("Identity not trusted");
            detail =
                identityState == S("changed")
                    ? S("The server presented a different identity from the pinned one. Nothing is sent until you "
                        "review it.")
                    : S("First connection: this server's identity has not been confirmed yet. Review it to connect.");
        }
        if (s->reconnect_attempt() > 0 && s->state() == v1::SESSION_STATE_RECONNECTING)
            detail = S("Attempt %1").arg(s->reconnect_attempt()) + (detail.isEmpty() ? QString() : S(" · ") + detail);
        if (s->remote_locked() && isLive(s->state()))
            detail = S("Remote session is locked");
    } else if (e.status().reachability() == v1::REACHABILITY_WAKING)
        state = S("Waking");
    else if (e.status().reachability() == v1::REACHABILITY_OFFLINE && !e.wake_on_lan().mac_address().empty())
        state = S("Sleeping");
    if (!s && e.status().last_error().code() != v1::ERROR_CODE_OK)
        detail = errorText(e.status().last_error());
    if (!connected) {  // core is gone: nothing may look live (§10.3)
        if (fresh == S("live") || fresh == S("suppressed"))
            fresh = S("stale");
        if (state == S("Live")) {
            state = S("Offline");
            detail = S("rws-core is not reachable");
        }
    }
    const bool console = profile && profile->session_mode() != v1::SESSION_MODE_SESSION &&
                         profile->session_mode() != v1::SESSION_MODE_UNKNOWN;
    const QString proto = !profile                                   ? S("?")
                          : profile->protocol() == v1::PROTOCOL_RDP  ? S("RDP")
                          : profile->protocol() == v1::PROTOCOL_VNC  ? S("VNC")
                          : profile->protocol() == v1::PROTOCOL_FAKE ? S("FAKE")
                                                                     : S("RFB");
    const int rtt = s && isLive(s->state()) && s->metrics().round_trip_ms() > 0
                        ? static_cast<int>(s->metrics().round_trip_ms())
                        : -1;
    QVariantList caps;
    if (s && s->has_capabilities()) {
        const auto& c = s->capabilities();
        auto cap = [&](const char* key, const char* label, bool ok) {
            caps.push_back(QVariantMap{{S("key"), S(key)},
                                       {S("label"), S(label)},
                                       {S("supported"), ok},
                                       {S("reason"), ok ? QString() : S("Not supported by this endpoint mode")}});
        };
        cap("video", "Remote display", c.has_video());
        cap("input", "Keyboard and pointer", c.has_input());
        cap("clipboard", "Clipboard", c.has_clipboard());
        cap("audio", "Remote audio", c.has_audio());
        cap("session", "Session persistence", c.has_session());
        cap("projection", "Virtual desktop projection", c.has_virtual_desktops());
        cap("seamless", "Seamless application windows", c.seamless_windows());
    }
    const QString os = e.os_family() == v1::OS_FAMILY_WINDOWS ? S("windows")
                       : e.os_family() == v1::OS_FAMILY_MACOS ? S("macos")
                       : e.os_family() == v1::OS_FAMILY_LINUX ? S("linux")
                                                              : S("other");
    static const QRegularExpression colourRe(S("^#[0-9A-Fa-f]{6}$"));
    const QString colour = colourRe.match(Q(e.colour())).hasMatch() ? Q(e.colour()) : S("#7C89A6");
    QSize size;
    if (s)
        for (const auto& su : s->surfaces())
            if (surfaceKey(su.surface_id()) == surface)
                size = QSize(static_cast<int>(su.shm().width()), static_cast<int>(su.shm().height()));
    return {{S("id"), hexId(e.id())},
            {S("name"), Q(e.display_name()).left(64)},
            {S("alias"), Q(e.alias()).left(32)},
            {S("os"), os},
            {S("protocol"), proto},
            {S("sessionMode"), console ? S("console") : S("session")},
            {S("sessionModeLabel"), console ? S("Console mirror") : S("Session")},
            {S("state"), state},
            {S("stateDetail"), detail},
            {S("freshness"), fresh},
            {S("acceptsInput"), connected && s && isLive(s->state()) && !shielded()},
            {S("trustZone"), zoneName(e.trust_zone(), e.trust_zone_name())},
            {S("protectedZone"), e.trust_zone() == v1::TRUST_ZONE_RESTRICTED},
            {S("slot"), static_cast<int>(std::min<quint32>(e.slot(), 9))},
            {S("colour"), colour},
            {S("latencyMs"), rtt},
            {S("health"), rtt < 0    ? S("unknown")
                          : rtt < 20 ? S("good")
                          : rtt < 60 ? S("degraded")
                                     : S("bad")},
            {S("frameAgeSec"), 0},
            {S("address"), profile && !profile->host().empty()
                               ? Q(profile->host()) + (profile->port() ? S(":%1").arg(profile->port()) : QString())
                               : (e.addresses_size() ? Q(e.addresses(0)) : QString())},
            {S("surfaceId"), surface},
            {S("sessionId"), s ? hexId(s->id()) : QString()},
            {S("canWake"), !e.wake_on_lan().mac_address().empty()},
            {S("relativePointer"), s && s->capabilities().video().relative_pointer()},
            {S("dynamicResolution"), s && s->capabilities().video().dynamic_resolution()},
            {S("identityState"), identityState},
            {S("capabilities"), caps},
            {S("virtualDesktops"), QVariantList{}},
            {S("remoteWidth"), size.width()},
            {S("remoteHeight"), size.height()}};
}

void CoreBackend::scheduleRebuild() {
    if (!m_rebuildTimer.isActive())
        m_rebuildTimer.start();
}

void CoreBackend::rebuild() {
    QVariantList eps;
    std::vector<const v1::Endpoint*> ordered;
    for (const auto& [id, e] : m_epMap)
        ordered.push_back(&e);
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](auto* a, auto* b) { return (a->slot() ? a->slot() : 99u) < (b->slot() ? b->slot() : 99u); });
    for (auto* e : ordered)
        eps.push_back(endpointRow(*e));
    syncEndpoints(eps);
    refreshIdentityPrompt();

    // Saved workspaces and topology profiles, as rws::layout values. Geometry is solved by WorkspaceController.
    {
        std::vector<WorkspaceInfo> infos;
        std::vector<const v1::Workspace*> byslot;
        for (const auto& [id, w] : m_wsMap)
            byslot.push_back(&w);
        std::stable_sort(byslot.begin(), byslot.end(), [](auto* a, auto* b) {
            return (a->slot() ? a->slot() : 99u) < (b->slot() ? b->slot() : 99u);
        });
        for (const v1::Workspace* w : byslot) {
            WorkspaceInfo info;
            info.layout = layoutFromProto(*w);
            bool restricted = false;
            for (const auto& t : w->tiles())
                if (auto it = m_epMap.find(t.endpoint_id()); it != m_epMap.end())
                    restricted = restricted || it->second.trust_zone() == v1::TRUST_ZONE_RESTRICTED;
            info.trustZone = restricted ? S("production") : S("work");
            info.protectedZone = restricted;
            info.bannerText =
                restricted ? S("RESTRICTED ZONE · clipboard and file transfer into this zone require confirmation")
                           : QString();
            info.layoutProtected = w->protected_layout();
            infos.push_back(std::move(info));
        }
        const v1::Workspace* active = activeWorkspace();
        std::string stamp = active ? active->id() : std::string();
        for (const v1::Workspace* w : byslot)
            stamp += w->SerializeAsString();
        if (stamp != m_workspaceStamp) {
            m_workspaceStamp = std::move(stamp);
            setWorkspaces(std::move(infos), active ? hexId(active->id()) : QString());
        }
        std::string tstamp;
        std::vector<rws::layout::TopologyProfile> profiles;
        for (const auto& [id, t] : m_topologies) {
            tstamp += t.SerializeAsString();
            auto p = profileFromProto(t);
            if (!p.id.isNil() && !p.displays.empty())
                profiles.push_back(std::move(p));
        }
        if (tstamp != m_topologyStamp || (m_ready && !m_topologiesPublished)) {
            m_topologyStamp = std::move(tstamp);
            m_topologiesPublished = m_ready;
            setTopologyProfiles(std::move(profiles));
        }
    }

    QVariantList projections;
    for (const auto& [id, p] : m_projectionsById) {
        const auto it = m_epMap.find(p.endpoint_id());
        projections.push_back(
            QVariantMap{{S("id"), hexId(id)},
                        {S("endpointId"), hexId(p.endpoint_id())},
                        {S("endpointName"), it != m_epMap.end() ? Q(it->second.display_name()) : QString()},
                        {S("name"), Q(p.alias())},
                        {S("mode"), S("mode %1").arg(static_cast<int>(p.negotiated_mode()))},
                        {S("state"), S("state %1").arg(static_cast<int>(p.state()))}});
    }
    m_projections.sync(projections);

    QVariantList wins;
    for (const auto& [key, w] : m_windows) {
        const auto sit = m_sessions.find(w.session_id());
        if (sit == m_sessions.end() ||
            (w.state_flags() != 0 &&
             !(w.state_flags() & (v1::WINDOW_STATE_FLAG_VISIBLE | v1::WINDOW_STATE_FLAG_MINIMIZED))) ||
            (w.state_flags() & v1::WINDOW_STATE_FLAG_POPUP))
            continue;
        if (w.rect().width() < 8 || w.rect().height() < 8 || w.rect().width() > 16384 || w.rect().height() > 16384)
            continue;
        // Pixels come from the window's own surface when the backend provides one, else from a crop of the session
        // surface.
        QString surface =
            !w.surface_id().empty() && m_surfaces.count(w.surface_id()) ? surfaceKey(w.surface_id()) : QString();
        const bool dedicated = !surface.isEmpty();
        if (surface.isEmpty())
            for (const auto& su : sit->second.surfaces())
                if (surface.isEmpty() && su.shm().window_id() == 0 && m_surfaces.count(su.surface_id()))
                    surface = surfaceKey(su.surface_id());
        const QString id = hexId(w.session_id()) + QLatin1Char(':') + QString::number(w.window_id());
        const int rw = static_cast<int>(w.rect().width()), rh = static_cast<int>(w.rect().height());
        wins.push_back(QVariantMap{
            {S("id"), id},
            {S("endpointId"), hexId(sit->second.endpoint_id())},
            {S("sessionId"), hexId(w.session_id())},
            {S("windowId"), static_cast<qulonglong>(w.window_id())},
            {S("title"), Q(w.title()).left(200)},
            {S("app"), Q(w.app_id()).left(80)},
            {S("state"), (w.state_flags() & v1::WINDOW_STATE_FLAG_MINIMIZED) ? S("minimised") : S("normal")},
            {S("pixelSource"), dedicated ? S("surface") : S("crop")},
            {S("surfaceId"), surface},
            {S("sx"), dedicated ? 0 : w.rect().x()},
            {S("sy"), dedicated ? 0 : w.rect().y()},
            {S("sw"), rw},
            {S("sh"), rh},
            {S("rx"), w.rect().x()},
            {S("ry"), w.rect().y()},
            {S("rw"), rw},
            {S("rh"), rh}});
    }
    m_remoteWindows.sync(wins);

    setAudio({{S("followFocus"), true},
              {S("pinnedEndpointId"), QString()},
              {S("mutedAll"), false},
              {S("sourceEndpointId"), QString()},
              {S("sourceName"), QString()}});
}

// Changed = core says the fingerprint differs from a pin. Accept every shape core has published: the decision
// event flag, a pinned fingerprint that differs, or the session's IDENTITY_MISMATCH error.
bool CoreBackend::identityChanged(const v1::Session& s) const {
    if (auto it = m_identity.find(s.id()); it != m_identity.end()) {
        const auto& r = it->second;
        if (r.observed().changed_from_pinned())
            return true;
        if (!r.pinned_fingerprint_sha256().empty() &&
            r.pinned_fingerprint_sha256() != r.observed().identity().fingerprint_sha256())
            return true;
        return false;
    }
    return s.last_error().code() == v1::ERROR_CODE_IDENTITY_MISMATCH;
}

void CoreBackend::refreshIdentityPrompt() {
    if (m_reviewEndpoint.empty()) {
        setIdentityPrompt({});
        return;
    }
    const v1::Session* s = sessionForEndpoint(m_reviewEndpoint);
    const auto eit = m_epMap.find(m_reviewEndpoint);
    if (!s || eit == m_epMap.end()) {
        m_reviewEndpoint.clear();
        setIdentityPrompt({});
        return;
    }
    const auto req = m_identity.find(s->id());
    const bool pending = s->state() == v1::SESSION_STATE_IDENTITY_BLOCKED &&
                         (req != m_identity.end() || (s->pending_identity_request_id() != 0 && s->has_peer_identity()));
    if (!pending) {
        if (!m_reviewAwaitingCore)
            m_reviewEndpoint.clear();  // decided elsewhere or no longer blocked
        setIdentityPrompt({});
        return;
    }
    m_reviewAwaitingCore = false;
    const v1::PeerIdentity& id = req != m_identity.end() ? req->second.observed().identity() : s->peer_identity();
    const QVariantMap row = endpoint(hexId(m_reviewEndpoint));
    setIdentityPrompt(
        {{S("active"), true},
         {S("sessionId"), hexId(s->id())},
         {S("endpointId"), hexId(m_reviewEndpoint)},
         {S("endpointName"), Q(eit->second.display_name()).left(64)},
         {S("address"), row.value(S("address"))},
         {S("protocol"), row.value(S("protocol"))},
         {S("fingerprint"), Q(id.fingerprint_sha256()).left(128)},
         {S("pinnedFingerprint"), req != m_identity.end() ? Q(req->second.pinned_fingerprint_sha256()).left(128)
                                                          : Q(eit->second.last_fingerprint_sha256()).left(128)},
         {S("subject"), Q(id.subject()).left(200)},
         {S("changed"), identityChanged(*s)}});
}

void CoreBackend::reviewIdentity(const QString& endpointId) {
    const std::string ep = bytesId(endpointId);
    const v1::Session* s = sessionForEndpoint(ep);
    if (!m_ready || !m_epMap.count(ep))
        return;
    m_reviewEndpoint = ep;
    const bool pending =
        s && s->state() == v1::SESSION_STATE_IDENTITY_BLOCKED &&
        (m_identity.count(s->id()) || (s->pending_identity_request_id() != 0 && s->has_peer_identity()));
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
    if (sit == m_sessions.end())
        return;
    const auto it = m_identity.find(sid);
    const quint64 requestId =
        it != m_identity.end() ? it->second.observed().request_id() : sit->second.pending_identity_request_id();
    const std::string fingerprint = it != m_identity.end() ? it->second.observed().identity().fingerprint_sha256()
                                                           : sit->second.peer_identity().fingerprint_sha256();
    if (fingerprint.empty())
        return;
    v1::ClientToCore msg;
    auto* d = msg.mutable_certificate_decision();
    d->set_session_id(sid);
    d->mutable_decision()->set_request_id(requestId);
    d->mutable_decision()->set_accept(accept);
    d->mutable_decision()->set_pin(accept && pin);
    d->mutable_decision()->set_fingerprint_sha256(fingerprint);  // the decision is bound to exactly what was shown
    const QString name = endpoint(hexId(sit->second.endpoint_id())).value(S("name")).toString();
    request(msg, [this, accept, name](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("error"), S("Identity decision failed"), errorText(r.error()));
        else
            emit notification(accept ? S("success") : S("info"),
                              accept ? S("Identity trusted") : S("Identity rejected"), name);
    });
    if (it != m_identity.end())
        m_identity.erase(it);
    m_reviewEndpoint.clear();
    m_reviewAwaitingCore = false;
    setIdentityPrompt({});
}

// ---------------- reports ----------------

// Core's focus. Events that arrive while one of our own ReportFocus calls is still unanswered are echoes of what
// the shell asked for; only a focus that differs after the last answer is an external change (CLI, another client).
void CoreBackend::applyCoreFocus(const v1::FocusState& f) {
    m_focusSession = f.session_id();
    m_coreFocus = f;
    if (m_focusReportsInFlight > 0)
        return;
    if (f.session_id() == m_reportedFocus.session_id() && f.window_id() == m_reportedFocus.window_id())
        return;
    m_reportedFocus = f;
    emit focusChangedExternally(hexId(f.session_id()), hexId(f.tile_id()), f.window_id());
}

void CoreBackend::reportFocus(const FocusReport& focus) {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    auto* f = msg.mutable_report_focus()->mutable_focus();
    f->set_workspace_id(bytesId(focus.workspaceId));
    if (focus.tilePersisted)
        f->set_tile_id(bytesId(focus.tileId));
    f->set_session_id(bytesId(focus.sessionId));
    f->set_window_id(focus.windowId);
    f->set_leader_active(focus.leaderActive);
    f->set_input_captured(focus.inputCaptured);
    m_reportedFocus = *f;
    ++m_focusReportsInFlight;
    request(msg, [this](const v1::Response&) {
        if (m_focusReportsInFlight > 0)
            --m_focusReportsInFlight;
        if (m_focusReportsInFlight == 0 && (m_coreFocus.session_id() != m_reportedFocus.session_id())) {
            // Core decided otherwise (e.g. the session is not focusable): follow it.
            m_reportedFocus = m_coreFocus;
            emit focusChangedExternally(hexId(m_coreFocus.session_id()), hexId(m_coreFocus.tile_id()),
                                        m_coreFocus.window_id());
        }
    });
}

void CoreBackend::reportTileGeometry(const TileReport& tile) {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    auto* g = msg.mutable_report_tile_geometry();
    // Tiles core has not stored (automatic layout, local variants) are addressed by endpoint id.
    g->set_tile_id(tile.tilePersisted ? bytesId(tile.tileId) : bytesId(tile.endpointId));
    g->mutable_pixel_size()->set_width(static_cast<quint32>(std::clamp(tile.pixelSize.width(), 0, 32768)));
    g->mutable_pixel_size()->set_height(static_cast<quint32>(std::clamp(tile.pixelSize.height(), 0, 32768)));
    switch (tile.tier) {
        case rws::layout::VisibilityTier::Focused:
            g->set_visibility(v1::VISIBILITY_TIER_FOCUSED);
            break;
        case rws::layout::VisibilityTier::Visible:
            g->set_visibility(v1::VISIBILITY_TIER_VISIBLE);
            break;
        case rws::layout::VisibilityTier::Thumbnail:
            g->set_visibility(v1::VISIBILITY_TIER_THUMBNAIL);
            break;
        case rws::layout::VisibilityTier::HiddenPersistent:
            g->set_visibility(v1::VISIBILITY_TIER_HIDDEN_PERSISTENT);
            break;
    }
    g->set_scale(tile.scale);
    fire(msg);
}

void CoreBackend::reportTopology(const rws::layout::Topology& topology) {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    auto* topo = msg.mutable_report_display_topology()->mutable_topology();
    for (const auto& d : topology.displays)
        displayToProto(d, d.identity() + "/" + d.connector, topo->add_displays());
    fire(msg);
}

void CoreBackend::reportLockState(bool locked) {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    msg.mutable_report_lock_state()->set_controller_locked(locked);
    fire(msg);
}

bool CoreBackend::requestRemoteResize(const rws::SessionId& session, const QSize& pixels) {
    // rws-core has no shell-facing resolution request yet; this command id is what the shell will use.
    const std::string sid = session.value.toBytes();
    const auto it = m_sessions.find(sid);
    if (it == m_sessions.end())
        return false;
    return coreCommand("session.display.resize",
                       {{"endpoint", hexId(it->second.endpoint_id()).toStdString()},
                        {"width", std::to_string(pixels.width())},
                        {"height", std::to_string(pixels.height())}},
                       S("Remote resize"));
}

// ---------------- persistence ----------------

void CoreBackend::saveWorkspace(const rws::layout::WorkspaceLayout& layout, bool activate) {
    if (!m_ready) {
        emit notification(S("error"), S("rws-core is not connected"), S("The layout was not saved"));
        return;
    }
    v1::ClientToCore msg;
    v1::Workspace* w = msg.mutable_upsert_workspace()->mutable_workspace();
    const std::string id = layout.id.value.toBytes();
    const auto existing = m_wsMap.find(id);
    if (existing != m_wsMap.end())
        *w = existing->second;  // keep the policy fields the shell does not edit
    w->set_id(id);
    w->set_name(layout.name.empty() ? "Workspace" : layout.name);
    if (layout.directSlot)
        w->set_slot(static_cast<quint32>(*layout.directSlot));
    else if (existing == m_wsMap.end()) {
        quint32 slot = 1;
        for (bool taken = true; taken && slot <= 9;) {
            taken = false;
            for (const auto& [k, o] : m_wsMap)
                taken = taken || o.slot() == slot;
            if (taken)
                ++slot;
        }
        if (slot <= 9)
            w->set_slot(slot);
    }
    if (layout.preferredTopology && m_topologies.count(layout.preferredTopology->value.toBytes()))
        w->set_topology_profile_id(layout.preferredTopology->value.toBytes());
    w->clear_zones();
    for (const auto& z : layout.zones) {
        auto* pz = w->add_zones();
        pz->set_id(z.id.value.toBytes());
        pz->set_name(z.name);
        pz->set_display_key(z.display);
        pz->mutable_rect()->set_x(z.rect.x);
        pz->mutable_rect()->set_y(z.rect.y);
        pz->mutable_rect()->set_width(z.rect.w);
        pz->mutable_rect()->set_height(z.rect.h);
        pz->set_floating(z.floating);
    }
    google::protobuf::RepeatedPtrField<v1::Tile> old;
    old.Swap(w->mutable_tiles());
    for (const auto& t : layout.tiles) {
        v1::Tile* pt = w->add_tiles();
        for (const auto& o : old)
            if (o.id() == t.id.value.toBytes())
                *pt = o;  // audio pin, label, eligibility survive a geometry edit
        pt->set_id(t.id.value.toBytes());
        pt->set_endpoint_id(t.endpoint.value.toBytes());
        pt->set_zone_id(t.zoneId.value.toBytes());
        pt->mutable_rect()->set_x(t.rectWithinZone.x);
        pt->mutable_rect()->set_y(t.rectWithinZone.y);
        pt->mutable_rect()->set_width(t.rectWithinZone.w);
        pt->mutable_rect()->set_height(t.rectWithinZone.h);
        pt->set_z_order(t.zOrder);
        pt->set_fit_mode(fitToProto(t.fit));
        if (pt->session_id().empty() && !pt->input_eligible())
            pt->set_input_eligible(true);
        pt->clear_session_id();
        pt->clear_visibility();
    }
    w->clear_active();
    const std::string name = w->name();
    const quint32 slot = w->slot();
    request(msg, [this, activate, name, slot](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) {
            emit notification(S("error"), S("Layout was not saved"), errorText(r.error()));
            return;
        }
        if (activate)
            coreCommand("workspace.activate",
                        slot ? std::map<std::string, std::string>{{"slot", std::to_string(slot)}}
                             : std::map<std::string, std::string>{{"name", name}},
                        S("Activate workspace"));
    });
}

void CoreBackend::saveTopologyProfile(const rws::layout::TopologyProfile& profile) {
    if (!m_ready)
        return;  // re-sent by the shell once topologyProfilesChanged() follows the snapshot
    v1::ClientToCore msg;
    v1::TopologyProfile* t = msg.mutable_upsert_topology()->mutable_topology();
    t->set_id(profile.id.value.toBytes());
    t->set_name(profile.name.empty() ? "Displays" : profile.name);
    t->set_fingerprint(profile.savedFingerprint);
    for (const auto& d : profile.displays)
        displayToProto(d.saved, d.alias, t->mutable_topology()->add_displays());
    for (const auto& z : profile.zones) {
        auto* pz = t->add_zones();
        // Zone ids are global in core's store: scope the profile's zones to the profile.
        pz->set_id(
            rws::layout::deterministicUuid("topology-zone:" + profile.id.toString() + ":" + z.display + ":" + z.name)
                .toBytes());
        pz->set_name(z.name);
        pz->set_display_key(z.display);
        pz->mutable_rect()->set_x(z.rect.x);
        pz->mutable_rect()->set_y(z.rect.y);
        pz->mutable_rect()->set_width(z.rect.w);
        pz->mutable_rect()->set_height(z.rect.h);
        pz->set_floating(z.floating);
    }
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("warn"), S("Display profile was not saved"), errorText(r.error()));
    });
}

bool CoreBackend::setWorkspaceProtected(const QString& workspaceId, bool protect) {
    const auto it = m_wsMap.find(bytesId(workspaceId));
    if (!m_ready || it == m_wsMap.end())
        return false;
    v1::ClientToCore msg;
    v1::Workspace* w = msg.mutable_upsert_workspace()->mutable_workspace();
    *w = it->second;
    w->set_protected_layout(protect);
    w->clear_active();
    const QString name = Q(w->name());
    request(msg, [this, protect, name](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("error"), S("Workspace lock"), errorText(r.error()));
        else
            emit notification(S("info"), protect ? S("Workspace locked") : S("Workspace unlocked"), name);
    });
    return true;
}

// ---------------- commands ----------------

bool CoreBackend::coreCommand(const std::string& id, const std::map<std::string, std::string>& args,
                              const QString& what, Reply extra) {
    if (!m_ready) {
        emit notification(S("error"), S("rws-core is not connected"), what + S(" was not sent"));
        return false;
    }
    v1::ClientToCore msg;
    auto* c = msg.mutable_invoke_command();
    c->set_command_id(id);
    for (const auto& [k, v] : args)
        (*c->mutable_args())[k] = v;
    request(msg, [this, what, extra](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(r.error().code() == v1::ERROR_CODE_UNSUPPORTED ? S("warn") : S("error"), what,
                              errorText(r.error()));
        else if (r.has_invoke_command() && !r.invoke_command().accepted())
            emit notification(S("warn"), what, S("rws-core did not accept the command"));
        if (extra)
            extra(r);
    });
    return true;
}

bool CoreBackend::invokeCommand(const QString& id, const QVariantMap& args) {
    auto endpointArg = [&]() -> std::map<std::string, std::string> {
        const QString ep = args.value(S("endpointId")).toString();
        return ep.isEmpty() ? std::map<std::string, std::string>{}
                            : std::map<std::string, std::string>{{"endpoint", ep.toStdString()}};
    };
    if (id == S("workspace.activate")) {
        std::map<std::string, std::string> a;
        if (args.contains(S("slot")))
            a["slot"] = std::to_string(args.value(S("slot")).toInt());
        else {
            const auto it = m_wsMap.find(bytesId(args.value(S("id")).toString()));
            if (it == m_wsMap.end())
                return false;
            if (it->second.slot() > 0)
                a["slot"] = std::to_string(it->second.slot());
            else
                a["name"] = it->second.name();
        }
        return coreCommand("workspace.activate", a, S("Activate workspace"));
    }
    if (id == S("session.wake"))
        return coreCommand("session.wake", endpointArg(), S("Wake"));
    if (id == S("session.connect"))
        return coreCommand("session.connect", endpointArg(), S("Connect"));
    if (id == S("session.reconnect"))
        return coreCommand("session.reconnect", endpointArg(), S("Reconnect"));
    if (id == S("session.disconnect"))
        return coreCommand("session.disconnect", endpointArg(), S("Disconnect"));
    if (id == S("session.output.toggle"))
        return coreCommand("session.output.toggle", endpointArg(), S("Output"));
    if (id == S("audio.follow_focus") || id == S("audio.pin.toggle") || id == S("audio.mute_all") ||
        id == S("clipboard.history") || id == S("clipboard.clear") || id == S("projection.inspect"))
        return coreCommand(id.toStdString(), {}, id);
    if (id == S("security.shield"))
        return coreCommand("security.shield",
                           {{"enabled", args.value(S("enabled"), !shielded()).toBool() ? "true" : "false"}},
                           S("Shield"));
    if (id == S("clipboard.paste") || id == S("clipboard.offer.accept")) {
        const bool confirm = id == S("clipboard.offer.accept");
        if (confirm && !clipboardOffer().value(S("active")).toBool())
            return false;
        const QVariantMap target = endpoint(args.value(S("endpointId")).toString());
        if (confirm)
            setClipboardOffer({});
        return coreCommand(
            "clipboard.paste",
            confirm ? std::map<std::string, std::string>{{"confirm", "true"}} : std::map<std::string, std::string>{},
            S("Paste"), [this, target, confirm](const v1::Response& r) {
                if (r.error().code() != v1::ERROR_CODE_OK || !r.has_invoke_command())
                    return;
                const auto& res = r.invoke_command().result();
                const auto st = res.find("status");
                const QString status = st == res.end() ? QString() : Q(st->second);
                if (!confirm && status.contains(S("confirm"), Qt::CaseInsensitive)) {
                    const auto oz = res.find("origin_zone"), tz = res.find("target_zone");
                    const auto oe = m_epMap.find(m_lastOffer.origin_endpoint_id());
                    setClipboardOffer(
                        {{S("active"), true},
                         {S("id"), hexId(m_lastOffer.offer_id())},
                         {S("originName"), oe != m_epMap.end() ? Q(oe->second.display_name()) : S("This controller")},
                         {S("originZone"), oz == res.end() ? QString() : Q(oz->second)},
                         {S("targetName"), target.value(S("name"))},
                         {S("targetZone"), tz == res.end() ? QString() : Q(tz->second)},
                         {S("kind"), S("Text")},
                         {S("sizeLabel"), m_lastOffer.total_size_bytes()
                                              ? S("%1 bytes").arg(m_lastOffer.total_size_bytes())
                                              : S("size unknown")}});
                } else if (!status.isEmpty() && !status.contains(S("deliver"), Qt::CaseInsensitive)) {
                    emit notification(S("warn"), S("Clipboard not pasted"), status);
                }
            });
    }
    if (id == S("clipboard.offer.reject")) {
        setClipboardOffer({});
        emit notification(S("info"), S("Clipboard transfer blocked"), {});
        return true;
    }
    if (id == S("dev.fakeEndpoint")) {
        // Development helper (scripts only, not in the palette): simulated endpoint + one-tile workspace + connect.
        if (!m_ready)
            return false;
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
            if (r.error().code() != v1::ERROR_CODE_OK || !r.has_upsert_endpoint()) {
                emit notification(S("error"), S("dev.fakeEndpoint"), errorText(r.error()));
                return;
            }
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
                if (wr.error().code() != v1::ERROR_CODE_OK) {
                    emit notification(S("error"), S("dev.fakeEndpoint workspace"), errorText(wr.error()));
                    return;
                }
                coreCommand("workspace.activate", {{"slot", "1"}}, S("Activate workspace"));
                coreCommand("session.connect", {{"endpoint", hexId(epId).toStdString()}}, S("Connect"));
            });
        });
        return true;
    }
    return coreCommand(id.toStdString(), {}, id);  // unknown ids are answered honestly by core (NotFound/Unsupported)
}

// ---------------- input ----------------

std::string CoreBackend::resolveWindow(const QString& windowId, quint64* number) const {
    const int colon = static_cast<int>(windowId.lastIndexOf(QLatin1Char(':')));
    if (colon < 0)
        return {};
    const std::string sid = bytesId(windowId.left(colon));
    if (number)
        *number = windowId.mid(colon + 1).toULongLong();
    return m_sessions.count(sid) ? sid : std::string();
}

// The events below were already routed by rws::input::InputRouter (target, pressed-state tracking, modifier
// profile); this is only the wire encoding (design §23.3).
void CoreBackend::sendKey(const rws::SessionId& session, const rws::input::KeyEvent& ev, quint64 windowId) {
    const std::string sid = session.value.toBytes();
    if (!m_sessions.count(sid) || shielded())
        return;
    if (ev.usage == rws::input::kNoUsage && ev.unicode == 0)
        return;  // no identity at all: do not guess a key
    v1::ClientToCore msg;
    auto* k = msg.mutable_input()->mutable_keyboard();
    k->set_session_id(sid);
    k->set_sequence(++m_inputSequence);
    k->set_monotonic_time_ns(ev.timeNs);
    k->set_physical_usage(ev.usage);
    k->set_platform_scancode(ev.platformScancode);
    if (ev.unicode >= 0x20 && ev.unicode != 0x7f && ev.unicode <= 0x10FFFF)
        k->set_unicode_scalar(ev.unicode);
    k->set_pressed(ev.pressed);
    k->set_repeat(ev.repeat);
    k->set_active_modifiers(ev.modifiers);  // rws::input::Mod bits equal ModifierMask bits
    k->set_preference(ev.usage == rws::input::kNoUsage ? v1::INPUT_ENCODING_PREFERENCE_UNICODE
                                                       : v1::INPUT_ENCODING_PREFERENCE_PHYSICAL);
    k->set_window_id(windowId);
    fire(msg);
}

void CoreBackend::sendPointer(const rws::SessionId& session, const rws::input::PointerEvent& ev, quint32 buttons,
                              quint64 windowId, const QString& surfaceId) {
    using rws::input::PointerButton;
    const std::string sid = session.value.toBytes();
    if (!m_sessions.count(sid) || shielded())
        return;
    v1::ClientToCore msg;
    auto* p = msg.mutable_input()->mutable_pointer();
    p->set_session_id(sid);
    p->set_sequence(++m_inputSequence);
    p->set_monotonic_time_ns(ev.timeNs);
    if (ev.dx != 0 || ev.dy != 0) {
        p->set_relative(true);
        p->set_dx(std::clamp(ev.dx, -32768, 32767));
        p->set_dy(std::clamp(ev.dy, -32768, 32767));
    } else {
        p->set_x(std::clamp(ev.x, 0, 65535));
        p->set_y(std::clamp(ev.y, 0, 65535));
    }
    quint32 mask = 0;
    if (buttons & rws::input::buttonBit(PointerButton::Left))
        mask |= v1::POINTER_BUTTON_MASK_LEFT;
    if (buttons & rws::input::buttonBit(PointerButton::Right))
        mask |= v1::POINTER_BUTTON_MASK_RIGHT;
    if (buttons & rws::input::buttonBit(PointerButton::Middle))
        mask |= v1::POINTER_BUTTON_MASK_MIDDLE;
    if (buttons & rws::input::buttonBit(PointerButton::Back))
        mask |= v1::POINTER_BUTTON_MASK_BACK;
    if (buttons & rws::input::buttonBit(PointerButton::Forward))
        mask |= v1::POINTER_BUTTON_MASK_FORWARD;
    p->set_buttons(mask);
    if (ev.kind == rws::input::PointerEvent::Kind::Wheel) {
        p->set_wheel_delta_x(std::clamp(ev.wheelX, -12000, 12000));
        p->set_wheel_delta_y(std::clamp(ev.wheelY, -12000, 12000));
    }
    p->set_window_id(windowId);
    if (!surfaceId.isEmpty() && surfaceId.startsWith(S("surface:")))
        p->set_surface_id(bytesId(surfaceId.mid(8)));
    fire(msg);
}

void CoreBackend::releaseAllInput(const rws::SessionId& session) {
    const std::string sid = session.value.toBytes();
    if (!m_sessions.count(sid))
        return;
    v1::ClientToCore msg;
    msg.mutable_input()->mutable_release_all()->set_session_id(sid);
    fire(msg);
}

// ---------------- endpoints and credentials ----------------

QString CoreBackend::addEndpoint(const QVariantMap& spec) {
    const QString name = spec.value(S("name")).toString().trimmed().left(64),
                  host = spec.value(S("host")).toString().trimmed();
    const QString proto = spec.value(S("protocol")).toString(), mac = spec.value(S("wolMac")).toString().trimmed();
    const int port = spec.value(S("port")).toInt();
    static const QRegularExpression hostRe(S("^[A-Za-z0-9_.:\\-\\[\\]]{1,253}$")),
        macRe(S("^([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}$"));
    QString problem;
    if (!m_ready)
        problem = S("rws-core is not connected");
    else if (name.isEmpty())
        problem = S("Name is required");
    else if (!hostRe.match(host).hasMatch())
        problem = S("Host must be a DNS name or IP address");
    else if (proto != S("RDP") && proto != S("VNC"))
        problem = S("Protocol must be RDP or VNC");
    else if (port < 1 || port > 65535)
        problem = S("Port must be 1–65535");
    else if (!mac.isEmpty() && !macRe.match(mac).hasMatch())
        problem = S("Wake-on-LAN MAC must look like 00:11:22:33:44:55");
    if (!problem.isEmpty()) {
        emit notification(S("error"), S("Cannot add endpoint"), problem);
        return {};
    }
    const QString zone = spec.value(S("trustZone")).toString();
    PendingEndpoint pending;
    pending.vnc = proto == S("VNC");
    pending.username = spec.value(S("username")).toString().left(128).toStdString();
    v1::Endpoint& e = pending.endpoint;
    e.set_display_name(name.toStdString());
    e.set_alias(name.toLower().remove(QRegularExpression(S("[^a-z0-9_-]"))).left(32).toStdString());
    e.set_trust_zone(zone == S("production") ? v1::TRUST_ZONE_RESTRICTED
                     : zone == S("personal") ? v1::TRUST_ZONE_PERSONAL
                                             : v1::TRUST_ZONE_WORK);
    e.add_addresses(host.toStdString());
    if (!mac.isEmpty())
        e.mutable_wake_on_lan()->set_mac_address(
            mac.toLower().replace(QLatin1Char('-'), QLatin1Char(':')).toStdString());
    auto* p = e.add_profiles();
    p->set_name("default");
    p->set_protocol(pending.vnc ? v1::PROTOCOL_VNC : v1::PROTOCOL_RDP);
    p->set_host(host.toStdString());
    p->set_port(static_cast<quint32>(port));
    p->set_session_mode(spec.value(S("sessionMode")).toString() == S("console") ? v1::SESSION_MODE_CONSOLE_MIRROR
                                                                                : v1::SESSION_MODE_SESSION);
    p->set_username(pending.username);
    p->set_is_default(true);
    const QString requestId = S("add-%1").arg(m_nextRequest);
    m_pendingEndpoints.insert(requestId, std::move(pending));
    v1::ClientToCore msg;
    *msg.mutable_upsert_endpoint()->mutable_endpoint() = m_pendingEndpoints[requestId].endpoint;
    request(msg, [this, requestId, name](const v1::Response& r) {
        auto it = m_pendingEndpoints.find(requestId);
        if (it == m_pendingEndpoints.end())
            return;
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
    if (it == m_pendingEndpoints.end())
        return;
    it->secret = secret.toStdString();
    it->haveSecret = true;
    finishEndpointCredential(requestId);
}

void CoreBackend::finishEndpointCredential(const QString& requestId) {
    auto it = m_pendingEndpoints.find(requestId);
    if (it == m_pendingEndpoints.end() || !it->haveSecret || it->endpointId.empty())
        return;
    if (it->secret.empty()) {
        m_pendingEndpoints.erase(it);
        return;
    }  // no password given: core will prompt on connect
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
        if (e->profiles_size() > 0)
            e->mutable_profiles(0)->set_credential_id(r.set_credential().credential().id());
        request(link, [this](const v1::Response& lr) {
            if (lr.error().code() != v1::ERROR_CODE_OK)
                emit notification(S("warn"), S("Credential stored but not linked"), errorText(lr.error()));
        });
    });
    // The serialized request held a copy of the secret; scrub ours.
    wipe(*sc->mutable_secret()->mutable_secret());
}

// ---------------- seamless windows ----------------

void CoreBackend::windowCommand(const QString& windowId, const QString& action, const QRect& rect) {
    quint64 wid = 0;
    const std::string sid = resolveWindow(windowId, &wid);
    if (sid.empty() || !m_ready)
        return;
    static const QHash<QString, v1::WindowAction> actions{
        {S("focus"), v1::WINDOW_ACTION_FOCUS},       {S("close"), v1::WINDOW_ACTION_CLOSE},
        {S("minimise"), v1::WINDOW_ACTION_MINIMIZE}, {S("maximise"), v1::WINDOW_ACTION_MAXIMIZE},
        {S("restore"), v1::WINDOW_ACTION_RESTORE},   {S("move"), v1::WINDOW_ACTION_MOVE},
        {S("resize"), v1::WINDOW_ACTION_RESIZE},     {S("moveResize"), v1::WINDOW_ACTION_MOVE_RESIZE}};
    const auto it = actions.find(action);
    if (it == actions.end())
        return;
    v1::ClientToCore msg;
    auto* c = msg.mutable_window_command()->mutable_command();
    c->set_session_id(sid);
    c->set_window_id(wid);
    c->set_action(*it);
    if (*it == v1::WINDOW_ACTION_MOVE || *it == v1::WINDOW_ACTION_RESIZE || *it == v1::WINDOW_ACTION_MOVE_RESIZE) {
        c->mutable_rect()->set_x(std::clamp(rect.x(), -16384, 16384));
        c->mutable_rect()->set_y(std::clamp(rect.y(), -16384, 16384));
        c->mutable_rect()->set_width(static_cast<quint32>(std::clamp(rect.width(), 1, 16384)));
        c->mutable_rect()->set_height(static_cast<quint32>(std::clamp(rect.height(), 1, 16384)));
    }
    if (*it == v1::WINDOW_ACTION_FOCUS) {
        fire(msg);
        return;
    }  // focus follows every activation: keep it quiet
    request(msg, [this, action](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("warn"), S("Remote window: ") + action, errorText(r.error()));
    });
}
