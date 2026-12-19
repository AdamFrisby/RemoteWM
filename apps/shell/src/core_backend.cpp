#include "core_backend.h"

#include <QBuffer>
#include <QClipboard>
#include <QDateTime>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>

#include "remotewm/base/ids.h"
#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"
#include "remotewm/input/keymap.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/framing.h"
#include "remotewm/ipc/paths.h"
#include "remotewm/render/frame_source_registry.h"

namespace v1 = remotewm::v1;
using remotewm::render::FrameSourceRegistry;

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
    if (auto u = remotewm::Uuid::fromBytes(bytes))
        return Q(u->toString());
    return QString::fromLatin1(QByteArray::fromStdString(bytes).toHex());
}
std::string bytesId(const QString& text) {
    if (auto u = remotewm::Uuid::parse(text.toStdString()))
        return u->toBytes();
    return QByteArray::fromHex(text.toLatin1()).toStdString();
}
QString hostView(const v1::Endpoint& e) {
    if (e.profiles_size() == 0)
        for (const auto& tag : e.tags())
            if (tag.starts_with("remotewm:view="))
                return Q(tag.substr(14));
    return {};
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
// Zone names as remotewm::clipboard prints them -> the shell's zone vocabulary (Theme.zoneLabel).
QString zoneFromText(const std::string& z) {
    if (z == "production" || z == "restricted")
        return S("production");
    if (z == "personal" || z == "work")
        return Q(z);
    return z.empty() ? S("work") : Q(z).left(32);
}
remotewm::layout::FitMode fitFromProto(v1::FitMode f) {
    switch (f) {
        case v1::FIT_MODE_COVER:
            return remotewm::layout::FitMode::Cover;
        case v1::FIT_MODE_STRETCH:
            return remotewm::layout::FitMode::Stretch;
        case v1::FIT_MODE_ONE_TO_ONE:
            return remotewm::layout::FitMode::OneToOne;
        default:
            return remotewm::layout::FitMode::Contain;
    }
}
v1::FitMode fitToProto(remotewm::layout::FitMode f) {
    switch (f) {
        case remotewm::layout::FitMode::Cover:
            return v1::FIT_MODE_COVER;
        case remotewm::layout::FitMode::Stretch:
            return v1::FIT_MODE_STRETCH;
        case remotewm::layout::FitMode::OneToOne:
        case remotewm::layout::FitMode::SmartPan:
            return v1::FIT_MODE_ONE_TO_ONE;
        case remotewm::layout::FitMode::Contain:
            break;
    }
    return v1::FIT_MODE_CONTAIN;
}
template <typename Id>
Id idOf(const std::string& bytes) {
    if (auto u = remotewm::Uuid::fromBytes(bytes))
        return Id{*u};
    return Id{};
}
bool internalPanel(const std::string& name) {
    return name.starts_with("eDP") || name.starts_with("LVDS") || name.starts_with("DSI");
}

// ---- core <-> remotewm::layout conversions. Zone.display_key carries the topology-profile display alias. ----
remotewm::layout::WorkspaceLayout layoutFromProto(const v1::Workspace& w) {
    namespace L = remotewm::layout;
    L::WorkspaceLayout out;
    out.id = idOf<remotewm::WorkspaceId>(w.id());
    out.name = w.name().substr(0, 256);
    if (w.slot() > 0 && w.slot() <= 9)
        out.directSlot = static_cast<int>(w.slot());
    if (auto t = idOf<remotewm::TopologyProfileId>(w.topology_profile_id()); !t.isNil())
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
        zone.id = idOf<remotewm::ZoneId>(z.id());
        zone.name = z.name().empty() ? "zone-" + std::to_string(out.zones.size() + 1) : z.name().substr(0, 128);
        zone.display = z.display_key().substr(0, 128);  // "" = primary display (resolved by the shell)
        zone.rect = norm(z.rect(), L::NormRect{0, 0, 1, 1});
        zone.floating = z.floating();
        out.zones.push_back(std::move(zone));
    }
    int n = 0;
    for (const auto& t : w.tiles()) {
        L::TilePlacement p;
        p.id = idOf<remotewm::TileId>(t.id());
        p.endpoint = idOf<remotewm::EndpointId>(t.endpoint_id());
        // A projection tile (Tile.projection_id) is keyed by the projection in the shell's endpoint model, so it
        // never resolves to the endpoint's own console surface (§11.10).
        if (auto pid = idOf<remotewm::ProjectionId>(t.projection_id()); !pid.isNil()) {
            p.projection = pid;
            p.endpoint = remotewm::EndpointId{pid.value};
        }
        p.zoneId = idOf<remotewm::ZoneId>(t.zone_id());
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
            zone.id = remotewm::ZoneId{L::deterministicUuid("zone:" + out.id.toString() + "::" + zone.name)};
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

remotewm::layout::TopologyProfile profileFromProto(const v1::TopologyProfile& t) {
    namespace L = remotewm::layout;
    L::TopologyProfile p;
    p.id = idOf<remotewm::TopologyProfileId>(t.id());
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
        zone.id = idOf<remotewm::ZoneId>(z.id());
        zone.name = z.name().substr(0, 128);
        zone.display = z.display_key().substr(0, 128);
        zone.rect = {z.rect().x(), z.rect().y(), z.rect().width(), z.rect().height()};
        zone.floating = z.floating();
        p.zones.push_back(std::move(zone));
    }
    return p;
}

void displayToProto(const remotewm::layout::DisplayInfo& d, const std::string& key, v1::DisplayInfo* out) {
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
    : ShellBackend(parent), m_client(socketPath.isEmpty() ? remotewm::ipc::coreSocketPath() : socketPath) {
    setCoreState(S("connecting"));
    connect(&m_client, &remotewm::ipc::Client::connected, this, &CoreBackend::onConnected);
    connect(&m_client, &remotewm::ipc::Client::disconnected, this, &CoreBackend::onDisconnected);
    // Direct connection on purpose: descriptors that arrive with a message can only be claimed inside this slot.
    connect(&m_client, &remotewm::ipc::Client::messageReceived, this, &CoreBackend::onMessage, Qt::DirectConnection);
    connect(&m_client, &remotewm::ipc::Client::protocolError, this, [this](const QString& reason) {
        remotewm::log::warn("shell.core", "protocol_error", {{"reason", reason.left(200).toStdString()}});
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
    m_microphoneTimer.setInterval(15);
    m_microphoneTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_microphoneTimer, &QTimer::timeout, this, &CoreBackend::sendMicrophone);
    connect(this, &ShellBackend::shieldedChanged, this, &CoreBackend::stopMicrophone);
    m_confirmationTimer.setSingleShot(true);
    connect(&m_confirmationTimer, &QTimer::timeout, this, [this] {
        if (m_confirmation.request_id() == 0)
            return;
        m_confirmation.Clear();
        setClipboardOffer({});
        emit notification(S("info"), S("Clipboard transfer expired"), S("Nothing was transferred"));
    });
    if (auto* app = qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
        if (QClipboard* cb = app->clipboard())
            connect(cb, &QClipboard::dataChanged, this, &CoreBackend::onLocalClipboardChanged);
    m_client.setAutoReconnect(true, 200, 3000);
    m_client.start();
    rebuild();
}

CoreBackend::~CoreBackend() {
    // Counts only (never contents): lets headless runs confirm that input reached the worker.
    std::uint64_t workerBytesSent = 0;
    for (const auto& [id, sess] : m_sessions)
        workerBytesSent += sess.metrics().bytes_sent();
    remotewm::log::info("shell.core", "input_stats",
                        {{"envelopes_sent", std::to_string(m_inputSequence)},
                         {"sessions_bytes_sent_metric", std::to_string(workerBytesSent)},
                         {"rings_opened_from_fd", std::to_string(m_ringsFromFd)}});
    for (auto it = m_pendingEndpoints.begin(); it != m_pendingEndpoints.end(); ++it) {
        wipe(it->secret);
        wipe(it->gatewaySecret);
    }
    dropAllSurfaces();
}

int CoreBackend::openSurfaceCount() const {
    int n = 0;
    for (const auto& [id, s] : m_surfaces)
        n += s.source ? 1 : 0;
    return n;
}

// ---------------- transport ----------------

void CoreBackend::request(v1::ClientToCore& msg, Reply reply) {
    const quint64 id = m_nextRequest++;
    msg.set_request_id(id);
    if (reply)
        m_replies.insert(id, std::move(reply));
    // Requests that carry a secret are serialised into a buffer that is wiped after the write.
    const bool sensitive =
        msg.has_set_credential() || msg.has_unlock_vault() || msg.has_relay_enrol() || msg.has_clipboard_data();
    if (auto s = sensitive ? m_client.sendSensitive(msg) : m_client.send(msg); !s)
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
    h->set_schema_version(remotewm::ipc::kSchemaVersion);
    h->set_min_schema_version(remotewm::ipc::kSchemaVersion);
    h->set_client_kind(v1::CLIENT_KIND_SHELL);
    h->set_client_version("0.1.0");
    if (const QByteArray token = qgetenv("REMOTEWM_SHELL_TOKEN"); !token.isEmpty())
        h->set_token(token.toStdString());
    request(hello, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) {
            emit notification(S("error"), S("remotewm-core refused the shell"), errorText(r.error()));
            return;
        }
        m_ready = true;
        setCoreState(S("connected"));
        v1::ClientToCore sub;
        sub.mutable_subscribe()->set_include_snapshot(true);
        sub.mutable_subscribe()->set_frame_notifications(true);
        sub.mutable_subscribe()->set_accepts_fd_rings(true);  // become the ring reader: descriptors, not names
        sub.mutable_subscribe()->set_window_surfaces(true);   // per-window seamless surfaces
        sub.mutable_subscribe()->set_host_stats(true);        // host_stats_changed (ADR 0010)
        request(sub, [this](const v1::Response& sr) {
            if (sr.error().code() != v1::ERROR_CODE_OK) {
                emit notification(S("error"), S("Subscribe failed"), errorText(sr.error()));
                return;
            }
            refreshCompanions();
            loadDesktopStore();
            loadTransfers();  // file drag and drop (ADR 0012)
        });
    });
}

void CoreBackend::onDisconnected() {
    const bool was = m_ready;
    stopMicrophone();
    m_ready = false;
    m_replies.clear();
    for (auto it = m_pendingEndpoints.begin(); it != m_pendingEndpoints.end(); ++it) {
        wipe(it->secret);
        wipe(it->gatewaySecret);
    }
    m_pendingEndpoints.clear();
    m_identity.clear();
    m_reviewEndpoint.clear();
    if (!m_transfers.empty()) {  // they live in core; reloaded on reconnect
        m_transfers.clear();
        emit transfersChanged();
    }
    setCoreState(was ? S("lost") : S("connecting"));
    if (was)
        emit notification(S("error"), S("Lost connection to remotewm-core"),
                          S("Tiles show nothing live. Input is not forwarded. Reconnecting…"));
    // Every ring belongs to the connection that delivered it: a restarted core hands out fresh descriptors (and
    // may reuse generations), so nothing mapped now may be mistaken for a duplicate later.
    dropAllSurfaces();
    m_agentCursor.clear();
    m_windowTiers.clear();
    // Desktop mode: nothing of the lost connection is shown as current.
    const bool hadStats = !m_hostStats.empty();
    std::vector<std::string> presenceWas;
    for (const auto& [ep, list] : m_presence)
        presenceWas.push_back(ep);
    m_hostStats.clear();
    m_presence.clear();
    m_windowIcons.clear();
    m_placementsLoaded = m_desktopStatesLoaded = m_presenceLoaded = false;
    for (auto& [ep, cat] : m_apps) {
        cat.pending = false;
        cat.loading.clear();
    }
    if (hadStats)
        emit hostStatsChanged();
    for (const auto& ep : presenceWas)
        emit presenceChanged(hexId(ep));
    for (auto& [id, d] : m_desktops)
        d.pending = false;
    m_focusSession.clear();
    m_focusReportsInFlight = 0;
    m_reportedFocus.Clear();
    m_coreFocus.Clear();
    m_topologiesPublished = false;
    m_localOfferId.clear();
    m_localContentWanted = false;
    m_confirmation.Clear();
    m_confirmationTimer.stop();
    m_lastOffer.Clear();
    clearClipboardHistory();
    setClipboardOffer({});
    if (enrolState().value(S("state")).toString() == S("busy"))
        setEnrolState({{S("state"), S("failed")}, {S("message"), S("Lost connection to remotewm-core")}});
    scheduleRebuild();
}

void CoreBackend::onMessage(const QByteArray& payload) {
    // Whatever is not claimed below is closed when `fds` goes out of scope: no descriptor outlives this call
    // unless it was opened into a frame source.
    remotewm::ipc::ReceivedFds fds = m_client.takeReceivedFds();
    auto parsed = remotewm::ipc::parseMessage<v1::CoreToClient>(payload);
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
        onEvent(parsed->event(), fds);
    }
}

// ---------------- state ----------------

void CoreBackend::applySnapshot(const v1::Snapshot& snap) {
    m_epMap.clear();
    m_wsMap.clear();
    m_topologies.clear();
    m_projectionsById.clear();
    m_windows.clear();
    m_sessions.clear();
    // A snapshot starts a subscription: it carries no descriptors. Named rings are opened from it right away;
    // descriptor rings arrive with the surface_changed events that follow it.
    dropAllSurfaces();
    m_windowTiers.clear();
    for (const auto& t : snap.topologies())
        m_topologies[t.id()] = t;
    for (const auto& e : snap.endpoints())
        m_epMap[e.id()] = e;
    for (const auto& w : snap.workspaces())
        m_wsMap[w.id()] = w;
    for (const auto& p : snap.projections())
        m_projectionsById[p.id()] = p;
    for (const auto& s : snap.sessions())
        m_sessions[s.id()] = s;
    for (const auto& [sid, s] : m_sessions) {
        for (const auto& su : s.surfaces())
            syncSurface(su, false, nullptr);
        for (const auto& w : s.windows()) {
            const std::string key = s.id() + ':' + std::to_string(w.window_id());
            m_windows[key] = w;
            m_windows[key].set_from_snapshot(true);  // initial subscription, including a shell restart
            syncWindowIcon(key, w);
        }
    }
    if (snap.status().has_client() &&
        snap.status().client().SerializeAsString() != m_clientIdentity.SerializeAsString()) {
        m_clientIdentity = snap.status().client();
        emit clientIdentityChanged();
    }
    m_activeWorkspace = snap.status().active_workspace_id();
    for (const auto& [id, w] : m_wsMap)
        if (w.active())
            m_activeWorkspace = id;
    if (!snap.status().audio_mode().empty())
        m_audioMode = snap.status().audio_mode();
    applyCoreFocus(snap.status().focus());
    setShielded(snap.status().shield_active() || snap.status().controller_locked());
    scheduleRebuild();
}

void CoreBackend::dropSurface(const std::string& surfaceId) {
    const auto it = m_surfaces.find(surfaceId);
    if (it == m_surfaces.end())
        return;
    m_surfaces.erase(it);  // the registry and the items showing it hold the last references to the mapping
    if (auto* reg = FrameSourceRegistry::instance())
        reg->remove(surfaceKey(surfaceId));
}

void CoreBackend::dropAllSurfaces() {
    auto* reg = FrameSourceRegistry::instance();
    for (const auto& [id, s] : m_surfaces)
        if (reg)
            reg->remove(surfaceKey(id));
    m_surfaces.clear();
}

void CoreBackend::dropSessionSurfaces(const std::string& sessionId) {
    m_agentCursor.erase(sessionId);
    std::vector<std::string> gone;
    for (const auto& [id, s] : m_surfaces)
        if (s.sessionId == sessionId)
            gone.push_back(id);
    for (const auto& id : gone)
        dropSurface(id);
}

// Identity of a ring is surface id + generation (apps/core/README.md "Shell contract").
//   ring_fd_attached            : exactly one descriptor came with this message; it is consumed here, always.
//   shm_name                    : legacy named ring.
//   neither (snapshot / session copy): metadata. Keep the ring already open for that generation; a different
//                                 generation means ours is stale, so drop it and wait for the announcement that
//                                 carries the descriptor.
void CoreBackend::syncSurface(const v1::SurfaceInfo& info, bool removed, remotewm::ipc::ReceivedFds* fds) {
    const std::string& id = info.surface_id();
    if (id.empty() || id.size() > 64)
        return;
    if (removed) {
        dropSurface(id);
        return;
    }
    const auto& shm = info.shm();
    const auto it = m_surfaces.find(id);
    const bool have = it != m_surfaces.end() && it->second.source;
    if (have && shm.generation() <= it->second.generation)
        return;  // duplicate (or late) announcement of the ring already mapped; unclaimed descriptors close themselves
    std::shared_ptr<remotewm::render::ShmFrameSource> source;
    std::string err;
    if (shm.ring_fd_attached()) {
        if (!fds || fds->size() != 1)
            err = "ring_fd_attached without exactly one descriptor";
        else if ((source = remotewm::render::ShmFrameSource::openFd(fds->take(0), &err)))
            ++m_ringsFromFd;
    } else if (!shm.shm_name().empty()) {
        source = remotewm::render::ShmFrameSource::open(shm.shm_name(), &err);
    } else {
        if (have)
            dropSurface(id);
        return;
    }
    if (!source) {
        remotewm::log::warn("shell.core", "surface_open_failed", {{"reason", err}});
        dropSurface(id);  // so a later, valid announcement of the same generation is not ignored
        return;
    }
    Surface& s = m_surfaces[id];
    s.generation = shm.generation();
    s.sessionId = info.session_id();
    s.windowId = shm.window_id();
    s.projectionId = info.projection_id();
    s.width = source->width();  // the validated ring header, not the announcement, is the source of truth
    s.height = source->height();
    s.source = source;
    if (s.windowId != 0) {
        // A window can appear or replace its ring while the session cursor is explicitly hidden.
        if (auto c = m_agentCursor.find(s.sessionId); c != m_agentCursor.end()) {
            const auto& cursor = c->second;
            if (cursor.has_shape())
                source->setCursorShape(cursor.shape().width(), cursor.shape().height(),
                                       static_cast<int>(cursor.shape().hotspot_x()),
                                       static_cast<int>(cursor.shape().hotspot_y()), cursor.shape().bgra());
            else if (cursor.has_hidden())
                source->setCursorHidden(cursor.hidden());
        }
    }
    // Replaces the previous generation in one step: items re-resolve on sourceChanged and the old mapping goes
    // away with its last reference.
    FrameSourceRegistry::instance()->add(surfaceKey(id), std::move(source));
}

// The surface that backs a remote window: the mapped ring announced with that window id for that session
// (SurfaceInfo.shm.window_id). RemoteWindow.surface_id says the same but is absent from snapshot copies.
std::string CoreBackend::windowSurface(const std::string& sessionId, quint64 windowId) const {
    if (windowId != 0)
        for (const auto& [sid, su] : m_surfaces)
            if (su.source && su.windowId == windowId && su.sessionId == sessionId)
                return sid;
    return {};
}

const v1::Session* CoreBackend::sessionById(const std::string& id) const {
    const auto it = m_sessions.find(id);
    return it == m_sessions.end() ? nullptr : &it->second;
}

void CoreBackend::onEvent(const v1::StateEvent& ev, remotewm::ipc::ReceivedFds& fds) {
    using E = v1::StateEvent;
    switch (ev.event_case()) {
        case E::kSnapshot:
            applySnapshot(ev.snapshot());
            break;
        case E::kEndpointChanged:
            if (ev.endpoint_changed().removed()) {
                m_epMap.erase(ev.endpoint_changed().endpoint().id());
                m_desktops.erase(ev.endpoint_changed().endpoint().id());
            } else
                m_epMap[ev.endpoint_changed().endpoint().id()] = ev.endpoint_changed().endpoint();
            scheduleRebuild();
            break;
        case E::kSessionChanged: {
            const v1::Session& s = ev.session_changed().session();
            if (ev.session_changed().removed()) {
                dropSessionSurfaces(s.id());  // desktop and per-window rings alike
                m_sessions.erase(s.id());
                std::erase_if(m_windows, [&](const auto& kv) { return kv.second.session_id() == s.id(); });
                std::erase_if(m_windowTiers, [&](const auto& kv) { return kv.first.starts_with(s.id() + ':'); });
                m_identity.erase(s.id());
            } else {
                // Desktop surfaces the session no longer lists are gone (per-window surfaces are never listed:
                // they end with their own surface_changed{removed}).
                std::vector<std::string> gone;
                for (const auto& [sid, su] : m_surfaces) {
                    if (su.sessionId != s.id() || su.windowId != 0)
                        continue;
                    bool kept = false;
                    for (const auto& listed : s.surfaces())
                        kept = kept || listed.surface_id() == sid;
                    if (!kept)
                        gone.push_back(sid);
                }
                for (const auto& sid : gone)
                    dropSurface(sid);
                m_sessions[s.id()] = s;
                for (const auto& su : s.surfaces())
                    syncSurface(su, false, nullptr);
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
            if (shielded()) {  // lock clears the broker: nothing may stay pending across it
                m_confirmation.Clear();
                m_confirmationTimer.stop();
                setClipboardOffer({});
                m_localOfferId.clear();
                m_localContentWanted = false;
            }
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
            syncSurface(sc.surface(), sc.removed(), &fds);
            // Mirror desktop surfaces into our copy of the session (window surfaces are never listed there).
            if (auto it = m_sessions.find(sc.surface().session_id());
                it != m_sessions.end() && sc.surface().shm().window_id() == 0) {
                auto* list = it->second.mutable_surfaces();
                for (int i = list->size() - 1; i >= 0; --i)
                    if (list->Get(i).surface_id() == sc.surface().surface_id())
                        list->DeleteSubrange(i, 1);
                if (!sc.removed()) {
                    auto* copy = list->Add();
                    *copy = sc.surface();
                    copy->mutable_shm()->set_ring_fd_attached(false);  // the descriptor was consumed above
                }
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
            // The seamless agent's cursor is session-wide (empty surface id): it applies to every per-window
            // surface of that session, which draw it as their local pointer (docs/performance/latency.md).
            std::vector<remotewm::render::ShmFrameSource*> targets;
            if (c.surface_id().empty()) {
                if (c.has_shape() || c.has_hidden() || c.has_system_default())
                    m_agentCursor[ev.cursor_changed().session_id()] = c;
                for (auto& [sid, surf] : m_surfaces)
                    if (surf.source && surf.windowId != 0 && surf.sessionId == ev.cursor_changed().session_id())
                        targets.push_back(surf.source.get());
            } else if (auto it = m_surfaces.find(c.surface_id()); it != m_surfaces.end() && it->second.source) {
                targets.push_back(it->second.source.get());
            }
            for (auto* srcp : targets) {
                auto& src = *srcp;
                if (c.has_shape())
                    src.setCursorShape(c.shape().width(), c.shape().height(), static_cast<int>(c.shape().hotspot_x()),
                                       static_cast<int>(c.shape().hotspot_y()), c.shape().bgra());
                if (c.has_hidden() && (c.hidden() || c.surface_id().empty())) {
                    src.setCursorHidden(c.hidden());
                } else if (c.has_system_default() && c.system_default()) {
                    src.setCursorDefault();
                    if (c.has_position())
                        src.setCursorPosition(c.position().x(), c.position().y(), true);
                } else if (c.has_position()) {
                    src.setCursorPosition(c.position().x(), c.position().y(), true);
                }
            }
            break;
        }
        case E::kWindowAdded:
        case E::kWindowChanged: {
            const v1::RemoteWindow& w =
                ev.has_window_added() ? ev.window_added().window() : ev.window_changed().window();
            const std::string key = w.session_id() + ':' + std::to_string(w.window_id());
            const bool initial =
                ev.has_window_changed() && m_windows.contains(key) && m_windows.at(key).from_snapshot();
            m_windows[key] = w;
            if (initial)
                m_windows[key].set_from_snapshot(true);  // surface updates may precede the first QML rebuild
            syncWindowIcon(key, w);
            scheduleRebuild();
            break;
        }
        case E::kWindowRemoved: {
            const std::string key =
                ev.window_removed().session_id() + ':' + std::to_string(ev.window_removed().window_id());
            m_windows.erase(key);
            m_windowTiers.erase(key);
            m_windowIcons.erase(key);
            scheduleRebuild();
            break;
        }
        case E::kHostStatsChanged: {
            const v1::HostStats& h = ev.host_stats_changed().host();
            if (h.agent_protocol() == 0 && !h.online())
                m_hostStats.erase(h.endpoint_id());  // the agent is gone
            else
                m_hostStats[h.endpoint_id()] = h;
            emit hostStatsChanged();
            break;
        }
        case E::kPresenceChanged: {
            const v1::EndpointPresence& p = ev.presence_changed().presence();
            if (p.clients_size() == 0)
                m_presence.erase(p.endpoint_id());
            else
                m_presence[p.endpoint_id()].assign(p.clients().begin(), p.clients().end());
            emit presenceChanged(hexId(p.endpoint_id()));
            break;
        }
        case E::kClientIdentityChanged:
            m_clientIdentity = ev.client_identity_changed();
            emit clientIdentityChanged();
            break;
        case E::kWindowPlacementsChanged:
            loadPlacements();  // another client of this core (CLI) changed the history
            break;
        case E::kClipboardOffer: {
            const auto& o = ev.clipboard_offer();
            m_lastOffer = o;
            const auto ep = m_epMap.find(o.origin_endpoint_id());
            if (shielded() || o.sensitive() || o.offer_id().size() != 16 || ep == m_epMap.end())
                break;
            const auto has = [&](v1::ClipboardFormat format) {
                return std::any_of(o.formats().begin(), o.formats().end(),
                                   [format](const auto& f) { return f.format() == format; });
            };
            const auto format = has(v1::CLIPBOARD_FORMAT_TEXT_UTF8)   ? S("Text")
                                : has(v1::CLIPBOARD_FORMAT_IMAGE_PNG) ? S("PNG")
                                : has(v1::CLIPBOARD_FORMAT_HTML)      ? S("HTML")
                                                                      : QString();
            if (format.isEmpty())
                break;
            m_clipboardHistory.prepend(
                QVariantMap{{S("id"), QString::fromLatin1(QByteArray::fromStdString(o.offer_id()).toHex())},
                            {S("format"), format},
                            {S("source"), Q(ep->second.display_name()).left(64)},
                            {S("zone"), Q(o.trust_zone_name()).left(64)},
                            {S("time"), QDateTime::currentDateTime().toString(S("HH:mm:ss"))},
                            {S("bytes"), static_cast<qulonglong>(o.total_size_bytes())}});
            if (m_clipboardHistory.size() > 32)
                m_clipboardHistory.removeLast();
            emit clipboardHistoryChanged();
            break;
        }
        case E::kClipboardRequest:
            // Core wants the text behind our local offer. It is only handed over when the user explicitly pastes
            // (answerClipboardRequest); until then the request just stays noted.
            if (!m_localOfferId.empty() && ev.clipboard_request().offer_id() == m_localOfferId)
                m_localContentWanted = true;
            break;
        case E::kClipboardConfirmation: {
            const auto& c = ev.clipboard_confirmation();
            if (c.request_id() == 0)
                break;
            m_confirmation = c;
            const auto oe = m_epMap.find(c.origin_endpoint_id()), te = m_epMap.find(c.target_endpoint_id());
            const bool toController = c.target_session_id().empty() && c.target_endpoint_id().empty();
            setClipboardOffer(
                {{S("active"), true},
                 {S("id"), QString::number(c.request_id())},
                 {S("originName"), oe != m_epMap.end() ? Q(oe->second.display_name()).left(64) : S("This computer")},
                 {S("originZone"), zoneFromText(c.origin_zone())},
                 {S("targetName"), te != m_epMap.end() ? Q(te->second.display_name()).left(64) : S("This computer")},
                 {S("targetZone"), zoneFromText(c.target_zone())},
                 {S("kind"), S("Text")},
                 {S("sizeLabel"), c.size_bytes() ? S("%1 bytes").arg(c.size_bytes()) : S("size unknown")},
                 {S("reason"), Q(c.reason()).left(200)},
                 {S("toController"), toController}});
            m_confirmationTimer.start(static_cast<int>(std::clamp<quint32>(c.expires_in_ms(), 1000, 120000)));
            break;
        }
        case E::kMonitorLayoutChanged:
            if (auto it = m_sessions.find(ev.monitor_layout_changed().session_id()); it != m_sessions.end()) {
                *it->second.mutable_monitor_layout() = ev.monitor_layout_changed().layout();
                scheduleRebuild();
            }
            break;
        case E::kDisplayRequestResult: {
            const auto& dr = ev.display_request_result();
            const auto it = m_sessions.find(dr.session_id());
            if (it == m_sessions.end())
                break;
            *it->second.mutable_last_display_result() = dr.result();
            const auto ep = m_epMap.find(it->second.endpoint_id());
            const QString name = ep != m_epMap.end() ? Q(ep->second.display_name()).left(64) : S("Endpoint");
            if (dr.result().applied())
                emit notification(S("success"), S("Remote desktop resized"),
                                  S("%1 is now %2 × %3").arg(name).arg(dr.result().width()).arg(dr.result().height()));
            else
                emit notification(
                    S("warn"), S("Remote resize was not applied"),
                    name + S(": ") + errorText(dr.result().error()) +
                        (dr.result().width()
                             ? S(" · desktop stays %1 × %2").arg(dr.result().width()).arg(dr.result().height())
                             : QString()));
            scheduleRebuild();
            break;
        }
        case E::kIdentityDecisionRequested:
            m_identity[ev.identity_decision_requested().session_id()] = ev.identity_decision_requested();
            scheduleRebuild();
            break;
        case E::kCredentialPromptRequested: {
            const auto it = m_epMap.find(ev.credential_prompt_requested().endpoint_id());
            emit notification(S("warn"), S("Authentication required"),
                              (it != m_epMap.end() ? Q(it->second.display_name()) : S("An endpoint")) +
                                  S(" needs a credential. Edit the endpoint to store one, or use "
                                    "`remotewm credential set`."));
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
        case E::kTransferChanged:
        case E::kTransferConfirmation:
            onTransferEvent(ev);
            break;  // file drag and drop (core_backend_transfers.cpp)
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

// The endpoint's own session. A projection transport (Session.projection_id) is never the endpoint's session.
const v1::Session* CoreBackend::sessionForEndpoint(const std::string& endpointId) const {
    const v1::Session* best = nullptr;
    for (const auto& [id, s] : m_sessions)
        if (s.endpoint_id() == endpointId && s.projection_id().empty() && (!best || isLive(s.state())))
            best = &s;
    return best;
}

const v1::Workspace* CoreBackend::activeWorkspace() const {
    if (auto it = m_wsMap.find(m_activeWorkspace); it != m_wsMap.end())
        return &it->second;
    return m_wsMap.empty() ? nullptr : &m_wsMap.begin()->second;
}

namespace {
// EndpointStatus.seamless_detail = "<why>; input=owner|shared|observer|unavailable[: reason]". The trailing part is
// the seamless input role core holds on the endpoint's agent ("shared": a protocol v3 agent, every attached
// controller injects, ADR 0010); anything else after "input=" is not a role.
struct SeamlessDetail {
    QString detail, input, reason;
};
SeamlessDetail parseSeamlessDetail(const std::string& raw) {
    SeamlessDetail out;
    const QString text = Q(raw).left(400);
    const qsizetype at = text.lastIndexOf(S("; input="));
    out.detail = (at < 0 ? text : text.left(at)).left(160);
    if (at < 0)
        return out;
    const QString tail = text.mid(at + 8);
    const qsizetype colon = tail.indexOf(QLatin1Char(':'));
    const QString role = (colon < 0 ? tail : tail.left(colon)).trimmed();
    if (role != S("owner") && role != S("shared") && role != S("observer") && role != S("unavailable")) {
        out.detail = text.left(160);
        return out;
    }
    out.input = role;
    out.reason = colon < 0 ? QString() : tail.mid(colon + 1).trimmed().left(160);
    return out;
}

// Session.freshness (design §10.3) -> the shell's freshness vocabulary. `hasSurface`: a ring is mapped.
QString freshnessOf(const v1::Session& s, bool hasSurface) {
    QString f;
    const std::string& core = s.freshness();
    if (core == "live")
        f = S("live");
    else if (core == "quiet_live")
        f = S("quiet");
    else if (core == "suppressed")
        f = S("suppressed");
    else if (core == "reconnecting")
        f = S("stale");
    else if (core == "offline")
        f = S("cached");
    else if (core == "identity_blocked")
        f = S("blocked");
    else if (core == "shielded")
        f = S("shielded");
    else if (core == "no_frame")
        f = S("none");
    else if (s.state() == v1::SESSION_STATE_IDENTITY_BLOCKED)  // older core: derive from the state
        f = S("blocked");
    else if (isLive(s.state()))
        f = S("live");
    else if (s.state() == v1::SESSION_STATE_OUTPUT_SUPPRESSED)
        f = S("suppressed");
    else if (s.state() == v1::SESSION_STATE_RECONNECTING)
        f = S("stale");
    else
        f = S("cached");
    if (f == S("blocked") || f == S("shielded"))
        return f;
    if (!hasSurface)
        return S("none");
    // Core's verdict that the pixels it last relayed are no longer trustworthy as "now" wins over everything.
    if (s.stale() && (f == S("live") || f == S("quiet")))
        return S("stale");
    return f;
}

void audioFields(const v1::Session* s, QVariantMap* row) {
    const bool has = s && s->has_audio();
    row->insert(S("audioAction"), has ? Q(s->audio().action()) : QString());
    row->insert(S("audioReason"), has ? Q(s->audio().reason()) : QString());
    row->insert(S("audioSupport"), has ? Q(s->audio().support()) : QString());
    row->insert(S("playbackPercent"),
                has && s->audio().has_playback_percent() ? int(s->audio().playback_percent()) : 100);
    row->insert(S("inAudioMix"), has && s->audio().in_audio_mix());
    row->insert(S("audioPinned"), has && s->audio().pinned());
    row->insert(S("audioDetail"), has ? Q(s->audio().detail()).left(160) : QString());
    row->insert(S("audioOutput"), has ? Q(s->audio().output_state()) : QString());
}

QString projectionStateLabel(v1::ProjectionState s) {
    switch (s) {
        case v1::PROJECTION_STATE_READY:
            return S("Ready");
        case v1::PROJECTION_STATE_PERMISSION_REQUIRED:
            return S("Permission required");
        case v1::PROJECTION_STATE_STARTING:
            return S("Starting");
        case v1::PROJECTION_STATE_LIVE:
            return S("Live");
        case v1::PROJECTION_STATE_SUSPENDED:
            return S("Suspended");
        case v1::PROJECTION_STATE_STALE:
            return S("Stale");
        case v1::PROJECTION_STATE_UNBOUND:
            return S("Unbound");
        case v1::PROJECTION_STATE_STOPPED:
            return S("Stopped");
        case v1::PROJECTION_STATE_ERROR:
            return S("Error");
        default:
            return S("Unavailable");
    }
}
bool projectionActive(v1::ProjectionState s) {
    return s == v1::PROJECTION_STATE_STARTING || s == v1::PROJECTION_STATE_LIVE ||
           s == v1::PROJECTION_STATE_SUSPENDED || s == v1::PROJECTION_STATE_STALE;
}
QString modeLabel(v1::DesktopProjectionMode m) {
    switch (m) {
        case v1::DESKTOP_PROJECTION_MODE_ACTIVE_ONLY:
            return S("Active-only");
        case v1::DESKTOP_PROJECTION_MODE_INDEPENDENT:
            return S("Independent");
        case v1::DESKTOP_PROJECTION_MODE_DEDICATED_VIRTUAL_OUTPUT:
            return S("Dedicated virtual output");
        default:
            return S("Unsupported");
    }
}
QString stabilityLabel(v1::IdentityStability s) {
    switch (s) {
        case v1::IDENTITY_STABILITY_PROVIDER_SESSION:
            return S("identity stable for this provider session");
        case v1::IDENTITY_STABILITY_ACROSS_RECONNECT:
            return S("identity stable across reconnects");
        case v1::IDENTITY_STABILITY_ACROSS_REBOOT:
            return S("identity stable across reboots");
        case v1::IDENTITY_STABILITY_COMPANION_MARKER:
            return S("identified by a companion marker");
        default:
            return S("no stable identity");
    }
}
QString clockLabel(qint64 unixMs) {
    return unixMs > 0 ? QDateTime::fromMSecsSinceEpoch(unixMs).toString(S("HH:mm:ss")) : S("never");
}
}  // namespace

QVariantMap CoreBackend::endpointRow(const v1::Endpoint& e) const {
    const v1::Session* s = sessionForEndpoint(e.id());
    const v1::ConnectionProfile* profile = nullptr;
    for (const auto& p : e.profiles())
        if (!profile || p.is_default() || (s && p.id() == s->connection_profile_id()))
            profile = &p;
    const bool connected = coreState() == S("connected");
    QString state = S("Offline"), fresh = S("none"), detail, identityState;
    QString surface;
    QSize size;
    if (s) {
        state = stateLabel(s->state());
        // Only the session's own desktop surface: never a projection's, never a window's.
        for (const auto& [sid, su] : m_surfaces)
            if (surface.isEmpty() && su.source && su.sessionId == s->id() && su.windowId == 0 &&
                su.projectionId.empty()) {
                surface = surfaceKey(sid);
                size = QSize(static_cast<int>(su.width), static_cast<int>(su.height));
            }
        fresh = freshnessOf(*s, !surface.isEmpty());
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
        // ADR 0014: the stream of a host service shows the lock / sign-in screen itself.
        if (isLive(s->state())) {
            const QString console = Q(s->remote_console());
            if (console == S("logon"))
                detail = S("At the sign-in screen: sign in on its desktop");
            else if (console == S("locked"))
                detail = S("Locked: unlock it on its desktop");
            else if (console == S("secure_desktop"))
                detail = S("Secure desktop (UAC prompt or Ctrl+Alt+Del screen)");
            else if (console == S("withheld"))
                detail = S("Locked: this controller may not see the sign-in screen (scope unlock)");
        }
        // macOS Screen Sharing asks someone at the Mac to allow the connection (the worker waits for it).
        if (Q(s->connect_detail()).startsWith(S("waiting_for_remote_approval")) && !isLive(s->state())) {
            state = S("Waiting for approval");
            detail = S("Waiting for someone at the Mac to allow screen sharing…");
        }
        if (fresh == S("stale") && isLive(s->state()) && detail.isEmpty())
            detail = S("No fresh frame from the endpoint: the image below is the last one received");
    } else if (e.status().reachability() == v1::REACHABILITY_WAKING)
        state = S("Waking");
    else if (e.status().reachability() == v1::REACHABILITY_OFFLINE && !e.wake_on_lan().mac_address().empty())
        state = S("Sleeping");
    if (!s && e.status().last_error().code() != v1::ERROR_CODE_OK)
        detail = errorText(e.status().last_error());
    if (!connected) {  // core is gone: nothing may look live (§10.3)
        if (fresh == S("live") || fresh == S("quiet") || fresh == S("suppressed"))
            fresh = S("stale");
        if (state == S("Live")) {
            state = S("Offline");
            detail = S("remotewm-core is not reachable");
        }
    }
    const bool console = profile && profile->session_mode() != v1::SESSION_MODE_SESSION &&
                         profile->session_mode() != v1::SESSION_MODE_UNKNOWN;
    const QString proto = !profile && !e.companion_id().empty()      ? S("Host")
                          : !profile                                 ? S("?")
                          : profile->protocol() == v1::PROTOCOL_RDP  ? S("RDP")
                          : profile->protocol() == v1::PROTOCOL_VNC  ? S("VNC")
                          : profile->protocol() == v1::PROTOCOL_FAKE ? S("FAKE")
                                                                     : S("RFB");
    const int rtt = s && isLive(s->state()) && s->metrics().round_trip_ms() > 0
                        ? static_cast<int>(s->metrics().round_trip_ms())
                        : -1;
    QVariantList caps;
    const bool audioCapable =
        s && s->has_audio() && s->audio().support() != "unsupported" && !s->audio().support().empty();
    if (s && s->has_capabilities()) {
        const auto& c = s->capabilities();
        auto cap = [&](const char* key, const char* label, bool ok, const QString& why = {}) {
            caps.push_back(QVariantMap{{S("key"), S(key)},
                                       {S("label"), S(label)},
                                       {S("supported"), ok},
                                       {S("reason"), ok              ? QString()
                                                     : why.isEmpty() ? S("Not supported by this endpoint mode")
                                                                     : why}});
        };
        cap("video", "Remote display", c.has_video());
        cap("input", "Keyboard and pointer", c.has_input());
        cap("clipboard", "Clipboard", c.has_clipboard());
        // Honest audio (§17.1): what core's audio policy says this session can do, not the mere capability block.
        cap("audio", "Remote audio", s->has_audio() ? audioCapable : c.has_audio(),
            s->has_audio() && !audioCapable ? Q(s->audio().detail()).left(160) : QString());
        cap("session", "Session persistence", c.has_session());
        cap("projection", "Virtual desktop projection", c.has_virtual_desktops() || !e.companion_id().empty(),
            S("Needs a companion on the endpoint (enrol one from this inspector)"));
        const QString seamless = Q(s->seamless_mode());
        cap("seamless", "Seamless application windows", !seamless.isEmpty() && seamless != S("unsupported"),
            parseSeamlessDetail(e.status().seamless_detail()).detail);
    }
    const QString os = e.os_family() == v1::OS_FAMILY_WINDOWS ? S("windows")
                       : e.os_family() == v1::OS_FAMILY_MACOS ? S("macos")
                       : e.os_family() == v1::OS_FAMILY_LINUX ? S("linux")
                                                              : S("other");
    static const QRegularExpression colourRe(S("^#[0-9A-Fa-f]{6}$"));
    const QString colour = colourRe.match(Q(e.colour())).hasMatch() ? Q(e.colour()) : S("#7C89A6");
    QVariantList monitors;
    QString displayResult;
    if (s) {
        for (const auto& m : s->monitor_layout().monitors())
            if (monitors.size() < 16)
                monitors.push_back(QVariantMap{{S("x"), m.rect().x()},
                                               {S("y"), m.rect().y()},
                                               {S("w"), static_cast<int>(m.rect().width())},
                                               {S("h"), static_cast<int>(m.rect().height())},
                                               {S("primary"), m.primary()},
                                               {S("scale"), static_cast<int>(m.scale_percent())}});
        if (s->has_last_display_result())
            displayResult =
                s->last_display_result().applied()
                    ? S("applied: %1 × %2").arg(s->last_display_result().width()).arg(s->last_display_result().height())
                    : S("not applied: ") + errorText(s->last_display_result().error());
    }
    QString companionName;
    for (const auto& r : m_relays)
        if (!e.companion_id().empty() && r.id() == e.companion_id())
            companionName = Q(r.name()).left(64);
    QStringList scopes;
    for (const auto& sc : e.status().companion_scopes())
        if (scopes.size() < 16)
            scopes << Q(sc).left(48);
    QVariantMap desktopsStatus;
    const QVariantList desktops = desktopRows(e, &desktopsStatus);
    // Age of the last frame as a wall-clock instant, so the overlay can count without the model churning.
    qint64 lastFrameAt = 0;
    if (s && s->last_frame_age_ms() > 0) {
        const qint64 at = QDateTime::currentMSecsSinceEpoch() - static_cast<qint64>(s->last_frame_age_ms());
        qint64& kept = m_lastFrameAt[s->id()];
        if (std::llabs(kept - at) > 1500)
            kept = at;
        lastFrameAt = kept;
    }
    QVariantMap row{
        {S("id"), hexId(e.id())},
        {S("kind"), S("endpoint")},
        {S("name"), Q(e.display_name()).left(64)},
        {S("alias"), Q(e.alias()).left(32)},
        {S("os"), os},
        {S("protocol"), proto},
        {S("sessionMode"), console ? S("console") : S("session")},
        {S("sessionModeLabel"), console ? S("Console mirror") : S("Session")},
        {S("state"), state},
        {S("disconnecting"), s && s->state() == v1::SESSION_STATE_DISCONNECTING},
        {S("stateDetail"), detail},
        {S("freshness"), fresh},
        {S("inputEnabled"), s && s->input_enabled()},
        {S("fileDropRoute"), s ? Q(s->file_drop_route()) : QString()},
        {S("canDragOut"), s && s->can_drag_out()},
        {S("windowInput"), s && s->seamless_input()},
        {S("remoteLocked"),
         s && (s->remote_locked() || (!s->remote_console().empty() && s->remote_console() != "user"))},
        // What core says regardless of a mapped desktop ring: windows with surfaces of their own
        // (a tier-1 host without a desktop session has no desktop surface at all, ADR 0011).
        {S("windowFreshness"), s ? freshnessOf(*s, true) : fresh},
        {S("stale"), s && s->stale()},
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
        {S("frameAgeSec"), s ? static_cast<int>(std::min<quint64>(s->last_frame_age_ms() / 1000, 864000)) : 0},
        {S("lastFrameAt"), lastFrameAt},
        {S("address"), profile && !profile->host().empty()
                           ? Q(profile->host()) + (profile->port() ? S(":%1").arg(profile->port()) : QString())
                           : (e.addresses_size() ? Q(e.addresses(0)) : QString())},
        {S("surfaceId"), surface},
        {S("sessionId"), s ? hexId(s->id()) : QString()},
        {S("autoTile"), s != nullptr},
        {S("canWake"), !e.wake_on_lan().mac_address().empty()},
        {S("relativePointer"), s && s->capabilities().video().relative_pointer()},
        {S("dynamicResolution"), s && s->capabilities().video().dynamic_resolution()},
        {S("identityState"), identityState},
        {S("capabilities"), caps},
        {S("virtualDesktops"), desktops},
        {S("desktopsStatus"), desktopsStatus},
        {S("seamlessMode"), s ? Q(s->seamless_mode()) : Q(e.status().seamless_mode())},
        {S("seamlessDetail"), parseSeamlessDetail(e.status().seamless_detail()).detail},
        // owner | observer (another controller owns input: view only) | unavailable | "" (not said)
        {S("seamlessInput"), parseSeamlessDetail(e.status().seamless_detail()).input},
        {S("seamlessInputReason"), parseSeamlessDetail(e.status().seamless_detail()).reason},
        {S("driveDirectory"), s ? Q(s->drive_directory()).left(400) : QString()},
        {S("driveReadOnly"), s && s->drive_read_only()},
        {S("driveMode"), !profile                                                                ? S("off")
                         : profile->drive_redirection() == v1::DRIVE_REDIRECTION_MODE_READ_ONLY  ? S("ro")
                         : profile->drive_redirection() == v1::DRIVE_REDIRECTION_MODE_READ_WRITE ? S("rw")
                                                                                                 : S("off")},
        {S("gateway"), profile && !profile->gateway_host().empty()
                           ? Q(profile->gateway_host()) +
                                 (profile->gateway_port() ? S(":%1").arg(profile->gateway_port()) : QString())
                           : QString()},
        {S("monitors"), monitors},
        {S("displayResult"), displayResult},
        {S("hasCompanion"), !e.companion_id().empty()},
        {S("companionName"), companionName},
        {S("companionScopes"), scopes},
        {S("remoteWidth"), size.width()},
        {S("remoteHeight"), size.height()},
        // ADR 0011: agentless_rdp | agentless_rdp_remoteapp | agentless_vnc | remotewm_host | ""
        {S("tier"), Q(e.status().tier()).left(40)},
        {S("tierLabel"), Q(e.status().tier_label()).left(80)},
        {S("tierUpgrade"), Q(e.status().tier_upgrade()).left(600)},
        // agent | rail | "": where this endpoint's seamless windows come from ("" = shown as a desktop)
        {S("appAudio"), s && s->can_control_app_audio()},
        {S("desktopChannel"), s && s->desktop_channel()},
        {S("hostClipboardReady"), s && s->host_clipboard_ready()},
        {S("canReceiveMicrophone"), s && s->can_receive_microphone() && Microphone::supported()},
        {S("webLinksReady"), s && s->web_links_ready()},
        {S("microphoneReady"), s && s->microphone_ready() && s->can_receive_microphone() && Microphone::supported()},
        {S("processPlayback"), s && s->process_playback()},
        {S("processPlaybackOnly"), s && s->process_playback_only()},
        {S("playbackWindow"), s && s->playback_window() ? QString::number(s->playback_window()) : QString()},
        {S("playbackSourceFailed"), s && s->playback_source_failed()},
        {S("hostSoundReady"), s && s->host_sound_ready()},
        {S("windowsHost"), e.status().seamless_detail().starts_with("remotewm-host/") &&
                               e.status().seamless_detail().find("(windows)") != std::string::npos},
        {S("hostView"), hostView(e)},
        {S("seamlessSource"), Q(e.status().seamless_source()).left(16)},
        // ADR 0013: remotewm_stream | rdp | vnc | agent_only | ... and why (native stream or its fallback)
        {S("displayTransport"), Q(e.status().display_transport()).left(24)},
        {S("displayTransportDetail"), Q(e.status().display_transport_detail()).left(300)},
        {S("streamAvailable"), e.status().stream_available()},
        // ADR 0014: user | locked | logon | secure_desktop | withheld | "" and whether the lock screen is shown
        {S("consoleState"), Q(e.status().console_state()).left(24)},
        {S("unlockAvailable"), e.status().unlock_available()},
        {S("railState"), s ? Q(s->rail_state()).left(16) : QString()},
        {S("railDetail"), s ? Q(s->rail_detail()).left(300) : QString()}};
    if (s && s->has_metrics()) {
        const auto& metrics = s->metrics();
        row.insert(S("metrics"),
                   QVariantMap{{S("decoded"), QVariant::fromValue<qulonglong>(metrics.frames_decoded())},
                               {S("published"), QVariant::fromValue<qulonglong>(metrics.frames_published())},
                               {S("dropped"), QVariant::fromValue<qulonglong>(metrics.frames_dropped())},
                               {S("receivedBytes"), QVariant::fromValue<qulonglong>(metrics.bytes_received())},
                               {S("codec"), Q(metrics.video_codec()).left(32)},
                               {S("captureUs"), metrics.damage_to_capture_us()},
                               {S("encodeUs"), metrics.capture_to_encode_us()},
                               {S("receiveUs"), metrics.receive_span_us()},
                               {S("inputUs"), metrics.input_latency_us_avg()},
                               {S("decodeUs"), metrics.decode_time_us_avg()}});
    }
    audioFields(s, &row);
    return row;
}

// Virtual desktops of an endpoint as core last enumerated them (UC-113 steps 2-3), each with its §5.15 label,
// where the information came from, and the projection defined on it (if any).
QVariantList CoreBackend::desktopRows(const v1::Endpoint& e, QVariantMap* status) const {
    QVariantList out;
    const auto it = m_desktops.find(e.id());
    if (it == m_desktops.end() || !it->second.queried) {
        *status = {{S("queried"), false}, {S("pending"), it != m_desktops.end() && it->second.pending}};
        return out;
    }
    const auto& st = it->second.status;
    *status = {{S("queried"), true},
               {S("pending"), it->second.pending},
               {S("provider"), Q(st.provider()).left(64)},
               {S("error"), st.error().code() != v1::ERROR_CODE_OK ? errorText(st.error()) : QString()},
               {S("unsupportedReason"), Q(st.unsupported_reason()).left(300)},
               {S("fromCache"), st.from_cache()},
               {S("observed"), clockLabel(st.observed_unix_ms())},
               {S("enumeratePermission"), Q(st.enumerate_permission()).left(32)},
               {S("projectPermission"), Q(st.project_permission()).left(32)},
               {S("bestMode"), Q(st.best_mode_label()).left(48)}};
    for (const auto& d : it->second.desktops) {
        if (out.size() >= 32)
            break;
        const v1::Projection* pr = nullptr;
        for (const auto& [pid, p] : m_projectionsById)
            if (p.endpoint_id() == e.id() &&
                (p.virtual_desktop_id() == d.id() || (!d.provider_id().empty() && p.provider_id() == d.provider_id())))
                pr = &p;
        static const QSet<QString> labels{S("Independent"), S("Active-only"), S("Dedicated virtual output"),
                                          S("Permission required"), S("Unsupported")};
        QString mode = Q(d.mode_label());
        if (!labels.contains(mode))  // older core: derive the label, never invent a capability
            mode = d.permission_state() == "required" || d.permission_state() == "denied" ? S("Permission required")
                                                                                          : modeLabel(d.mode());
        QString note;
        if (d.changes_physical_console() || mode == S("Active-only"))
            note = S("Publishing switches the desktop shown on the endpoint's own console.");
        else if (mode == S("Permission required"))
            note = S("The endpoint has not granted projection permission (%1).").arg(Q(d.permission_state()).left(24));
        else if (mode == S("Unsupported"))
            note = Q(st.unsupported_reason()).left(200);
        QString provenance = Q(d.provider().empty() ? st.provider() : d.provider()).left(64);
        provenance += S(" · ") + stabilityLabel(d.identity_stability());
        provenance +=
            S(" · observed ") + clockLabel(d.last_observed_unix_ms()) + (st.from_cache() ? S(" (cached)") : QString());
        out.push_back(QVariantMap{{S("id"), hexId(d.id())},
                                  {S("name"), Q(d.display_name()).left(96)},
                                  {S("mode"), mode},
                                  {S("active"), d.active()},
                                  {S("permission"), Q(d.permission_state()).left(24)},
                                  {S("consoleImpact"), d.changes_physical_console() || mode == S("Active-only")},
                                  {S("provenance"), provenance},
                                  {S("note"), note},
                                  {S("published"), pr && projectionActive(pr->state())},
                                  {S("projectionId"), pr ? hexId(pr->id()) : QString()},
                                  {S("projectionState"), pr ? projectionStateLabel(pr->state()) : QString()}});
    }
    return out;
}

// A Desktop Projection as a row of the endpoint model (§11.10: "a normal Surface for layout purposes"). Its
// pixels only ever come from the surface of its own transport session; when that is not live the tile says so
// and shows nothing else in its place.
QVariantMap CoreBackend::projectionRow(const v1::Projection& p, int slot) const {
    const auto eit = m_epMap.find(p.endpoint_id());
    const v1::Endpoint* e = eit == m_epMap.end() ? nullptr : &eit->second;
    const v1::Session* s = p.session_id().empty() ? nullptr : sessionById(p.session_id());
    if (s && s->projection_id() != p.id())
        s = nullptr;
    const bool connected = coreState() == S("connected");
    QString surface;
    QSize size(static_cast<int>(p.canonical_size().width()), static_cast<int>(p.canonical_size().height()));
    if (s)
        for (const auto& [sid, su] : m_surfaces)
            if (surface.isEmpty() && su.source && su.sessionId == s->id() && su.windowId == 0 &&
                su.projectionId == p.id()) {
                surface = surfaceKey(sid);
                size = QSize(static_cast<int>(su.width), static_cast<int>(su.height));
            }
    QString state = projectionStateLabel(p.state()), fresh = S("none"), overlay;
    QString detail = Q(p.state_detail()).left(200);
    if (p.last_error().code() != v1::ERROR_CODE_OK && p.state() != v1::PROJECTION_STATE_LIVE)
        detail = errorText(p.last_error());
    // READY after the transport was lost, the source proven again, but attaching would change the endpoint's
    // own console (§14.8 ReadyButInactive): nothing attaches until the user confirms explicitly.
    const bool needsConfirm = p.state() == v1::PROJECTION_STATE_READY && p.ready_but_inactive();
    // Automatic re-attach round (core: bounded, backing off). 0 of 0 = core is not trying.
    const int reattach = static_cast<int>(std::min<quint32>(p.reattach_attempt(), 999));
    const int reattachMax = static_cast<int>(std::min<quint32>(p.reattach_max_attempts(), 999));
    const QString progress = reattach <= 0     ? QString()
                             : reattachMax > 0 ? S("re-attaching · attempt %1 of %2").arg(reattach).arg(reattachMax)
                                               : S("re-attaching · attempt %1").arg(reattach);
    switch (p.state()) {
        case v1::PROJECTION_STATE_LIVE:
            fresh = s ? freshnessOf(*s, !surface.isEmpty()) : S("none");
            if (fresh == S("none"))
                overlay = S("Waiting for the first frame of the projected desktop");
            break;
        case v1::PROJECTION_STATE_STALE:
            fresh = surface.isEmpty() ? S("none") : S("stale");
            overlay =
                (surface.isEmpty() ? S("Transport lost · no image · ") : S("Transport lost · last frame only · ")) +
                (!progress.isEmpty() ? progress
                 : reattachMax > 0   ? S("automatic re-attach gave up · publish again to resume")
                                     : S("publish again to resume"));
            break;
        case v1::PROJECTION_STATE_SUSPENDED:
            fresh = S("blocked");
            overlay = S("The endpoint is locked · projected pixels are hidden · no input");
            break;
        case v1::PROJECTION_STATE_STARTING:
            overlay = progress.isEmpty() ? S("Starting the projection…") : S("Starting the projection · ") + progress;
            break;
        case v1::PROJECTION_STATE_READY:
            fresh = S("blocked");
            overlay = needsConfirm ? S("The desktop was found again, but attaching switches the desktop shown on the "
                                       "endpoint's own console. Nothing is attached until you confirm.")
                                   : S("Defined, not published");
            if (needsConfirm) {
                state = S("Needs confirmation");
                if (detail.startsWith(S("ready_but_inactive:")))
                    detail = detail.mid(19).trimmed();
            }
            break;
        case v1::PROJECTION_STATE_UNBOUND:
            fresh = S("blocked");
            overlay = S("The source desktop can no longer be identified. It is not replaced by another desktop.");
            break;
        case v1::PROJECTION_STATE_PERMISSION_REQUIRED:
            fresh = S("blocked");
            overlay = S("The endpoint has not granted permission to project this desktop.");
            break;
        case v1::PROJECTION_STATE_STOPPED:
            fresh = S("blocked");
            overlay = S("Projection stopped · the desktop and its applications keep running on the endpoint");
            break;
        case v1::PROJECTION_STATE_ERROR:
            fresh = S("blocked");
            overlay = S("The projection could not be started");
            break;
        default:
            fresh = S("blocked");
            overlay = S("Defined, not published");
            break;
    }
    if (!connected) {
        if (fresh == S("live") || fresh == S("quiet") || fresh == S("suppressed"))
            fresh = S("stale");
        if (state == S("Live")) {
            state = S("Stale");
            detail = S("remotewm-core is not reachable");
        }
    }
    const QString epName = e ? Q(e->display_name()).left(64) : S("unknown endpoint");
    const QString source = Q(p.source_name()).left(64);
    // §11.10: the label names endpoint and source unless the user gave the projection its own name.
    const QString name =
        !p.alias().empty() ? Q(p.alias()).left(64) : epName + S(" / ") + (source.isEmpty() ? S("desktop") : source);
    static const QRegularExpression colourRe(S("^#[0-9A-Fa-f]{6}$"));
    const QString colour = e && colourRe.match(Q(e->colour())).hasMatch() ? Q(e->colour()) : S("#7C89A6");
    const v1::TrustZone zone = p.trust_zone() != v1::TRUST_ZONE_UNSPECIFIED ? p.trust_zone()
                               : e                                          ? e->trust_zone()
                                                                            : v1::TRUST_ZONE_WORK;
    const bool live = p.state() == v1::PROJECTION_STATE_LIVE && s && isLive(s->state());
    const bool afterPublish = projectionActive(p.state()) || p.state() == v1::PROJECTION_STATE_UNBOUND ||
                              p.state() == v1::PROJECTION_STATE_PERMISSION_REQUIRED ||
                              p.state() == v1::PROJECTION_STATE_ERROR || needsConfirm;
    // Whatever pixels are still mapped, only a LIVE projection on a live transport is ever presented as live.
    if (!live && (fresh == S("live") || fresh == S("quiet")))
        fresh = S("stale");
    QVariantMap row{
        {S("id"), hexId(p.id())},
        {S("kind"), S("projection")},
        {S("name"), name},
        {S("alias"), Q(p.alias()).left(32)},
        {S("os"), !e                                        ? S("other")
                  : e->os_family() == v1::OS_FAMILY_WINDOWS ? S("windows")
                  : e->os_family() == v1::OS_FAMILY_MACOS   ? S("macos")
                  : e->os_family() == v1::OS_FAMILY_LINUX   ? S("linux")
                                                            : S("other")},
        {S("protocol"), S("RFB")},
        {S("sessionMode"), S("projection")},
        {S("sessionModeLabel"), S("Projection")},
        {S("state"), state},
        {S("stateDetail"), detail},
        {S("overlayText"), overlay},
        {S("freshness"), fresh},
        {S("stale"), (s && s->stale()) || (!live && !surface.isEmpty())},
        {S("needsConfirmation"), needsConfirm},
        {S("reattachAttempt"),
         p.state() == v1::PROJECTION_STATE_STALE || p.state() == v1::PROJECTION_STATE_STARTING ? reattach : 0},
        {S("reattachMax"), reattachMax},
        {S("acceptsInput"), connected && live && !p.view_only() && !shielded()},
        {S("trustZone"), zoneName(zone, e ? e->trust_zone_name() : std::string())},
        {S("protectedZone"), zone == v1::TRUST_ZONE_RESTRICTED},
        {S("slot"), slot},
        {S("colour"), colour},
        {S("latencyMs"), -1},
        {S("health"), S("unknown")},
        {S("frameAgeSec"), s ? static_cast<int>(std::min<quint64>(s->last_frame_age_ms() / 1000, 864000)) : 0},
        {S("lastFrameAt"), 0},
        {S("address"), epName},
        {S("surfaceId"), surface},
        {S("sessionId"), s ? hexId(s->id()) : QString()},
        {S("autoTile"), afterPublish},
        {S("canWake"), false},
        {S("relativePointer"), false},
        {S("dynamicResolution"), false},
        {S("identityState"), QString()},
        {S("capabilities"), QVariantList{}},
        {S("virtualDesktops"), QVariantList{}},
        {S("desktopsStatus"), QVariantMap{}},
        {S("remoteWidth"), size.width()},
        {S("remoteHeight"), size.height()},
        {S("projectionId"), hexId(p.id())},
        {S("projectionState"), projectionStateLabel(p.state())},
        {S("sourceEndpointId"), hexId(p.endpoint_id())},
        {S("sourceEndpointName"), epName},
        {S("sourceName"), source},
        {S("modeLabel"),
         modeLabel(p.negotiated_mode() != v1::DESKTOP_PROJECTION_MODE_UNSUPPORTED ? p.negotiated_mode()
                                                                                  : p.requested_mode())},
        {S("consoleImpact"), p.changes_physical_console()},
        {S("viewOnly"), p.view_only()},
        {S("provider"), Q(p.provider()).left(64)}};
    audioFields(s, &row);
    return row;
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
    bool slotTaken[10] = {};
    for (auto* e : ordered) {
        eps.push_back(endpointRow(*e));
        if (e->slot() >= 1 && e->slot() <= 9)
            slotTaken[e->slot()] = true;
    }
    // Projections follow the endpoints and take the direct-focus slots the endpoints left free (§11.10).
    QVariantList projections;
    for (const auto& [id, p] : m_projectionsById) {
        int slot = 0;
        for (int i = 1; i <= 9 && slot == 0; ++i)
            if (!slotTaken[i])
                slot = i;
        if (slot)
            slotTaken[slot] = true;
        const QVariantMap row = projectionRow(p, slot);
        eps.push_back(row);
        projections.push_back(QVariantMap{{S("id"), hexId(id)},
                                          {S("endpointId"), hexId(p.endpoint_id())},
                                          {S("endpointName"), row.value(S("sourceEndpointName"))},
                                          {S("name"), row.value(S("name"))},
                                          {S("mode"), row.value(S("modeLabel"))},
                                          {S("state"), row.value(S("projectionState"))},
                                          {S("stateDetail"), row.value(S("stateDetail"))},
                                          {S("consoleImpact"), p.changes_physical_console()},
                                          {S("sessionId"), row.value(S("sessionId"))}});
    }
    syncEndpoints(eps);
    m_projections.sync(projections);
    refreshIdentityPrompt();

    // Saved workspaces and topology profiles, as remotewm::layout values. Geometry is solved by WorkspaceController.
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
            if (!w->variant_of().empty())
                info.variantOf = hexId(w->variant_of());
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
        std::vector<remotewm::layout::TopologyProfile> profiles;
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

    // Remote windows. A window with its own surface is shown from that surface (whole, surface-local input); one
    // without is a crop of the session's desktop surface. Popups / attached children (menus, tooltips, dialogs
    // attached to a parent) are only shown when they have their own surface, positioned relative to their parent.
    QVariantList wins;
    auto rowId = [](const v1::RemoteWindow& w) {
        return hexId(w.session_id()) + QLatin1Char(':') + QString::number(w.window_id());
    };
    for (const auto& [key, w] : m_windows) {
        const auto sit = m_sessions.find(w.session_id());
        if (sit == m_sessions.end() || (w.state_flags() != 0 && !(w.state_flags() & (v1::WINDOW_STATE_FLAG_VISIBLE |
                                                                                     v1::WINDOW_STATE_FLAG_MINIMIZED))))
            continue;
        const bool popup = (w.state_flags() & v1::WINDOW_STATE_FLAG_POPUP) != 0;
        if (w.rect().width() > 16384 || w.rect().height() > 16384 ||
            (!popup && (w.rect().width() < 8 || w.rect().height() < 8)) || w.rect().width() < 1 ||
            w.rect().height() < 1)
            continue;
        const std::string own = windowSurface(w.session_id(), w.window_id());
        QString surface = own.empty() ? QString() : surfaceKey(own);
        const bool dedicated = !surface.isEmpty();
        // Inside an agent's crop the popup is already part of the desktop pixels. A RemoteApp (RAIL) popup is a
        // window of its own (menus, drop-downs): it is shown as a crop of its own rectangle beside its owner.
        const bool railSession = sit->second.seamless_source() == "rail";
        if (popup && !dedicated && !railSession)
            continue;
        if (surface.isEmpty())
            for (const auto& [sid, su] : m_surfaces)
                if (surface.isEmpty() && su.source && su.sessionId == w.session_id() && su.windowId == 0 &&
                    su.projectionId.empty())
                    surface = surfaceKey(sid);
        // Nothing to show it from: no surface of its own yet and no desktop to crop (a tier-1 host reached without
        // an RDP/VNC session, ADR 0011). It appears with its first frame; a minimised one keeps its task bar entry.
        if (surface.isEmpty() && !(w.state_flags() & v1::WINDOW_STATE_FLAG_MINIMIZED))
            continue;
        // Parent: the one the agent names; else, for a popup, the top-level window of the session it overlaps most
        // (override-redirect menus carry no parent), preferring the remote-focused one.
        QString parent;
        if (w.parent_window_id() != 0) {
            const auto pit = m_windows.find(w.session_id() + ':' + std::to_string(w.parent_window_id()));
            if (pit != m_windows.end())
                parent = rowId(pit->second);
        }
        if (parent.isEmpty() && popup) {
            qint64 best = -1;
            const QRect pr(w.rect().x(), w.rect().y(), static_cast<int>(w.rect().width()),
                           static_cast<int>(w.rect().height()));
            for (const auto& [k2, o] : m_windows) {
                if (o.session_id() != w.session_id() || o.window_id() == w.window_id() ||
                    (o.state_flags() & (v1::WINDOW_STATE_FLAG_POPUP | v1::WINDOW_STATE_FLAG_MINIMIZED)))
                    continue;
                const QRect orr(o.rect().x(), o.rect().y(), static_cast<int>(o.rect().width()),
                                static_cast<int>(o.rect().height()));
                const QRect grown = orr.adjusted(-48, -48, 48, 48);
                if (!grown.intersects(pr))
                    continue;
                const QRect i = grown.intersected(pr);
                const qint64 score = static_cast<qint64>(i.width()) * i.height() +
                                     ((o.state_flags() & v1::WINDOW_STATE_FLAG_FOCUSED) ? (1ll << 40) : 0);
                if (score > best) {
                    best = score;
                    parent = rowId(o);
                }
            }
        }
        const int rw = static_cast<int>(w.rect().width()), rh = static_cast<int>(w.rect().height());
        QString inputRole;  // the seamless input role core holds on this endpoint's agent
        QString hostColor = S("#7C89A6"), endpointName;
        if (const auto eit = m_epMap.find(sit->second.endpoint_id()); eit != m_epMap.end()) {
            inputRole = parseSeamlessDetail(eit->second.status().seamless_detail()).input;
            static const QRegularExpression colourRe(S("^#[0-9a-fA-F]{6}$"));
            if (colourRe.match(Q(eit->second.colour())).hasMatch())
                hostColor = Q(eit->second.colour());
            endpointName = Q(eit->second.display_name()).left(80);
        }
        // Desktop mode (ADR 0010). transientFor: the row id of the WM_TRANSIENT_FOR window ("" = none / unknown).
        QString transientFor;
        if (w.transient_for() != 0) {
            const auto tit = m_windows.find(w.session_id() + ':' + std::to_string(w.transient_for()));
            if (tit != m_windows.end())
                transientFor = rowId(tit->second);
        }
        const bool maximised = w.maximised() || (w.state_flags() & v1::WINDOW_STATE_FLAG_MAXIMIZED) != 0;
        const bool fullscreen = w.fullscreen() || (w.state_flags() & v1::WINDOW_STATE_FLAG_FULLSCREEN) != 0;
        const auto hint = [](quint32 v) { return static_cast<int>(std::min<quint32>(v, 32767)); };
        static const QRegularExpression clientColourRe(S("^#[0-9a-fA-F]{6}$"));
        const QString focusColour =
            clientColourRe.match(Q(w.focus_client_color())).hasMatch() ? Q(w.focus_client_color()) : QString();
        wins.push_back(QVariantMap{
            {S("volumePercent"), w.has_volume_percent() && w.volume_percent() <= 100 ? int(w.volume_percent()) : -1},
            {S("audioMuted"), w.audio_muted()},
            {S("audioProcess"), w.pid()},
            {S("fromSnapshot"), w.from_snapshot()},
            {S("wmClass"), Q(w.wm_class()).left(128)},
            {S("instance"), Q(w.wm_instance()).left(128)},
            {S("role"), Q(w.role()).left(128)},
            {S("transientFor"), transientFor},
            {S("modal"), w.modal() || (w.state_flags() & v1::WINDOW_STATE_FLAG_MODAL) != 0},
            {S("urgent"), w.urgent()},
            {S("maximised"), maximised},
            {S("fullscreen"), fullscreen},
            {S("minW"), hint(w.min_width())},
            {S("minH"), hint(w.min_height())},
            {S("maxW"), hint(w.max_width())},
            {S("maxH"), hint(w.max_height())},
            {S("incW"), hint(w.inc_width())},
            {S("incH"), hint(w.inc_height())},
            {S("baseW"), hint(w.base_width())},
            {S("baseH"), hint(w.base_height())},
            {S("iconSerial"), static_cast<int>(w.icon_serial())},
            {S("desktopFile"), Q(w.desktop_file()).left(255)},
            {S("focusClientId"), Q(w.focus_client_id()).left(64)},
            {S("focusClientName"), Q(w.focus_client_name()).left(64)},
            {S("focusClientColor"), focusColour},
            {S("focusedByOther"), w.focused_by_other()},
            {S("remoteFocused"), (w.state_flags() & v1::WINDOW_STATE_FLAG_FOCUSED) != 0},
            {S("hostColor"), hostColor},
            {S("endpointName"), endpointName},
            {S("id"), rowId(w)},
            {S("endpointId"), hexId(sit->second.endpoint_id())},
            {S("sessionId"), hexId(w.session_id())},
            {S("windowId"), static_cast<qulonglong>(w.window_id())},
            {S("title"), Q(w.title()).left(200)},
            {S("app"), Q(w.app_id()).left(80)},
            {S("state"), (w.state_flags() & v1::WINDOW_STATE_FLAG_MINIMIZED) ? S("minimised") : S("normal")},
            {S("pixelSource"), dedicated ? S("surface") : S("crop")},
            {S("inputRole"), inputRole},
            {S("viewOnly"), inputRole == S("observer")},
            {S("surfaceId"), surface},
            {S("popup"), popup},
            {S("parentId"), parent},
            {S("z"), static_cast<int>(std::min<quint32>(w.z_order(), 65535))},
            {S("sx"), dedicated ? 0 : w.rect().x()},
            {S("sy"), dedicated ? 0 : w.rect().y()},
            {S("sw"), rw},
            {S("sh"), rh},
            {S("rx"), w.rect().x()},
            {S("ry"), w.rect().y()},
            {S("rw"), rw},
            {S("rh"), rh}});
    }
    syncRemoteWindows(wins);
    applyWindowVisibilityDefaults();
    publishAudio();
}

// backend.audio (§17.1): the policy mode and which endpoint is audible right now, from each session's directive.
void CoreBackend::publishAudio() {
    QString source, sourceName, pinned;
    bool anyMuteAll = false;
    for (const auto& [id, s] : m_sessions) {
        if (!s.has_audio())
            continue;
        const auto ep = m_epMap.find(s.endpoint_id());
        const QString epId = s.projection_id().empty() ? hexId(s.endpoint_id()) : hexId(s.projection_id());
        if (s.audio().pinned() && pinned.isEmpty())
            pinned = epId;
        anyMuteAll = anyMuteAll || s.audio().reason() == "mute_all";
        if (s.audio().action() == "play" && (source.isEmpty() || s.audio().reason() == "focused")) {
            source = epId;
            sourceName = ep != m_epMap.end() ? Q(ep->second.display_name()).left(64) : QString();
        }
    }
    const bool muted = m_audioMode == "mute_all" || anyMuteAll;
    setAudio({{S("mode"), muted ? S("mute_all") : Q(m_audioMode)},
              {S("followFocus"), !muted && m_audioMode == "follow_focus"},
              {S("pinnedEndpointId"), pinned},
              {S("mutedAll"), muted},
              {S("sourceEndpointId"), muted ? QString() : source},
              {S("sourceName"), muted ? QString() : sourceName}});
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

// Tiles the shell shows that core has not stored (automatic layout, a projection's floating tile) are never named
// to core by tile id.
bool CoreBackend::tileKnownToCore(const std::string& tileId) const {
    if (const v1::Workspace* w = activeWorkspace())
        for (const auto& t : w->tiles())
            if (t.id() == tileId)
                return true;
    return false;
}

void CoreBackend::reportFocus(const FocusReport& focus) {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    auto* f = msg.mutable_report_focus()->mutable_focus();
    f->set_workspace_id(bytesId(focus.workspaceId));
    if (focus.tilePersisted && tileKnownToCore(bytesId(focus.tileId)))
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
    // Tiles core has not stored (automatic layout, local variants) are addressed by endpoint id; a projection
    // tile by its transport session (the projection is not the endpoint's own session).
    std::string target = bytesId(tile.endpointId);
    if (const auto pit = m_projectionsById.find(target); pit != m_projectionsById.end()) {
        if (pit->second.session_id().empty())
            return;  // nothing to set a tier on until it is published
        target = pit->second.session_id();
    } else if (tile.tilePersisted && tileKnownToCore(bytesId(tile.tileId)))
        target = bytesId(tile.tileId);
    g->set_tile_id(target);
    g->mutable_pixel_size()->set_width(static_cast<quint32>(std::clamp(tile.pixelSize.width(), 0, 32768)));
    g->mutable_pixel_size()->set_height(static_cast<quint32>(std::clamp(tile.pixelSize.height(), 0, 32768)));
    switch (tile.tier) {
        case remotewm::layout::VisibilityTier::Focused:
            g->set_visibility(v1::VISIBILITY_TIER_FOCUSED);
            break;
        case remotewm::layout::VisibilityTier::Visible:
            g->set_visibility(v1::VISIBILITY_TIER_VISIBLE);
            break;
        case remotewm::layout::VisibilityTier::Thumbnail:
            g->set_visibility(v1::VISIBILITY_TIER_THUMBNAIL);
            break;
        case remotewm::layout::VisibilityTier::HiddenPersistent:
            g->set_visibility(v1::VISIBILITY_TIER_HIDDEN_PERSISTENT);
            break;
    }
    g->set_scale(tile.scale);
    fire(msg);
}

void CoreBackend::reportTopology(const remotewm::layout::Topology& topology) {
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

// Stable Canvas one-off (§11.7): core's `session.resize`. The command only says the request was sent; whether the
// server resized arrives as display_request_result (toast + Session.last_display_result).
bool CoreBackend::requestRemoteResize(const remotewm::SessionId& session, const QSize& pixels) {
    const std::string sid = session.value.toBytes();
    const auto it = m_sessions.find(sid);
    if (it == m_sessions.end())
        return false;
    if (!it->second.projection_id().empty()) {
        emit notification(S("warn"), S("Remote resize"),
                          S("Not supported: a projection's canvas size is chosen when it is published"));
        return false;
    }
    return coreCommand("session.resize",
                       {{"endpoint", hexId(it->second.endpoint_id()).toStdString()},
                        {"width", std::to_string(std::clamp(pixels.width(), 200, 16384))},
                        {"height", std::to_string(std::clamp(pixels.height(), 200, 16384))}},
                       S("Remote resize"));
}

// ---------------- seamless: per-window visibility ----------------

void CoreBackend::sendWindowVisibility(const std::string& sessionId, quint64 windowId, v1::VisibilityTier tier) {
    if (!m_ready)
        return;
    const std::string key = sessionId + ':' + std::to_string(windowId);
    const auto it = m_windowTiers.find(key);
    if (it != m_windowTiers.end() && it->second == tier)
        return;
    m_windowTiers[key] = tier;
    v1::ClientToCore msg;
    auto* r = msg.mutable_report_window_visibility();
    r->set_session_id(sessionId);
    r->set_window_id(windowId);
    r->set_visibility(tier);
    fire(msg);
}

void CoreBackend::reportWindowVisibility(const QString& windowId, const QString& tier) {
    quint64 wid = 0;
    const std::string sid = resolveWindow(windowId, &wid);
    if (sid.empty() || !m_windows.count(sid + ':' + std::to_string(wid)) || windowSurface(sid, wid).empty())
        return;  // only windows with their own stream have a tier
    sendWindowVisibility(sid, wid,
                         !m_seamlessActive || tier == S("hidden") ? v1::VISIBILITY_TIER_HIDDEN_PERSISTENT
                         : tier == S("focused")                   ? v1::VISIBILITY_TIER_FOCUSED
                         : tier == S("background")                ? v1::VISIBILITY_TIER_THUMBNAIL
                                                                  : v1::VISIBILITY_TIER_VISIBLE);
}

// Streams nobody looks at are paused: while seamless mode is off every per-window stream is reported hidden.
// When it is on, a window starts as visible and its local window refines that (focused / hidden).
void CoreBackend::applyWindowVisibilityDefaults() {
    for (const auto& [key, w] : m_windows) {
        if (windowSurface(w.session_id(), w.window_id()).empty())
            continue;
        if (!m_seamlessActive)
            sendWindowVisibility(w.session_id(), w.window_id(), v1::VISIBILITY_TIER_HIDDEN_PERSISTENT);
        else if (!m_windowTiers.count(key))
            sendWindowVisibility(w.session_id(), w.window_id(), v1::VISIBILITY_TIER_VISIBLE);
    }
}

void CoreBackend::setSeamlessActive(bool active) {
    if (m_seamlessActive == active)
        return;
    m_seamlessActive = active;
    if (active)
        m_windowTiers.clear();
    applyWindowVisibilityDefaults();
}

// ---------------- persistence ----------------

void CoreBackend::saveWorkspace(const remotewm::layout::WorkspaceLayout& layout, bool activate) {
    upsertWorkspace(layout, {}, activate, {});
}

// A variant is a workspace of its own in core: `variant_of` names the base, `topology_profile_id` the topology
// it is for. Core keeps one per base and topology, forces its slot to 0 and activates it by itself whenever
// that topology is the reported one.
void CoreBackend::saveWorkspaceVariant(const remotewm::layout::WorkspaceLayout& layout, const QString& baseId,
                                       std::function<void(bool)> done) {
    const std::string base = bytesId(baseId);
    const auto bit = m_wsMap.find(base);
    if (!m_ready || bit == m_wsMap.end() || !bit->second.variant_of().empty() || !layout.preferredTopology ||
        !m_topologies.count(layout.preferredTopology->value.toBytes())) {
        if (m_ready)
            emit notification(S("error"), S("Layout was not saved"),
                              S("The workspace or the display arrangement is not known to remotewm-core"));
        else
            emit notification(S("error"), S("remotewm-core is not connected"), S("The layout was not saved"));
        if (done)
            done(false);
        return;
    }
    upsertWorkspace(layout, base, false, std::move(done));
}

void CoreBackend::deleteWorkspace(const QString& workspaceId) {
    if (!m_ready || !m_wsMap.count(bytesId(workspaceId)))
        return;
    v1::ClientToCore msg;
    msg.mutable_delete_workspace()->set_id(bytesId(workspaceId));
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("error"), S("Layout was not removed"), errorText(r.error()));
    });
}

void CoreBackend::upsertWorkspace(const remotewm::layout::WorkspaceLayout& layout, const std::string& variantOf,
                                  bool activate, std::function<void(bool)> done) {
    if (!m_ready) {
        emit notification(S("error"), S("remotewm-core is not connected"), S("The layout was not saved"));
        if (done)
            done(false);
        return;
    }
    const bool isVariant = !variantOf.empty();
    v1::ClientToCore msg;
    v1::Workspace* w = msg.mutable_upsert_workspace()->mutable_workspace();
    const std::string id = layout.id.value.toBytes();
    const auto existing = m_wsMap.find(id);
    if (existing != m_wsMap.end())
        *w = existing->second;  // keep the policy fields the shell does not edit
    w->set_id(id);
    if (isVariant) {
        w->set_variant_of(variantOf);
        w->set_name(layout.name);  // empty: core names it "<base> @ <topology>"
        w->set_slot(0);
    } else
        w->set_name(layout.name.empty() ? "Workspace" : layout.name);
    if (isVariant) {
    } else if (layout.directSlot)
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
        pt->clear_projection_id();
        if (t.projection) {  // bind the tile to the projection; core wants the real endpoint beside it
            const std::string pid = t.projection->value.toBytes();
            pt->set_projection_id(pid);
            if (const auto pit = m_projectionsById.find(pid); pit != m_projectionsById.end())
                pt->set_endpoint_id(pit->second.endpoint_id());
        }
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
    request(msg, [this, activate, name, slot, done = std::move(done)](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) {
            emit notification(S("error"), S("Layout was not saved"), errorText(r.error()));
            if (done)
                done(false);
            return;
        }
        if (done)
            done(true);
        if (activate)
            coreCommand("workspace.activate",
                        slot ? std::map<std::string, std::string>{{"slot", std::to_string(slot)}}
                             : std::map<std::string, std::string>{{"name", name}},
                        S("Activate workspace"));
    });
}

void CoreBackend::saveTopologyProfile(const remotewm::layout::TopologyProfile& profile) {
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
        pz->set_id(remotewm::layout::deterministicUuid("topology-zone:" + profile.id.toString() + ":" + z.display +
                                                       ":" + z.name)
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
        emit notification(S("error"), S("remotewm-core is not connected"), what + S(" was not sent"));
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
        else if (r.has_invoke_command() && !r.invoke_command().accepted() &&
                 !r.invoke_command().result().count("status"))  // a status (needs_confirmation, …) explains itself
            emit notification(S("warn"), what, S("remotewm-core did not accept the command"));
        if (extra)
            extra(r);
    });
    return true;
}

bool CoreBackend::invokeCommand(const QString& id, const QVariantMap& args) {
    // Commands name the endpoint row the shell means. A projection row is not an endpoint for core: its
    // session-scoped commands are answered here.
    const QString rowId = args.value(S("endpointId")).toString();
    const auto projection = m_projectionsById.find(bytesId(rowId));
    const bool isProjection = !rowId.isEmpty() && projection != m_projectionsById.end();
    auto endpointArg = [&]() -> std::map<std::string, std::string> {
        return rowId.isEmpty() ? std::map<std::string, std::string>{}
                               : std::map<std::string, std::string>{{"endpoint", rowId.toStdString()}};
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
        if (args.value(S("exact")).toBool())
            a["exact"] = "true";  // exactly the named workspace: no variant selection
        // Core connects (and wakes) what the workspace's tiles need and leaves the input focus at none (§11.1).
        // It answers with the family member it chose for the active topology (`workspace_id`: the variant, or
        // the base): follow that at once instead of waiting for workspace_changed.
        return coreCommand("workspace.activate", a, S("Activate workspace"), [this](const v1::Response& r) {
            if (r.error().code() != v1::ERROR_CODE_OK || !r.has_invoke_command())
                return;
            const auto& res = r.invoke_command().result();
            const auto it = res.find("workspace_id");
            if (it == res.end())
                return;
            const std::string chosen = bytesId(Q(it->second).left(64));
            if (!m_wsMap.count(chosen) || chosen == m_activeWorkspace)
                return;
            m_activeWorkspace = chosen;
            for (auto& [wid, w] : m_wsMap)
                w.set_active(wid == m_activeWorkspace);
            scheduleRebuild();
        });
    }
    if (id == S("session.wake") || id == S("session.connect") || id == S("session.reconnect") ||
        id == S("session.disconnect") || id == S("session.output.toggle")) {
        if (isProjection) {
            const std::string ref = rowId.toStdString();
            if (id == S("session.disconnect"))
                return coreCommand("projection.stop", {{"projection", ref}}, S("Stop projection"));
            if (id == S("session.connect") || id == S("session.reconnect"))  // a projection never reconnects on
                return invokeCommand(S("projection.publish"), {{S("projectionId"), rowId}});  // its own (§14.8)
            emit notification(S("warn"), id, S("Not supported for a projection"));
            return false;
        }
        static const QHash<QString, QString> what{{S("session.wake"), S("Wake")},
                                                  {S("session.connect"), S("Connect")},
                                                  {S("session.reconnect"), S("Reconnect")},
                                                  {S("session.disconnect"), S("Disconnect")},
                                                  {S("session.output.toggle"), S("Output")}};
        return coreCommand(id.toStdString(), endpointArg(), what.value(id));
    }

    if (id == S("audio.source") && !isProjection) {
        auto a = endpointArg();
        const auto window = args.value(S("window")).toString();
        if (window == S("desktop")) {
            a["window"] = "0";
        } else {
            quint64 number = 0;
            const auto session = resolveWindow(window, &number);
            if (!number || session.empty() || m_sessions.at(session).endpoint_id() != bytesId(rowId))
                return false;
            a["window"] = std::to_string(number);
        }
        return coreCommand("audio.source", a, S("Select playback source"));
    }
    // ---- audio (§17): core owns the policy; an endpoint that cannot play audio answers UNSUPPORTED ----
    if (id == S("audio.follow_focus") || id == S("audio.mute_all") || id == S("audio.pin.toggle") ||
        id == S("audio.mix.toggle") || id == S("audio.volume")) {
        std::map<std::string, std::string> a;
        QString what = id == S("audio.follow_focus") ? S("Audio follows focus")
                       : id == S("audio.mute_all")   ? S("Mute all remote audio")
                       : id == S("audio.mix.toggle") ? S("Mix audio")
                       : id == S("audio.volume")     ? S("Playback volume")
                                                     : S("Pin audio");
        if (id == S("audio.pin.toggle") || id == S("audio.mix.toggle") || id == S("audio.volume")) {
            if (isProjection) {
                emit notification(S("warn"), what, S("Not supported: Audio unavailable in this connection mode."));
                return false;
            }
            a = endpointArg();
            if (id == S("audio.volume"))
                a["percent"] = args.value(S("percent")).toString().toStdString();
            const QVariantMap row = endpoint(rowId);
            if (!rowId.isEmpty() && row.value(S("audioSupport")).toString() == S("unsupported")) {
                // Known before asking: say so in the endpoint's own words, do not pretend to pin.
                emit notification(S("warn"), what + S(": ") + row.value(S("name")).toString(),
                                  S("Not supported: ") + (row.value(S("audioDetail")).toString().isEmpty()
                                                              ? S("Audio unavailable in this connection mode.")
                                                              : row.value(S("audioDetail")).toString()));
                return false;
            }
        }
        if (id == S("audio.mute_all") && args.contains(S("state")))
            a["state"] = args.value(S("state")).toString().toStdString();
        return coreCommand(id.toStdString(), a, what, [this, id](const v1::Response& r) {
            if (r.error().code() != v1::ERROR_CODE_OK || !r.has_invoke_command())
                return;
            const auto& res = r.invoke_command().result();
            if (const auto m = res.find("mode"); m != res.end())
                m_audioMode = m->second;
            publishAudio();
            if (id == S("audio.mute_all"))
                emit notification(
                    S("info"), m_audioMode == "mute_all" ? S("All remote audio muted") : S("Remote audio unmuted"), {});
            else if (id == S("audio.follow_focus"))
                emit notification(S("info"), S("Audio follows focus"), {});
            else if (const auto p = res.find("pinned"); p != res.end())
                emit notification(S("info"), p->second == "true" ? S("Audio pinned") : S("Audio unpinned"), {});
        });
    }

    if (id == S("clipboard.clear"))
        return coreCommand("clipboard.clear", {}, S("Clear clipboard"), [this](const v1::Response& r) {
            if (r.error().code() == v1::ERROR_CODE_OK)
                clearClipboardHistory();
        });
    if (id == S("clipboard.history") || id == S("projection.inspect"))
        return coreCommand(id.toStdString(), {}, id);
    if (id == S("security.shield"))
        return coreCommand("security.shield",
                           {{"enabled", args.value(S("enabled"), !shielded()).toBool() ? "true" : "false"}},
                           S("Shield"));

    // ---- clipboard (§16): every transfer is an explicit action; crossing zones needs the user's yes ----
    if (id == S("clipboard.paste")) {
        pasteToFocused();
        return m_ready;
    }
    if (id == S("clipboard.copy_to_local")) {
        const auto offer = args.value(S("offer")).toString();
        if (!offer.isEmpty() &&
            std::none_of(m_clipboardHistory.begin(), m_clipboardHistory.end(),
                         [&](const QVariant& row) { return row.toMap().value(S("id")).toString() == offer; }))
            return false;
        fetchToLocalClipboard(false, QByteArray::fromHex(offer.toLatin1()).toStdString());
        return m_ready;
    }
    if (id == S("clipboard.offer.accept") || id == S("clipboard.offer.reject")) {
        if (m_confirmation.request_id() == 0)
            return false;
        resolveClipboardConfirmation(id == S("clipboard.offer.accept"));
        return true;
    }

    // ---- projections (UC-113) ----
    if (id == S("projection.publish")) {
        std::map<std::string, std::string> a;
        const QString existing = args.value(S("projectionId")).toString();
        if (!existing.isEmpty()) {
            a["projection"] = existing.toStdString();
            // Ready but inactive: attaching changes the endpoint's console. Never sent on a plain "publish
            // again" / reconnect; the inspector asks first and comes back with confirmed=true.
            const auto pit = m_projectionsById.find(bytesId(existing));
            if (pit != m_projectionsById.end() && pit->second.state() == v1::PROJECTION_STATE_READY &&
                pit->second.ready_but_inactive() && !args.value(S("confirmed")).toBool()) {
                emit notification(S("warn"), S("Confirmation needed"),
                                  S("Attaching this projection switches the desktop on the endpoint's own console. "
                                    "Open its inspector and confirm."));
                return false;
            }
        } else {
            if (rowId.isEmpty() || args.value(S("desktopId")).toString().isEmpty())
                return false;
            a["endpoint"] = rowId.toStdString();
            a["desktop"] = args.value(S("desktopId")).toString().toStdString();
            a["alias"] = args.value(S("name")).toString().trimmed().left(64).toStdString();
            const int w = args.value(S("width")).toInt(), h = args.value(S("height")).toInt();
            if (w >= 320 && h >= 200 && w <= 8192 && h <= 8192) {
                a["width"] = std::to_string(w);
                a["height"] = std::to_string(h);
            }
            if (args.value(S("viewOnly")).toBool())
                a["view_only"] = "true";
        }
        // Only ever set by the explicit confirmation step for a source that changes the endpoint's console.
        if (args.value(S("confirmed")).toBool())
            a["confirm"] = "true";
        return coreCommand("projection.publish", a, S("Publish as screen"), [this](const v1::Response& r) {
            if (r.error().code() == v1::ERROR_CODE_OK)
                emit notification(S("info"), S("Projection starting"),
                                  r.has_invoke_command() && r.invoke_command().result().count("alias")
                                      ? Q(r.invoke_command().result().at("alias")).left(64)
                                      : QString());
        });
    }
    if (id == S("projection.stop")) {
        QString ref = args.value(S("projectionId")).toString();
        if (ref.isEmpty() && isProjection)
            ref = rowId;
        if (ref.isEmpty())
            return false;
        // Closes the transport only: never destroy=true from here (§5.15 step 10).
        return coreCommand("projection.stop", {{"projection", ref.toStdString()}}, S("Stop projection"));
    }
    if (id == S("projection.remove")) {
        QString ref = args.value(S("projectionId")).toString();
        if (ref.isEmpty() && isProjection)
            ref = rowId;
        if (ref.isEmpty() || !m_ready)
            return false;
        v1::ClientToCore msg;
        msg.mutable_delete_projection()->set_id(bytesId(ref));
        request(msg, [this](const v1::Response& r) {
            if (r.error().code() != v1::ERROR_CODE_OK)
                emit notification(S("error"), S("Remove projection"), errorText(r.error()));
            else
                emit notification(S("info"), S("Projection removed"), S("The desktop on the endpoint is untouched"));
        });
        return true;
    }
    if (id == S("projection.focus"))
        return coreCommand("projection.focus", {{"projection", args.value(S("projectionId")).toString().toStdString()}},
                           S("Focus projection"));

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
            z->set_id(remotewm::ZoneId::generate().value.toBytes());
            z->set_name("main");
            z->mutable_rect()->set_width(1);
            z->mutable_rect()->set_height(1);
            auto* t = w->add_tiles();
            t->set_id(remotewm::TileId::generate().value.toBytes());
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

// ---------------- clipboard bridge (§16) ----------------
//
// controller -> remote:  a local copy is announced as a content-free offer (when the policy allows). Core then
//   asks for the text; that request is only *noted*. The text is read from QClipboard and handed to the broker
//   when, and only when, the user pastes (clipboard.paste) while the controller's item is the newest one. Where
//   it may go from the broker is core's trust-zone decision, with a confirmation when zones are crossed.
// remote -> controller:  never automatic. `clipboard.copy_to_local` asks the broker for its current item for this
//   computer's clipboard; a cross-zone answer comes back as a confirmation request first.

void CoreBackend::onLocalClipboardChanged() {
    auto* app = qobject_cast<QGuiApplication*>(QCoreApplication::instance());
    if (!app || m_settingClipboard)
        return;  // our own write (remote -> local) is not a local copy
    m_localOfferId.clear();
    m_localContentWanted = false;
    if (!m_ready || !m_offerLocalCopies || shielded())
        return;
    const QMimeData* mime = app->clipboard()->mimeData();
    if (!mime)
        return;
    if (mime->hasUrls()) {
        const auto urls = mime->urls();
        if (std::any_of(urls.begin(), urls.end(), [](const QUrl& u) { return u.isLocalFile(); }))
            return;
    }
    qsizetype size = 0;
    if (mime->hasText()) {
        m_localFormat = v1::CLIPBOARD_FORMAT_TEXT_UTF8;
        size = mime->text().toUtf8().size();
        if (size <= 0)
            return;
    } else if (mime->hasFormat(S("image/png")) || mime->hasImage()) {
        m_localFormat = v1::CLIPBOARD_FORMAT_IMAGE_PNG;
    } else if (mime->hasHtml()) {
        m_localFormat = v1::CLIPBOARD_FORMAT_HTML;
    } else
        return;
    m_localOfferId = remotewm::Uuid::generate().toBytes();
    v1::ClientToCore msg;
    auto* o = msg.mutable_clipboard_offer();
    o->set_offer_id(m_localOfferId);
    auto* f = o->add_formats();
    f->set_format(m_localFormat);
    f->set_size_bytes(static_cast<quint64>(size));
    o->set_total_size_bytes(static_cast<quint64>(size));
    o->set_monotonic_time_ns(remotewm::frame::monotonicNowNs());
    const std::string offered = m_localOfferId;
    request(msg, [this, offered](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK && offered == m_localOfferId) {
            m_localOfferId.clear();  // refused (too large, shielded): nothing local is on offer
            m_localContentWanted = false;
        }
    });
}

// Hands the local clipboard text to the broker if core is waiting for it. Only called from an explicit paste.
void CoreBackend::answerClipboardRequest(std::function<void(bool)> then) {
    auto* app = qobject_cast<QGuiApplication*>(QCoreApplication::instance());
    const bool controllerIsNewest = m_lastOffer.origin_session_id().empty() && m_lastOffer.origin_endpoint_id().empty();
    if (!app || !m_localContentWanted || m_localOfferId.empty() || !controllerIsNewest) {
        then(true);
        return;
    }
    v1::ClientToCore msg;
    auto* d = msg.mutable_clipboard_data();
    d->set_offer_id(m_localOfferId);
    d->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
    QByteArray text = app->clipboard()->text().toUtf8();
    d->set_data(text.constData(), static_cast<std::size_t>(text.size()));
    text.fill('\0');
    m_localContentWanted = false;
    request(msg, [this, then](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("warn"), S("Clipboard"), errorText(r.error()));
        then(r.error().code() == v1::ERROR_CODE_OK);
    });
    wipe(*d->mutable_data());
}

bool CoreBackend::pasteLocalOffer(const QString& window) {
    if (!m_ready || shielded() || !m_offerLocalCopies || m_localOfferId.empty() ||
        !m_lastOffer.origin_session_id().empty() || !m_lastOffer.origin_endpoint_id().empty())
        return false;
    pasteToFocused(window);
    return true;
}

void CoreBackend::pasteRichClipboard(const QString& window) {
    const auto offered = m_localOfferId;
    const auto format = m_localFormat;
    quint64 wid = 0;
    const auto session = window.isEmpty() ? m_focusSession : resolveWindow(window, &wid);
    if (shielded() || !m_offerLocalCopies || session.empty() || (!window.isEmpty() && !wid))
        return;
    const auto* mime = QGuiApplication::clipboard()->mimeData();
    if (!mime)
        return;
    QByteArray bytes;
    if (format == v1::CLIPBOARD_FORMAT_HTML) {
        bytes = mime->html().toUtf8();
    } else if (mime->hasFormat(S("image/png"))) {
        bytes = mime->data(S("image/png"));
    } else if (mime->hasImage()) {
        const auto image = qvariant_cast<QImage>(mime->imageData());
        QBuffer out(&bytes);
        if (image.sizeInBytes() <= (32 << 20) && out.open(QIODevice::WriteOnly) && !image.save(&out, "PNG"))
            bytes.clear();
    }
    if (offered != m_localOfferId || shielded() || !m_offerLocalCopies || !m_ready)
        return;
    if (bytes.isEmpty() || bytes.size() > (1 << 20)) {
        emit notification(S("warn"), S("Paste"), S("Choose a PNG or HTML item up to 1 MiB."));
        return;
    }
    v1::ClientToCore msg;
    auto* data = msg.mutable_clipboard_data();
    data->set_offer_id(offered);
    data->set_format(format);
    data->set_paste_session_id(session);
    data->set_paste_window_id(wid);
    data->set_data(bytes.constData(), static_cast<std::size_t>(bytes.size()));
    bytes.fill(0);
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("warn"), S("Paste"), errorText(r.error()));
    });
    wipe(*data->mutable_data());
}

void CoreBackend::pasteToFocused(const QString& window) {
    if (!m_ready) {
        emit notification(S("error"), S("remotewm-core is not connected"), S("Paste was not sent"));
        return;
    }
    if (!m_localOfferId.empty() && m_lastOffer.origin_session_id().empty() &&
        m_lastOffer.origin_endpoint_id().empty() &&
        (m_localFormat == v1::CLIPBOARD_FORMAT_IMAGE_PNG || m_localFormat == v1::CLIPBOARD_FORMAT_HTML))
        return pasteRichClipboard(window);
    answerClipboardRequest([this, window, offered = m_localOfferId](bool ok) {
        if (!ok)
            return;
        std::map<std::string, std::string> target;
        if (!window.isEmpty()) {
            quint64 wid = 0;
            const auto session = resolveWindow(window, &wid);
            if (session.empty() || !wid || offered != m_localOfferId)
                return;
            const auto id = remotewm::Uuid::fromBytes(session);
            if (!id)
                return;
            target["session"] = id->toString();
            target["window"] = std::to_string(wid);
            target["local_offer"] = QByteArray::fromStdString(offered).toHex().toStdString();
        }
        coreCommand("clipboard.paste", target, S("Paste"), [this](const v1::Response& r) {
            if (r.error().code() != v1::ERROR_CODE_OK || !r.has_invoke_command())
                return;
            const auto& res = r.invoke_command().result();
            const auto st = res.find("status");
            const QString status = st == res.end() ? QString() : Q(st->second);
            // needs_confirmation: the clipboard_confirmation event opens the prompt. fetching: core delivers (or
            // notifies) once the origin answered.
            if (status == S("fetching"))
                emit notification(S("info"), S("Clipboard"), S("Fetching the text from its origin…"));
            else if (!status.isEmpty() && !status.contains(S("deliver"), Qt::CaseInsensitive) &&
                     !status.contains(S("confirm"), Qt::CaseInsensitive))
                emit notification(S("warn"), S("Clipboard not pasted"), status.left(120));
        });
    });
}

void CoreBackend::fetchToLocalClipboard(bool confirmed, const std::string& offerId) {
    if (!m_ready) {
        emit notification(S("error"), S("remotewm-core is not connected"), S("Nothing was copied"));
        return;
    }
    v1::ClientToCore msg;
    auto* q = msg.mutable_clipboard_request();  // empty offer id = the broker's current item
    auto format = v1::CLIPBOARD_FORMAT_TEXT_UTF8;
    const auto key =
        QString::fromLatin1(QByteArray::fromStdString(offerId.empty() ? m_lastOffer.offer_id() : offerId).toHex());
    for (const auto& entry : m_clipboardHistory) {
        const auto row = entry.toMap();
        if (row.value(S("id")) != key)
            continue;
        if (row.value(S("format")) == S("PNG"))
            format = v1::CLIPBOARD_FORMAT_IMAGE_PNG;
        if (row.value(S("format")) == S("HTML"))
            format = v1::CLIPBOARD_FORMAT_HTML;
        break;
    }
    q->set_format(format);
    q->set_max_bytes(format == v1::CLIPBOARD_FORMAT_TEXT_UTF8 ? (8u << 20) : (1u << 20));
    q->set_offer_id(offerId);
    q->set_confirmed(confirmed);
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) {
            // A cross-zone item: core raised a confirmation (shown by the clipboard_confirmation event).
            if (r.error().code() == v1::ERROR_CODE_PERMISSION_DENIED &&
                r.error().message().find("needs_confirmation") != std::string::npos)
                return;
            emit notification(S("warn"), S("Clipboard not copied to this computer"), errorText(r.error()));
            return;
        }
        auto* app = qobject_cast<QGuiApplication*>(QCoreApplication::instance());
        if (!app || shielded() || !r.has_clipboard_data())
            return;
        const auto& item = r.clipboard_data();
        if (item.format() == v1::CLIPBOARD_FORMAT_IMAGE_PNG || item.format() == v1::CLIPBOARD_FORMAT_HTML) {
            if (item.data().empty() || item.data().size() > (1u << 20))
                return;
            // Advertise the original bytes. Never render HTML or decode remote image data in this UI.
            auto* mime = new QMimeData;
            mime->setData(item.format() == v1::CLIPBOARD_FORMAT_IMAGE_PNG ? S("image/png") : S("text/html"),
                          QByteArray::fromStdString(item.data()));
            m_settingClipboard = true;
            app->clipboard()->setMimeData(mime);
            m_settingClipboard = false;
            m_localOfferId.clear();
            m_localContentWanted = false;
            emit notification(S("success"), S("Copied to this computer's clipboard"),
                              S("%1 bytes").arg(item.data().size()));
            return;
        }
        QString text = QString::fromUtf8(r.clipboard_data().data().data(),
                                         static_cast<qsizetype>(r.clipboard_data().data().size()));
        m_settingClipboard = true;
        app->clipboard()->setText(text);
        m_settingClipboard = false;
        m_localOfferId.clear();  // what is in the local clipboard now came from the broker: never offered back
        m_localContentWanted = false;
        const qsizetype n = text.size();
        text.fill(QChar(0));
        emit notification(S("success"), S("Copied to this computer's clipboard"), S("%1 characters").arg(n));
    });
}

void CoreBackend::resolveClipboardConfirmation(bool allow) {
    const quint64 id = m_confirmation.request_id();
    const bool toController = m_confirmation.target_session_id().empty() && m_confirmation.target_endpoint_id().empty();
    m_confirmation.Clear();
    m_confirmationTimer.stop();
    setClipboardOffer({});
    coreCommand("clipboard.confirm", {{"request", std::to_string(id)}, {"allow", allow ? "true" : "false"}},
                S("Clipboard confirmation"), [this, allow, toController](const v1::Response& r) {
                    if (r.error().code() != v1::ERROR_CODE_OK)
                        return;
                    if (!allow)
                        emit notification(S("info"), S("Clipboard transfer blocked"), {});
                    else if (toController) {
                        // A new offer can arrive while the prompt is open. Never substitute the latest item.
                        const auto& result = r.invoke_command().result();
                        auto it = result.find("offer_id");
                        if (it == result.end() || it->second.size() != 32) {
                            emit notification(S("warn"), S("Copy requires an updated core"), {});
                            return;
                        }
                        const auto offer = QByteArray::fromHex(QByteArray::fromStdString(it->second));
                        if (!shielded() && offer.size() == 16)
                            fetchToLocalClipboard(true, offer.toStdString());
                    } else
                        emit notification(S("success"), S("Clipboard transfer allowed once"), {});
                });
}

// ---------------- virtual desktops, companions ----------------

void CoreBackend::refreshVirtualDesktops(const QString& endpointId, bool refresh) {
    const std::string ep = bytesId(endpointId);
    if (!m_ready || !m_epMap.count(ep))
        return;
    Desktops& d = m_desktops[ep];
    if (d.pending || (d.queried && !refresh))
        return;
    d.pending = true;
    scheduleRebuild();
    v1::ClientToCore msg;
    msg.mutable_list_virtual_desktops()->set_endpoint_id(ep);
    msg.mutable_list_virtual_desktops()->set_refresh(refresh);
    request(msg, [this, ep](const v1::Response& r) {
        Desktops& out = m_desktops[ep];
        out.pending = false;
        out.queried = true;
        out.desktops.clear();
        out.status.Clear();
        if (r.error().code() != v1::ERROR_CODE_OK || !r.has_list_virtual_desktops()) {
            out.status.mutable_error()->set_code(r.error().code() != v1::ERROR_CODE_OK ? r.error().code()
                                                                                       : v1::ERROR_CODE_INTERNAL);
            out.status.mutable_error()->set_message(r.error().message());
        } else {
            const auto& l = r.list_virtual_desktops();
            for (const auto& e : l.endpoints())
                if (e.endpoint_id() == ep)
                    out.status = e;
            for (const auto& d2 : l.desktops())
                if ((d2.endpoint_id().empty() || d2.endpoint_id() == ep) && out.desktops.size() < 64)
                    out.desktops.push_back(d2);
        }
        scheduleRebuild();
    });
}

void CoreBackend::refreshCompanions() {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    msg.mutable_list_relays();
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK || !r.has_list_relays())
            return;
        m_relays.assign(r.list_relays().relays().begin(), r.list_relays().relays().end());
        QVariantList rows;
        for (const auto& c : m_relays) {
            QStringList scopes;
            for (const auto& s : c.scopes())
                scopes << Q(s).left(48);
            rows.push_back(QVariantMap{{S("id"), hexId(c.id())},
                                       {S("name"), Q(c.name()).left(64)},
                                       {S("address"), Q(c.address()).left(128)},
                                       {S("fingerprint"), Q(c.fingerprint_sha256()).left(128)},
                                       {S("companionName"), Q(c.companion_name()).left(64)},
                                       {S("scopes"), scopes}});
        }
        setCompanions(rows);
        scheduleRebuild();
    });
}

// The one-time code goes straight into the request (sent with sendSensitive, see request()) and every copy this
// function can reach is wiped; it is never stored, logged or echoed back in enrolState.
void CoreBackend::enrolCompanion(const QVariantMap& spec, const QString& code) {
    const QString name = spec.value(S("name")).toString().trimmed().left(64);
    const QString address = spec.value(S("address")).toString().trimmed();
    static const QRegularExpression addrRe(S("^[A-Za-z0-9_.\\-\\[\\]:]{1,260}$"));
    QString problem;
    if (!m_ready)
        problem = S("remotewm-core is not connected");
    else if (!addrRe.match(address).hasMatch())
        problem = S("Address must be host or host:port");
    else if (code.trimmed().isEmpty())
        problem = S("Enter the one-time code shown by `remotewm-companion enrol-code`");
    else if (code.size() > 256)
        problem = S("That is not an enrolment code");
    if (!problem.isEmpty()) {
        setEnrolState({{S("state"), S("failed")}, {S("message"), problem}});
        return;
    }
    v1::ClientToCore msg;
    auto* en = msg.mutable_relay_enrol();
    en->set_name(name.toStdString());
    en->set_address(address.toStdString());
    QStringList wanted;
    for (const QVariant& s : spec.value(S("scopes")).toList()) {
        const QString scope = s.toString();
        static const QSet<QString> known{S("health"), S("projection"), S("seamless"), S("stream"), S("relay.wake")};
        if (known.contains(scope)) {
            en->add_scopes(scope.toStdString());
            wanted << scope;
        }
    }
    {
        QByteArray utf8 = code.trimmed().toUtf8();
        en->mutable_code()->set_secret(utf8.constData(), static_cast<std::size_t>(utf8.size()));
        en->mutable_code()->set_sensitive(true);
        utf8.fill('\0');
    }
    const std::string endpointId = bytesId(spec.value(S("endpointId")).toString());
    setEnrolState({{S("state"), S("busy")}, {S("message"), S("Proving the code to ") + address + S("…")}});
    request(msg, [this, endpointId, address](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK || !r.has_relay_enrol()) {
            setEnrolState({{S("state"), S("failed")}, {S("message"), errorText(r.error())}});
            return;
        }
        const auto& relay = r.relay_enrol().relay();
        QStringList missing, granted;
        for (const auto& m : r.relay_enrol().missing_scopes())
            missing << Q(m).left(48);
        for (const auto& g : relay.scopes())
            granted << Q(g).left(48);
        QString message = S("Enrolled %1 · pinned certificate %2…")
                              .arg(Q(relay.name()).left(64), Q(relay.fingerprint_sha256()).left(16));
        if (!missing.isEmpty())
            message += S(" · the code did NOT grant: ") + missing.join(S(", "));
        setEnrolState({{S("state"), S("ok")},
                       {S("message"), message},
                       {S("missingScopes"), missing},
                       {S("grantedScopes"), granted},
                       {S("companionId"), hexId(relay.id())}});
        emit notification(missing.isEmpty() ? S("success") : S("warn"), S("Companion enrolled"), message);
        refreshCompanions();
        // "This companion runs on that endpoint": projection and the seamless tunnel then go through it.
        if (const auto eit = m_epMap.find(endpointId); eit != m_epMap.end()) {
            v1::ClientToCore up;
            v1::Endpoint* e = up.mutable_upsert_endpoint()->mutable_endpoint();
            *e = eit->second;
            e->clear_status();
            e->set_companion_id(relay.id());
            request(up, [this, endpointId](const v1::Response& ur) {
                if (ur.error().code() != v1::ERROR_CODE_OK) {
                    emit notification(S("warn"), S("Companion not associated with the endpoint"),
                                      errorText(ur.error()));
                    return;
                }
                m_desktops.erase(endpointId);
                refreshVirtualDesktops(hexId(endpointId), true);
            });
        }
    });
    wipe(*en->mutable_code()->mutable_secret());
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

// The events below were already routed by remotewm::input::InputRouter (target, pressed-state tracking, modifier
// profile); this is only the wire encoding (design §23.3).
void CoreBackend::sendKey(const remotewm::SessionId& session, const remotewm::input::KeyEvent& ev, quint64 windowId) {
    const std::string sid = session.value.toBytes();
    if (!m_sessions.count(sid) || shielded())
        return;
    if (ev.usage == remotewm::input::kNoUsage && ev.unicode == 0)
        return;  // no identity at all: do not guess a key
    v1::ClientToCore msg;
    auto* k = msg.mutable_input()->mutable_keyboard();
    k->set_session_id(sid);
    k->set_sequence(++m_inputSequence);
    k->set_monotonic_time_ns(remotewm::frame::monotonicNowNs());  // CLOCK_MONOTONIC: core's routing-latency metric
    k->set_physical_usage(ev.usage);
    k->set_platform_scancode(ev.platformScancode);
    // A modifier is a key event of its own (its HID usage, press and release), never text; what it does to the
    // following keys is `active_modifiers` on them.
    const bool modifierKey = ev.usage >= remotewm::input::key::LeftCtrl && ev.usage <= remotewm::input::key::RightGui;
    if (!modifierKey && ev.unicode >= 0x20 && ev.unicode != 0x7f && ev.unicode <= 0x10FFFF)
        k->set_unicode_scalar(ev.unicode);
    k->set_pressed(ev.pressed);
    k->set_repeat(ev.repeat);
    k->set_active_modifiers(ev.modifiers);  // remotewm::input::Mod bits equal ModifierMask bits
    k->set_preference(ev.usage == remotewm::input::kNoUsage ? v1::INPUT_ENCODING_PREFERENCE_UNICODE
                                                            : v1::INPUT_ENCODING_PREFERENCE_PHYSICAL);
    k->set_window_id(windowId);
    if (windowId != 0) {
        // A seamless window with its own stream gets keys through the agent, which injects keysyms: the symbol
        // the key produces (Shift+. is '>'), like RFB. The release names the keysym its press named, whatever the
        // modifiers are by then.
        const auto held = std::make_pair(sid, ev.usage);
        std::uint32_t keysym = 0;
        if (!ev.pressed && ev.usage != remotewm::input::kNoUsage)
            if (const auto it = m_windowKeysyms.find(held); it != m_windowKeysyms.end()) {
                keysym = it->second;
                m_windowKeysyms.erase(it);
            }
        if (keysym == 0)
            keysym = remotewm::input::usageToKeysym(ev.usage);  // non-printable keys and modifiers
        if (keysym == 0 && ev.unicode >= 0x20 && ev.unicode != 0x7f)
            keysym = remotewm::input::unicodeToKeysym(ev.unicode);
        if (keysym == 0)  // no text (Ctrl / Alt chord, or a release without its press): the key's base character
            if (const char32_t base = remotewm::input::usLayoutChar(ev.usage, false))
                keysym = remotewm::input::unicodeToKeysym(base);
        if (ev.pressed && ev.usage != remotewm::input::kNoUsage && keysym != 0) {
            if (m_windowKeysyms.size() > 256)
                m_windowKeysyms.clear();
            m_windowKeysyms[held] = keysym;
        }
        k->set_keysym(keysym);
    }
    fire(msg);
}

void CoreBackend::sendPointer(const remotewm::SessionId& session, const remotewm::input::PointerEvent& ev,
                              quint32 buttons, quint64 windowId, const QString& surfaceId) {
    using remotewm::input::PointerButton;
    const std::string sid = session.value.toBytes();
    if (!m_sessions.count(sid) || shielded())
        return;
    v1::ClientToCore msg;
    auto* p = msg.mutable_input()->mutable_pointer();
    p->set_session_id(sid);
    p->set_sequence(++m_inputSequence);
    p->set_monotonic_time_ns(remotewm::frame::monotonicNowNs());
    if (ev.dx != 0 || ev.dy != 0) {
        p->set_relative(true);
        p->set_dx(std::clamp(ev.dx, -32768, 32767));
        p->set_dy(std::clamp(ev.dy, -32768, 32767));
    } else {
        p->set_x(std::clamp(ev.x, 0, 65535));
        p->set_y(std::clamp(ev.y, 0, 65535));
    }
    quint32 mask = 0;
    if (buttons & remotewm::input::buttonBit(PointerButton::Left))
        mask |= v1::POINTER_BUTTON_MASK_LEFT;
    if (buttons & remotewm::input::buttonBit(PointerButton::Right))
        mask |= v1::POINTER_BUTTON_MASK_RIGHT;
    if (buttons & remotewm::input::buttonBit(PointerButton::Middle))
        mask |= v1::POINTER_BUTTON_MASK_MIDDLE;
    if (buttons & remotewm::input::buttonBit(PointerButton::Back))
        mask |= v1::POINTER_BUTTON_MASK_BACK;
    if (buttons & remotewm::input::buttonBit(PointerButton::Forward))
        mask |= v1::POINTER_BUTTON_MASK_FORWARD;
    p->set_buttons(mask);
    if (ev.kind == remotewm::input::PointerEvent::Kind::Wheel) {
        p->set_wheel_delta_x(std::clamp(ev.wheelX, -12000, 12000));
        p->set_wheel_delta_y(std::clamp(ev.wheelY, -12000, 12000));
    }
    p->set_window_id(windowId);
    if (!surfaceId.isEmpty() && surfaceId.startsWith(S("surface:"))) {
        const std::string surface = bytesId(surfaceId.mid(8));
        // Surface-local pixels, always. Window input is never rerouted to the session's desktop from here: when
        // the agent cannot inject (observer: another controller owns input) core drops it and says so.
        p->set_surface_id(surface);
    }
    fire(msg);
}

void CoreBackend::releaseAllInput(const remotewm::SessionId& session) {
    const std::string sid = session.value.toBytes();
    if (!m_sessions.count(sid))
        return;
    v1::ClientToCore msg;
    msg.mutable_input()->mutable_release_all()->set_session_id(sid);
    fire(msg);
}

// ---------------- endpoints and credentials ----------------

QVariantMap CoreBackend::endpointSpec(const QString& endpointId) const {
    const auto it = m_epMap.find(bytesId(endpointId));
    if (it == m_epMap.end())
        return {};
    const v1::Endpoint& e = it->second;
    const v1::ConnectionProfile* p = nullptr;
    for (const auto& c : e.profiles())
        if (!p || c.is_default())
            p = &c;
    return {{S("id"), hexId(e.id())},
            {S("name"), Q(e.display_name())},
            {S("hostView"), hostView(e)},
            {S("clipboard"),
             std::find(e.tags().begin(), e.tags().end(), "remotewm:clipboard") != e.tags().end() ? S("on") : S("off")},
            {S("protocol"), !p && !e.companion_id().empty()          ? S("Host")
                            : p && p->protocol() == v1::PROTOCOL_VNC ? S("VNC")
                                                                     : S("RDP")},
            {S("host"), p && !p->host().empty() ? Q(p->host()) : (e.addresses_size() ? Q(e.addresses(0)) : QString())},
            {S("port"), p ? static_cast<int>(p->port()) : 0},
            {S("username"), p ? Q(p->username()) : QString()},
            {S("sessionMode"),
             p && p->session_mode() != v1::SESSION_MODE_SESSION && p->session_mode() != v1::SESSION_MODE_UNKNOWN
                 ? S("console")
                 : S("session")},
            {S("wolMac"), Q(e.wake_on_lan().mac_address())},
            {S("trustZone"), e.trust_zone() == v1::TRUST_ZONE_RESTRICTED ? S("production")
                             : e.trust_zone() == v1::TRUST_ZONE_PERSONAL ? S("personal")
                                                                         : S("work")},
            {S("driveRedirection"), !p                                                                ? S("off")
                                    : p->drive_redirection() == v1::DRIVE_REDIRECTION_MODE_READ_ONLY  ? S("ro")
                                    : p->drive_redirection() == v1::DRIVE_REDIRECTION_MODE_READ_WRITE ? S("rw")
                                                                                                      : S("off")},
            {S("gatewayHost"), p ? Q(p->gateway_host()) : QString()},
            {S("gatewayPort"), p ? static_cast<int>(p->gateway_port()) : 0},
            {S("gatewayUsername"), p ? Q(p->gateway_username()) : QString()},
            {S("gatewayDomain"), p ? Q(p->gateway_domain()) : QString()},
            {S("companionId"), hexId(e.companion_id())},
            {S("allowUnencrypted"), p && p->security().level() == v1::SECURITY_LEVEL_ALLOW_UNENCRYPTED},
            {S("hasCredential"), p && !p->credential_id().empty()},
            {S("hasGatewayCredential"), p && !p->gateway_credential_id().empty()}};
}

QString CoreBackend::addEndpoint(const QVariantMap& spec) {
    const QString name = spec.value(S("name")).toString().trimmed().left(64),
                  host = spec.value(S("host")).toString().trimmed();
    const QString proto = spec.value(S("protocol")).toString(), mac = spec.value(S("wolMac")).toString().trimmed();
    const int port = spec.value(S("port")).toInt();
    const QString gwHost = spec.value(S("gatewayHost")).toString().trimmed();
    const int gwPort = spec.value(S("gatewayPort")).toInt();
    const QString drive = spec.value(S("driveRedirection"), S("off")).toString();
    const QString editId = spec.value(S("id")).toString();
    const auto existing = editId.isEmpty() ? m_epMap.end() : m_epMap.find(bytesId(editId));
    const bool edit = existing != m_epMap.end();
    const bool nativeHost = proto == S("Host");
    const auto view = spec.value(S("hostView"), S("apps")).toString();
    const auto relayId = bytesId(spec.value(S("companionId")).toString());
    const auto relay = std::find_if(m_relays.begin(), m_relays.end(), [&](const auto& r) { return r.id() == relayId; });
    const auto granted = [&](const char* scope) {
        return relay != m_relays.end() &&
               std::find(relay->scopes().begin(), relay->scopes().end(), scope) != relay->scopes().end();
    };
    static const QRegularExpression hostRe(S("^[A-Za-z0-9_.:\\-\\[\\]]{1,253}$")),
        macRe(S("^([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}$"));
    QString problem;
    if (!m_ready)
        problem = S("remotewm-core is not connected");
    else if (!editId.isEmpty() && !edit)
        problem = S("That endpoint no longer exists");
    else if (name.isEmpty())
        problem = S("Name is required");
    else if (nativeHost && edit && existing->second.profiles_size())
        problem = S("Add a separate Host to keep existing connection profiles");
    else if (nativeHost && view != S("apps") && view != S("desktop") && view != S("both"))
        problem = S("Select a Host view");
    else if (nativeHost && view != S("desktop") && !granted("seamless"))
        problem = S("Enrol a Host with the seamless scope for application windows");
    else if (nativeHost && view != S("apps") && !granted("stream"))
        problem = S("Enrol a Host with the stream scope for desktop sharing");
    else if (!nativeHost && !hostRe.match(host).hasMatch())
        problem = S("Host must be a DNS name or IP address");
    else if (!nativeHost && proto != S("RDP") && proto != S("VNC"))
        problem = S("Choose RDP, VNC or RemoteWM Host");
    else if (!nativeHost && (port < 1 || port > 65535))
        problem = S("Port must be 1–65535");
    else if (!mac.isEmpty() && !macRe.match(mac).hasMatch())
        problem = S("Wake-on-LAN MAC must look like 00:11:22:33:44:55");
    else if (!gwHost.isEmpty() && !hostRe.match(gwHost).hasMatch())
        problem = S("Gateway must be a DNS name or IP address");
    else if (!gwHost.isEmpty() && (gwPort < 0 || gwPort > 65535))
        problem = S("Gateway port must be 1–65535 (empty = 443)");
    else if (proto != S("RDP") && (!gwHost.isEmpty() || drive != S("off")))
        problem = S("Gateway and drive redirection are RDP features");
    else if (drive != S("off") && drive != S("ro") && drive != S("rw"))
        problem = S("Drive redirection must be off, read-only or read-write");
    if (!problem.isEmpty()) {
        emit notification(S("error"), edit ? S("Cannot save endpoint") : S("Cannot add endpoint"), problem);
        return {};
    }
    const QString zone = spec.value(S("trustZone")).toString();
    PendingEndpoint pending;
    pending.edit = edit;
    pending.vnc = proto == S("VNC");
    pending.username = spec.value(S("username")).toString().left(128).toStdString();
    pending.gatewayUsername = spec.value(S("gatewayUsername")).toString().left(128).toStdString();
    v1::Endpoint& e = pending.endpoint;
    if (edit) {
        e = existing->second;  // keep slot, colour, companion, tags, the profile's policies and credential link
        e.clear_status();
    }
    e.set_display_name(name.toStdString());
    if (!edit)
        e.set_alias(name.toLower().remove(QRegularExpression(S("[^a-z0-9_-]"))).left(32).toStdString());
    e.set_trust_zone(zone == S("production") ? v1::TRUST_ZONE_RESTRICTED
                     : zone == S("personal") ? v1::TRUST_ZONE_PERSONAL
                                             : v1::TRUST_ZONE_WORK);
    e.clear_addresses();
    if (!nativeHost)
        e.add_addresses(host.toStdString());
    else {
        e.add_addresses(relay->address());
        for (int i = e.tags_size() - 1; i >= 0; --i)
            if (e.tags(i).starts_with("remotewm:view=") || e.tags(i) == "remotewm:clipboard")
                e.mutable_tags()->DeleteSubrange(i, 1);
        e.add_tags("remotewm:view=" + view.toStdString());
        if (view != S("desktop") &&
            newEndpointClipboardDirection(spec.value(S("clipboard"), m_newEndpointClipboard).toString(), zone) ==
                v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL)
            e.add_tags("remotewm:clipboard");
    }
    if (!mac.isEmpty())
        e.mutable_wake_on_lan()->set_mac_address(
            mac.toLower().replace(QLatin1Char('-'), QLatin1Char(':')).toStdString());
    else if (edit)
        e.mutable_wake_on_lan()->clear_mac_address();
    if (spec.contains(S("companionId"))) {
        const std::string companion = bytesId(spec.value(S("companionId")).toString());
        bool known = companion.empty();
        for (const auto& r : m_relays)
            known = known || r.id() == companion;
        if (known)
            e.set_companion_id(companion);
    }
    if (!nativeHost) {
        v1::ConnectionProfile* p = nullptr;
        for (auto& c : *e.mutable_profiles())
            if (!p || c.is_default())
                p = &c;
        if (!p) {
            p = e.add_profiles();
            p->set_name("default");
        }
        p->set_protocol(pending.vnc ? v1::PROTOCOL_VNC : v1::PROTOCOL_RDP);
        p->set_host(host.toStdString());
        p->set_port(static_cast<quint32>(port));
        const bool console = spec.value(S("sessionMode")).toString() == S("console");
        // Keep a current-session-share profile as it is when the dialog still says "console".
        if (!(edit && console && p->session_mode() == v1::SESSION_MODE_CURRENT_SESSION_SHARE))
            p->set_session_mode(console ? v1::SESSION_MODE_CONSOLE_MIRROR : v1::SESSION_MODE_SESSION);
        p->set_username(pending.username);
        p->set_is_default(true);
        // VNC without encryption (classic VNC auth, or Apple auth to a Mac, which protects only the password): an
        // explicit opt-in. The VNC worker refuses non-encrypting auth off loopback unless the level says so.
        if (pending.vnc) {
            const bool allow = spec.value(S("allowUnencrypted")).toBool();
            p->mutable_security()->set_require_encryption(!allow);
            p->mutable_security()->set_allow_legacy_vnc_auth(allow);
            p->mutable_security()->set_level(allow ? v1::SECURITY_LEVEL_ALLOW_UNENCRYPTED
                                                   : v1::SECURITY_LEVEL_UNSPECIFIED);
            if (allow)
                (*p->mutable_protocol_options())["allow_unencrypted"] = "true";
            else
                p->mutable_protocol_options()->erase("allow_unencrypted");
        }
        // RDP Gateway (UC-110) and drive redirection (§16.6). The gateway has its own user and its own credential.
        p->set_gateway_host(gwHost.toStdString());
        p->set_gateway_port(gwHost.isEmpty() ? 0u : static_cast<quint32>(gwPort > 0 ? gwPort : 443));
        p->set_gateway_username(gwHost.isEmpty() ? std::string() : pending.gatewayUsername);
        p->set_gateway_domain(gwHost.isEmpty() ? std::string()
                                               : spec.value(S("gatewayDomain")).toString().left(128).toStdString());
        if (gwHost.isEmpty())
            p->clear_gateway_credential_id();
        p->set_drive_redirection(drive == S("rw")   ? v1::DRIVE_REDIRECTION_MODE_READ_WRITE
                                 : drive == S("ro") ? v1::DRIVE_REDIRECTION_MODE_READ_ONLY
                                                    : v1::DRIVE_REDIRECTION_MODE_OFF);
        // Clipboard channel of a new endpoint (the setup's "clipboard default"); an edit keeps what the profile has.
        // The trust-zone matrix still decides every transfer, and nothing crosses without an explicit paste / copy.
        if (!edit) {
            const QString policy = spec.value(S("clipboard"), m_newEndpointClipboard).toString();
            p->mutable_clipboard_policy()->set_direction(
                static_cast<v1::ClipboardDirection>(newEndpointClipboardDirection(policy, zone)));
            p->mutable_clipboard_policy()->set_allow_text(true);
        }
    }
    const QString requestId = S("add-%1").arg(m_nextRequest);
    m_pendingEndpoints.insert(requestId, std::move(pending));
    v1::ClientToCore msg;
    *msg.mutable_upsert_endpoint()->mutable_endpoint() = m_pendingEndpoints[requestId].endpoint;
    request(msg, [this, requestId, name, edit, nativeHost](const v1::Response& r) {
        auto it = m_pendingEndpoints.find(requestId);
        if (it == m_pendingEndpoints.end())
            return;
        if (r.error().code() != v1::ERROR_CODE_OK || !r.has_upsert_endpoint()) {
            wipe(it->secret);
            wipe(it->gatewaySecret);
            m_pendingEndpoints.erase(it);
            emit notification(S("error"), edit ? S("Endpoint was not saved") : S("Endpoint was not added"),
                              errorText(r.error()));
            return;
        }
        it->endpoint = r.upsert_endpoint().endpoint();
        it->endpointId = it->endpoint.id();
        const auto& prof = it->endpoint.profiles_size() ? it->endpoint.profiles(0) : v1::ConnectionProfile();
        QString note = name;
        if (prof.drive_redirection() == v1::DRIVE_REDIRECTION_MODE_READ_WRITE &&
            it->endpoint.trust_zone() == v1::TRUST_ZONE_RESTRICTED)
            note += S(" · drive is read-only in the production zone");
        emit notification(S("success"), edit ? S("Endpoint saved") : S("Endpoint added"), note);
        const auto endpointId = it->endpointId;
        finishEndpointCredential(requestId);
        if (nativeHost && !edit)
            coreCommand("session.connect", {{"endpoint", hexId(endpointId).toStdString()}}, S("Connect"));
    });
    return requestId;
}

void CoreBackend::prepareVault() {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    msg.mutable_unlock_vault();  // no passphrase: the Secret Service sealer opens the vault through the wallet
    request(msg, [this](const v1::Response& r) {
        const auto code = r.error().code();
        if (code != v1::ERROR_CODE_OK && code != v1::ERROR_CODE_UNSUPPORTED)  // unsupported: another sealer
            emit notification(S("warn"), S("Credential vault locked"), errorText(r.error()));
    });
}

int CoreBackend::newEndpointClipboardDirection(const QString& policy, const QString& zone) {
    if (policy == S("off"))
        return v1::CLIPBOARD_DIRECTION_DISABLED;
    if (policy == S("on"))
        return v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
    // "zone" (default): Personal and Work both ways, Production off until enabled for that endpoint.
    return zone == S("production") ? v1::CLIPBOARD_DIRECTION_DISABLED : v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
}

// requestId        : the endpoint's password (empty = none given / keep the stored one)
// requestId#gateway: the gateway password; must be submitted before the endpoint's own.
void CoreBackend::submitSecret(const QString& requestId, const QString& secret) {
    const bool gateway = requestId.endsWith(S("#gateway"));
    auto it = m_pendingEndpoints.find(gateway ? requestId.chopped(8) : requestId);
    if (it == m_pendingEndpoints.end())
        return;
    if (gateway) {
        it->gatewaySecret = secret.toStdString();
        return;
    }
    it->secret = secret.toStdString();
    it->haveSecret = true;
    finishEndpointCredential(requestId);
}

void CoreBackend::finishEndpointCredential(const QString& requestId) {
    auto it = m_pendingEndpoints.find(requestId);
    if (it == m_pendingEndpoints.end() || !it->haveSecret || it->endpointId.empty())
        return;
    // Up to two credentials: the endpoint's and the gateway's. Each goes to the vault once (SetCredential, sent
    // with sendSensitive) and is then referenced from the profile; nothing is kept here.
    struct Store {
        std::string secret, username, name;
        v1::CredentialKind kind;
        bool gateway;
    };
    auto stores = std::make_shared<std::vector<Store>>();
    if (!it->secret.empty())
        stores->push_back({it->secret, it->username, it->endpoint.display_name(),
                           it->vnc ? v1::CREDENTIAL_KIND_VNC_PASSWORD : v1::CREDENTIAL_KIND_PASSWORD, false});
    if (!it->gatewaySecret.empty() && it->endpoint.profiles_size() && !it->endpoint.profiles(0).gateway_host().empty())
        stores->push_back({it->gatewaySecret, it->gatewayUsername.empty() ? it->username : it->gatewayUsername,
                           it->endpoint.display_name() + " (gateway)", v1::CREDENTIAL_KIND_PASSWORD, true});
    wipe(it->secret);
    wipe(it->gatewaySecret);
    const auto endpoint = std::make_shared<v1::Endpoint>(it->endpoint);
    m_pendingEndpoints.erase(it);
    if (stores->empty())
        return;  // no password given: core prompts on connect (new endpoint) or keeps the stored one (edit)
    endpoint->clear_status();
    auto remaining = std::make_shared<int>(static_cast<int>(stores->size()));
    for (Store& st : *stores) {
        v1::ClientToCore msg;
        auto* sc = msg.mutable_set_credential();
        sc->mutable_credential()->set_name(st.name);
        sc->mutable_credential()->set_username(st.username);
        sc->mutable_credential()->set_kind(st.kind);
        sc->mutable_credential()->add_allowed_endpoint_ids(endpoint->id());
        sc->mutable_secret()->set_secret(st.secret);
        sc->mutable_secret()->set_sensitive(true);
        sc->set_remember(true);
        wipe(st.secret);
        const bool gateway = st.gateway;
        request(msg, [this, endpoint, remaining, gateway](const v1::Response& r) {
            if (r.error().code() != v1::ERROR_CODE_OK || !r.has_set_credential())
                emit notification(S("error"),
                                  gateway ? S("Gateway credential was not stored") : S("Credential was not stored"),
                                  errorText(r.error()));
            else if (endpoint->profiles_size() > 0) {
                if (gateway)
                    endpoint->mutable_profiles(0)->set_gateway_credential_id(r.set_credential().credential().id());
                else
                    endpoint->mutable_profiles(0)->set_credential_id(r.set_credential().credential().id());
            }
            if (--*remaining > 0)
                return;
            v1::ClientToCore link;  // reference the credential(s) from the endpoint's default profile
            *link.mutable_upsert_endpoint()->mutable_endpoint() = *endpoint;
            request(link, [this](const v1::Response& lr) {
                if (lr.error().code() != v1::ERROR_CODE_OK)
                    emit notification(S("warn"), S("Credential stored but not linked"), errorText(lr.error()));
            });
        });
        // The serialised request held a copy of the secret (wiped by sendSensitive); scrub ours.
        wipe(*sc->mutable_secret()->mutable_secret());
    }
}

// ---------------- seamless windows ----------------

bool CoreBackend::openWebLink(const QString& sessionId, const QByteArray& url) {
    const auto id = bytesId(sessionId);
    if (!m_ready || shielded() || !m_sessions.contains(id) || !m_sessions.at(id).web_links_ready())
        return false;
    v1::ClientToCore msg;
    auto* request = msg.mutable_open_web_link();
    request->set_session_id(id);
    request->set_url(url.toStdString());
    const auto sent = m_client.sendSensitive(msg);
    wipe(*request->mutable_url());
    return static_cast<bool>(sent);
}

// Capture belongs to the visible shell. No IPC command, saved setting or Host packet starts it.
void CoreBackend::startMicrophone(const QString& endpointId, QObject* indicatorWindow) {
    const auto row = endpoint(endpointId);
    auto* window = qobject_cast<QWindow*>(indicatorWindow);
    if (m_microphone || !m_ready || shielded() || !window || !window->isExposed() ||
        !row.value(S("microphoneReady")).toBool() || row.value(S("state")) != S("Live"))
        return;
    const auto id = bytesId(row.value(S("sessionId")).toString());
    if (id.empty() || !m_sessions.contains(id))
        return;
    m_microphone = Microphone::open();
    if (!m_microphone) {
        emit notification(S("warn"), S("Microphone"), S("Could not open your default recording device."));
        return;
    }
    m_microphoneWindow = window;
    m_microphoneSession = id;
    m_microphoneEndpoint = endpointId;
    m_microphoneActivity.start();
    m_microphoneTimer.start();
    emit microphoneChanged();
}

void CoreBackend::stopMicrophone() {
    if (!m_microphone)
        return;
    m_microphoneTimer.stop();
    m_microphone.reset();
    m_microphoneWindow.clear();
    m_microphoneSession.clear();
    m_microphoneEndpoint.clear();
    emit microphoneChanged();
}

void CoreBackend::sendMicrophone() {
    const auto it = m_sessions.find(m_microphoneSession);
    if (!m_ready || !m_microphone || shielded() || !m_microphoneWindow || !m_microphoneWindow->isExposed() ||
        it == m_sessions.end() || !it->second.microphone_ready() || !it->second.can_receive_microphone() ||
        it->second.endpoint_id() != bytesId(m_microphoneEndpoint) ||
        (it->second.state() != v1::SESSION_STATE_CONNECTED_FOCUSED &&
         it->second.state() != v1::SESSION_STATE_CONNECTED_BACKGROUND))
        return stopMicrophone();
    QByteArray samples;
    if (!m_microphone->poll(samples) || m_microphoneActivity.elapsed() > 3000) {
        stopMicrophone();
        emit notification(S("warn"), S("Microphone"), S("Recording stopped. Check the input device and permissions."));
        return;
    }
    if (samples.isEmpty())
        return;
    m_microphoneActivity.restart();
    v1::ClientToCore msg;
    auto* audio = msg.mutable_microphone_samples();
    audio->set_session_id(m_microphoneSession);
    audio->set_sampled_at_ns(remotewm::frame::monotonicNowNs());
    audio->set_pcm(samples.constData(), static_cast<std::size_t>(samples.size()));
    samples.fill(0);
    const auto result = m_client.sendSensitive(msg);
    wipe(*audio->mutable_pcm());
    if (!result)
        stopMicrophone();
}

void CoreBackend::setAppVolume(const QString& windowId, int percent) {
    quint64 wid = 0;
    const std::string sid = resolveWindow(windowId, &wid);
    if (!m_ready || sid.empty() || percent < 0 || percent > 100)
        return;
    v1::ClientToCore msg;
    auto* command = msg.mutable_window_command()->mutable_command();
    command->set_session_id(sid);
    command->set_window_id(wid);
    command->set_action(v1::WINDOW_ACTION_SET_APP_VOLUME);
    command->set_desktop_mode(m_desktopMode);
    command->set_volume_percent(static_cast<unsigned>(percent));
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("warn"), S("App volume"), errorText(r.error()));
    });
}

void CoreBackend::windowCommand(const QString& windowId, const QString& action, const QRect& rect) {
    quint64 wid = 0;
    const std::string sid = resolveWindow(windowId, &wid);
    if (sid.empty() || !m_ready)
        return;
    static const QHash<QString, v1::WindowAction> actions{
        {S("muteApp"), v1::WINDOW_ACTION_MUTE_APP},  {S("unmuteApp"), v1::WINDOW_ACTION_UNMUTE_APP},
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
    c->set_desktop_mode(m_desktopMode);
    // Desktop mode: minimise is local. Core pauses this window's stream; remember the tier it now has so that
    // reportWindowVisibility(id, "visible") is sent (not deduplicated) when the window is shown again.
    if (m_desktopMode && *it == v1::WINDOW_ACTION_MINIMIZE)
        m_windowTiers[sid + ':' + std::to_string(wid)] = v1::VISIBILITY_TIER_HIDDEN_PERSISTENT;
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

// ---------------- desktop mode (ADR 0010) ----------------

namespace {
// w*h*4 bytes, rows top to bottom, B,G,R,A per pixel (little-endian 0xAARRGGBB), straight alpha -> PNG data URL.
QString argbToDataUrl(const std::string& data, quint32 width, quint32 height) {
    if (width == 0 || height == 0 || width > 256 || height > 256 ||
        data.size() != static_cast<std::size_t>(width) * height * 4)
        return {};
    QImage img(static_cast<int>(width), static_cast<int>(height), QImage::Format_ARGB32);
    for (quint32 y = 0; y < height; ++y) {
        auto* line = reinterpret_cast<QRgb*>(img.scanLine(static_cast<int>(y)));
        const auto* src = reinterpret_cast<const unsigned char*>(data.data()) + static_cast<std::size_t>(y) * width * 4;
        for (quint32 x = 0; x < width; ++x, src += 4)
            line[x] = qRgba(src[2], src[1], src[0], src[3]);
    }
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    if (!img.save(&buffer, "PNG"))
        return {};
    return S("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
}
// A PNG file as sent by the agent: only passed on when it really decodes as a small image.
QString pngToDataUrl(const std::string& data) {
    const QByteArray bytes = QByteArray::fromStdString(data);
    if (bytes.size() > 96 * 1024 || !bytes.startsWith("\x89PNG\r\n\x1a\n"))
        return {};
    QImage img;
    if (!img.loadFromData(bytes, "PNG") || img.isNull() || img.width() > 256 || img.height() > 256)
        return {};
    return S("data:image/png;base64,") + QString::fromLatin1(bytes.toBase64());
}
}  // namespace

QVariantMap CoreBackend::clientIdentity() const {
    if (m_clientIdentity.id().empty())
        return {};
    return {{S("id"), Q(m_clientIdentity.id())},
            {S("name"), Q(m_clientIdentity.name())},
            {S("color"), Q(m_clientIdentity.color())}};
}

QVariantList CoreBackend::hostStats() const {
    QVariantList rows;
    for (const auto& [ep, h] : m_hostStats) {
        if (h.agent_protocol() < 3)
            continue;  // one row per endpoint with a v3 agent
        const auto eit = m_epMap.find(ep);
        static const QRegularExpression colourRe(S("^#[0-9a-fA-F]{6}$"));
        const QString colour = eit != m_epMap.end() && colourRe.match(Q(eit->second.colour())).hasMatch()
                                   ? Q(eit->second.colour())
                                   : S("#7C89A6");
        rows.push_back(
            QVariantMap{{S("endpointId"), hexId(ep)},
                        {S("endpointName"), eit != m_epMap.end() ? Q(eit->second.display_name()).left(80) : QString()},
                        {S("hostColor"), colour},
                        {S("hostname"), Q(h.hostname()).left(255)},
                        {S("load1"), h.load1()},
                        {S("load5"), h.load5()},
                        {S("load15"), h.load15()},
                        {S("cpus"), static_cast<int>(h.cpus())},
                        {S("cpuPct"), h.cpu_percent()},
                        {S("memTotal"), static_cast<double>(h.mem_total())},
                        {S("memAvailable"), static_cast<double>(h.mem_available())},
                        {S("swapTotal"), static_cast<double>(h.swap_total())},
                        {S("swapFree"), static_cast<double>(h.swap_free())},
                        {S("uptimeS"), static_cast<double>(h.uptime_s())},
                        {S("windows"), static_cast<int>(h.windows())},
                        {S("sampled"), h.sampled_unix_ms() != 0},
                        {S("online"), h.online()},
                        {S("canLaunch"), h.can_launch()}});
    }
    return rows;
}

QVariantList CoreBackend::presence(const QString& endpointId) const {
    QVariantList rows;
    const auto it = m_presence.find(bytesId(endpointId));
    if (it == m_presence.end())
        return rows;
    static const QRegularExpression colourRe(S("^#[0-9a-fA-F]{6}$"));
    for (const auto& c : it->second)
        rows.push_back(QVariantMap{{S("id"), Q(c.id()).left(64)},
                                   {S("name"), Q(c.name()).left(64)},
                                   {S("color"), colourRe.match(Q(c.color())).hasMatch() ? Q(c.color()) : S("#7C89A6")},
                                   {S("input"), c.input()},
                                   {S("self"), c.self()}});
    return rows;
}

QVariantList CoreBackend::apps(const QString& endpointId) const {
    const auto it = m_apps.find(bytesId(endpointId));
    return it == m_apps.end() ? QVariantList{} : it->second.rows;
}

void CoreBackend::requestApps(const QString& endpointId) {
    const std::string ep = bytesId(endpointId);
    if (!m_ready || !m_epMap.count(ep))
        return;
    AppCatalogue& cat = m_apps[ep];
    if (cat.pending)
        return;
    cat.pending = true;
    cat.loading.clear();
    requestAppsPage(ep, 0, true);
}

void CoreBackend::requestAppsPage(const std::string& endpointId, quint32 offset, bool refresh) {
    v1::ClientToCore msg;
    msg.mutable_list_apps()->set_endpoint_id(endpointId);
    msg.mutable_list_apps()->set_refresh(refresh);
    msg.mutable_list_apps()->set_offset(offset);
    request(msg, [this, endpointId, offset](const v1::Response& r) {
        AppCatalogue& cat = m_apps[endpointId];
        if (r.error().code() != v1::ERROR_CODE_OK) {
            cat.pending = false;
            cat.loading.clear();
            // An endpoint that cannot list applications (agentless, agent not connected) is shown as such in the
            // start menu's machine list; asking for every endpoint's catalogue must not toast once per endpoint.
            if (r.error().code() != v1::ERROR_CODE_UNAVAILABLE && r.error().code() != v1::ERROR_CODE_UNSUPPORTED)
                emit notification(S("warn"), S("Applications"), errorText(r.error()));
            emit appsChanged(hexId(endpointId));  // the cached list (possibly empty) stands
            return;
        }
        for (const auto& a : r.list_apps().apps()) {
            if (cat.loading.size() >= 2048)
                break;
            QStringList categories;
            for (const auto& c : a.categories())
                categories.push_back(Q(c).left(48));
            const QString icon = a.icon().empty()           ? QString()
                                 : a.icon_format() == "png" ? pngToDataUrl(a.icon())
                                 : a.icon_format() == "argb32"
                                     ? argbToDataUrl(a.icon(), a.icon_width(), a.icon_height())
                                     : QString();
            cat.loading.push_back(QVariantMap{{S("id"), Q(a.id()).left(255)},
                                              {S("name"), Q(a.name()).left(128)},
                                              {S("generic"), Q(a.generic_name()).left(128)},
                                              {S("comment"), Q(a.comment()).left(256)},
                                              {S("categories"), categories},
                                              {S("iconUrl"), icon}});
        }
        const quint32 next = r.list_apps().next_offset();
        if (next > offset && cat.loading.size() < 2048) {
            requestAppsPage(endpointId, next, false);  // further pages of the same listing
            return;
        }
        cat.rows = std::move(cat.loading);
        cat.loading.clear();
        cat.pending = false;
        emit appsChanged(hexId(endpointId));
    });
}

void CoreBackend::launchApp(const QString& endpointId, const QString& appId) {
    const std::string ep = bytesId(endpointId);
    if (!m_ready || !m_epMap.count(ep) || appId.isEmpty()) {
        emit notification(S("warn"), S("Launch"), S("Not connected to remotewm-core, or unknown endpoint"));
        return;
    }
    v1::ClientToCore msg;
    msg.mutable_launch_app()->set_endpoint_id(ep);
    if (m_launchLightTheme && m_epMap.at(ep).os_family() == v1::OS_FAMILY_LINUX)
        msg.mutable_launch_app()->set_appearance(*m_launchLightTheme ? v1::LaunchAppRequest::LIGHT
                                                                     : v1::LaunchAppRequest::DARK);
    msg.mutable_launch_app()->set_app_id(appId.left(255).toStdString());
    request(msg, [this, appId](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("warn"), S("Launch ") + appId.left(80), errorText(r.error()));
    });
}

// Icons are fetched as soon as a window reports a (new) icon serial and cached per serial.
void CoreBackend::syncWindowIcon(const std::string& key, const v1::RemoteWindow& w) {
    const quint32 serial = w.icon_serial();
    auto it = m_windowIcons.find(key);
    if (serial == 0) {
        if (it != m_windowIcons.end()) {
            const bool had = !it->second.url.isEmpty();
            m_windowIcons.erase(it);
            if (had)
                emit windowIconChanged(hexId(w.session_id()) + QLatin1Char(':') + QString::number(w.window_id()));
        }
        return;
    }
    if (!m_ready)
        return;
    WindowIconEntry& e = m_windowIcons[key];
    if (e.serial == serial || e.wanted == serial)
        return;
    e.wanted = serial;
    v1::ClientToCore msg;
    msg.mutable_get_window_icon()->set_session_id(w.session_id());
    msg.mutable_get_window_icon()->set_window_id(w.window_id());
    const QString rowId = hexId(w.session_id()) + QLatin1Char(':') + QString::number(w.window_id());
    request(msg, [this, key, serial, rowId](const v1::Response& r) {
        auto found = m_windowIcons.find(key);
        if (found == m_windowIcons.end())
            return;  // the window is gone
        WindowIconEntry& entry = found->second;
        if (entry.wanted == serial)
            entry.wanted = 0;
        if (r.error().code() != v1::ERROR_CODE_OK || !r.has_get_window_icon())
            return;  // keep what is shown; a later serial change asks again
        const auto& icon = r.get_window_icon();
        const QString url = icon.serial() == 0 || icon.format() != "argb32"
                                ? QString()
                                : argbToDataUrl(icon.data(), icon.width(), icon.height());
        entry.serial = icon.serial() != 0 ? icon.serial() : serial;
        if (entry.url != url) {
            entry.url = url;
            emit windowIconChanged(rowId);
        }
        // The icon changed again while this one was on its way.
        if (const auto wit = m_windows.find(key); wit != m_windows.end() && wit->second.icon_serial() != entry.serial)
            syncWindowIcon(key, wit->second);
    });
}

QString CoreBackend::windowIconUrl(const QString& windowId) const {
    quint64 wid = 0;
    const std::string sid = resolveWindow(windowId, &wid);
    if (sid.empty())
        return {};
    const auto it = m_windowIcons.find(sid + ':' + std::to_string(wid));
    return it == m_windowIcons.end() ? QString() : it->second.url;
}

QVariantMap CoreBackend::placementRow(const v1::WindowPlacement& p) {
    return {{S("id"), hexId(p.id())},
            {S("endpointId"), hexId(p.endpoint_id())},
            {S("appKey"), Q(p.app_key())},
            {S("titleKey"), Q(p.title_key())},
            {S("ordinal"), static_cast<int>(p.ordinal())},
            {S("topology"), Q(p.topology())},
            {S("displayId"), Q(p.display_id())},
            {S("x"), p.x()},
            {S("y"), p.y()},
            {S("w"), static_cast<int>(p.width())},
            {S("h"), static_cast<int>(p.height())},
            {S("desktop"), p.desktop()},
            {S("snap"), Q(p.snap())},
            {S("minimised"), p.minimised()},
            {S("maximised"), p.maximised()},
            {S("lastUsedMs"), static_cast<double>(p.last_used_unix_ms())}};
}

void CoreBackend::loadPlacements() {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    msg.mutable_list_window_placements();
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            return;
        m_placements.clear();
        for (const auto& p : r.list_window_placements().placements())
            m_placements[p.id()] = p;
        m_placementsLoaded = true;
        m_storeEverLoaded = m_storeEverLoaded || desktopStoreLoaded();
        emit windowPlacementsChanged();
    });
}

// Once per connection: the placement history, every topology's desktop state, who is attached where and the
// host statistics known so far (changes then arrive as events).
void CoreBackend::loadDesktopStore() {
    loadPlacements();
    v1::ClientToCore states;
    states.mutable_get_desktop_state();
    request(states, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            return;
        QStringList changed;
        for (const auto& st : r.get_desktop_state().all()) {
            const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(st.json()));
            if (!doc.isObject())
                continue;
            m_desktopStates[st.topology_fingerprint()] = doc.object().toVariantMap();
            changed.push_back(Q(st.topology_fingerprint()));
        }
        m_desktopStatesLoaded = true;
        m_storeEverLoaded = m_storeEverLoaded || desktopStoreLoaded();
        for (const QString& t : changed)
            emit desktopStateChanged(t);
        emit windowPlacementsChanged();  // "the desktop store is loaded" for consumers of the base interface
    });
    v1::ClientToCore presence;
    presence.mutable_list_presence();
    request(presence, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            return;
        for (const auto& p : r.list_presence().endpoints()) {
            m_presence[p.endpoint_id()].assign(p.clients().begin(), p.clients().end());
            emit presenceChanged(hexId(p.endpoint_id()));
        }
        // Who else is attached decides whether stored sizes may be sent (ADR 0010 decision 5): part of the store.
        m_presenceLoaded = true;
        m_storeEverLoaded = m_storeEverLoaded || desktopStoreLoaded();
        emit windowPlacementsChanged();
    });
    v1::ClientToCore identity;
    identity.mutable_get_client_identity();
    request(identity, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK || !r.has_client_identity())
            return;
        m_clientIdentity = r.client_identity().identity();
        emit clientIdentityChanged();
    });
}

QVariantList CoreBackend::windowPlacements(const QString& topology) const {
    QVariantList rows;
    const std::string want = topology.toStdString();
    for (const auto& [id, p] : m_placements)
        if (want.empty() || p.topology() == want)
            rows.push_back(placementRow(p));
    return rows;
}

void CoreBackend::saveWindowPlacement(const QVariantMap& placement) {
    const std::string ep = bytesId(placement.value(S("endpointId")).toString());
    const std::string appKey = placement.value(S("appKey")).toString().left(256).toStdString();
    const std::string topology = placement.value(S("topology")).toString().left(256).toStdString();
    if (!m_ready || !m_epMap.count(ep) || appKey.empty() || topology.empty())
        return;
    v1::ClientToCore msg;
    auto* p = msg.mutable_put_window_placement()->mutable_placement();
    if (const QString id = placement.value(S("id")).toString(); !id.isEmpty())
        if (const std::string bytes = bytesId(id); bytes.size() == 16)
            p->set_id(bytes);
    p->set_endpoint_id(ep);
    p->set_app_key(appKey);
    p->set_title_key(placement.value(S("titleKey")).toString().left(256).toStdString());
    p->set_ordinal(static_cast<quint32>(std::clamp(placement.value(S("ordinal")).toInt(), 0, 4096)));
    p->set_topology(topology);
    p->set_display_id(placement.value(S("displayId")).toString().left(256).toStdString());
    p->set_x(std::clamp(placement.value(S("x")).toInt(), -1000000, 1000000));
    p->set_y(std::clamp(placement.value(S("y")).toInt(), -1000000, 1000000));
    p->set_width(static_cast<quint32>(std::clamp(placement.value(S("w")).toInt(), 0, 65535)));
    p->set_height(static_cast<quint32>(std::clamp(placement.value(S("h")).toInt(), 0, 65535)));
    p->set_desktop(placement.value(S("desktop")).toInt());
    p->set_snap(placement.value(S("snap")).toString().left(64).toStdString());
    p->set_minimised(placement.value(S("minimised")).toBool());
    p->set_maximised(placement.value(S("maximised")).toBool());
    // The cache answers windowPlacements() at once: replace the row with the same natural key now, and adopt
    // the stored row (its id, timestamp) when core answers.
    v1::WindowPlacement local = *p;
    local.set_last_used_unix_ms(QDateTime::currentMSecsSinceEpoch());
    for (auto it = m_placements.begin(); it != m_placements.end();) {
        const auto& o = it->second;
        const bool sameKey = o.endpoint_id() == local.endpoint_id() && o.app_key() == local.app_key() &&
                             o.title_key() == local.title_key() && o.ordinal() == local.ordinal() &&
                             o.topology() == local.topology();
        if (sameKey || (!local.id().empty() && it->first == local.id())) {
            if (local.id().empty())
                local.set_id(o.id());
            it = m_placements.erase(it);
        } else
            ++it;
    }
    const std::string provisional = local.id().empty() ? "pending:" + std::to_string(m_nextRequest) : local.id();
    if (local.id().empty())
        local.set_id(provisional);
    m_placements[provisional] = local;
    request(msg, [this, provisional](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK || !r.has_put_window_placement()) {
            m_placements.erase(provisional);
            emit notification(S("warn"), S("Window placement not saved"), errorText(r.error()));
            emit windowPlacementsChanged();
            return;
        }
        const auto& stored = r.put_window_placement().placement();
        if (provisional != stored.id())
            m_placements.erase(provisional);
        m_placements[stored.id()] = stored;
        if (provisional != stored.id())
            emit windowPlacementsChanged();  // the row got its id
    });
}

void CoreBackend::deleteWindowPlacement(const QString& id) {
    const std::string bytes = bytesId(id);
    if (!m_ready || bytes.size() != 16)
        return;
    m_placements.erase(bytes);
    v1::ClientToCore msg;
    msg.mutable_delete_window_placement()->set_id(bytes);
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK && r.error().code() != v1::ERROR_CODE_NOT_FOUND)
            loadPlacements();  // the cache is wrong: take core's
    });
    emit windowPlacementsChanged();
}

QVariantMap CoreBackend::desktopState(const QString& topology) const {
    const auto it = m_desktopStates.find(topology.toStdString());
    return it == m_desktopStates.end() ? QVariantMap{} : it->second;
}

void CoreBackend::saveDesktopState(const QString& topology, const QVariantMap& state) {
    const std::string key = topology.left(256).toStdString();
    if (key.empty())
        return;
    const QByteArray json = QJsonDocument(QJsonObject::fromVariantMap(state)).toJson(QJsonDocument::Compact);
    if (json.size() > 256 * 1024) {
        emit notification(S("warn"), S("Desktop state not saved"), S("The document is too large"));
        return;
    }
    m_desktopStates[key] = state;
    emit desktopStateChanged(topology);
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    msg.mutable_put_desktop_state()->set_topology_fingerprint(key);
    msg.mutable_put_desktop_state()->set_json(json.toStdString());
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("warn"), S("Desktop state not saved"), errorText(r.error()));
    });
}

// Shared window state (size, maximised, fullscreen): always a desktop-mode command, so it can never move a window.
void CoreBackend::windowSizeCommand(const QString& windowId, const QString& action, const QSize& size) {
    quint64 wid = 0;
    const std::string sid = resolveWindow(windowId, &wid);
    if (sid.empty() || !m_ready)
        return;
    static const QHash<QString, v1::WindowAction> actions{{S("maximise"), v1::WINDOW_ACTION_MAXIMIZE},
                                                          {S("restore"), v1::WINDOW_ACTION_RESTORE},
                                                          {S("resize"), v1::WINDOW_ACTION_RESIZE},
                                                          {S("fullscreen"), v1::WINDOW_ACTION_FULLSCREEN},
                                                          {S("unfullscreen"), v1::WINDOW_ACTION_UNFULLSCREEN}};
    const auto it = actions.find(action);
    if (it == actions.end())
        return;
    if (*it == v1::WINDOW_ACTION_RESIZE && (size.width() < 1 || size.height() < 1))
        return;
    v1::ClientToCore msg;
    auto* c = msg.mutable_window_command()->mutable_command();
    c->set_session_id(sid);
    c->set_window_id(wid);
    c->set_action(*it);
    c->set_desktop_mode(true);
    if ((*it == v1::WINDOW_ACTION_RESIZE || *it == v1::WINDOW_ACTION_MAXIMIZE) && size.width() > 0 &&
        size.height() > 0) {
        c->mutable_rect()->set_width(static_cast<quint32>(std::clamp(size.width(), 1, 16384)));
        c->mutable_rect()->set_height(static_cast<quint32>(std::clamp(size.height(), 1, 16384)));
    }
    request(msg, [this, action](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("warn"), S("Remote window: ") + action, errorText(r.error()));
    });
}
