// Desktop mode (ADR 0010): what core adds so that a shell can act as a window manager for remote
// windows shared by several controllers ("clients").
//
//   - Client identity (settings client.id / client.name / client.color): sent in the v3 agent hello;
//     the agent tells every controller who is attached (presence) and who focused which window.
//   - Placement history and per-topology desktop state: LOCAL to this controller (libs/storage).
//   - Launcher catalogue, launch by id (audited, gated like window commands), window icons and host
//     statistics, all relayed from a protocol v3 seamless agent. Requests a core client waits on are
//     tracked in SessionRt::agentPending and always answered (result, agent loss or timeout).
//
// Agent-facing pieces that need the AgentClient live at the end of seamless_agent.cpp's event loop
// (pollAgent calls agentDesktopEvent / agentRequestCompleted here).
// agent_client.h declares a member named `emit`; it must precede every Qt header.
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSysInfo>
#include <cmath>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/seamless/agent_client.h"

namespace remotewm::core {

namespace {
const char* kLog = "core.desktop";
constexpr qint64 kStatsLeaseMs = 15000;
constexpr int kStatsIntervalMs = 2000;
constexpr qint64 kAppsTimeoutMs = 15000;
constexpr qint64 kIconTimeoutMs = 5000;
constexpr qint64 kLaunchTimeoutMs = 10000;
constexpr std::size_t kMaxPendingPerSession = 128;
constexpr std::size_t kMaxDesktopStateBytes = 256 * 1024;
constexpr std::size_t kMaxApps = 2048;
constexpr std::size_t kMaxAppsPageBytes = 3u * 1024u * 1024u;
constexpr std::size_t kMaxAppIconBytes = 96 * 1024;  // a 64x64 argb32 icon is 16 KiB; png is smaller

// Remote- or user-supplied text shown in chrome: bounded, no control characters.
std::string cleanText(const std::string& in, std::size_t max) {
    std::string out;
    for (unsigned char ch : in) {
        if (out.size() >= max)
            break;
        if (ch >= 0x20 && ch != 0x7f)
            out.push_back(static_cast<char>(ch));
    }
    if (out.size() < in.size() && !out.empty()) {  // the cap may have cut a UTF-8 sequence in half
        std::size_t n = out.size();
        while (n > 0 && (static_cast<unsigned char>(out[n - 1]) & 0xc0) == 0x80)
            --n;
        if (n > 0 && static_cast<unsigned char>(out[n - 1]) >= 0xc0) {
            const unsigned char lead = static_cast<unsigned char>(out[n - 1]);
            const std::size_t need = lead >= 0xf0 ? 4 : lead >= 0xe0 ? 3 : 2;
            if (out.size() - (n - 1) < need)
                out.resize(n - 1);
        }
    }
    return out;
}

std::string jsonString(const std::string& s) {
    return QJsonDocument(QJsonArray{QString::fromStdString(s)})
        .toJson(QJsonDocument::Compact)
        .mid(1)
        .chopped(1)
        .toStdString();
}
std::optional<std::string> settingString(storage::Store& store, const std::string& key) {
    auto v = store.settings.value(key);
    if (!v || !*v)
        return std::nullopt;
    const auto doc = QJsonDocument::fromJson(QByteArray::fromStdString("[" + **v + "]"));
    if (!doc.isArray() || doc.array().size() != 1 || !doc.array().at(0).isString())
        return std::nullopt;
    return doc.array().at(0).toString().toStdString();
}

std::string derivedColor(const std::string& clientId) {
    const auto palette = seamless::HostColorAssigner::palette();
    EndpointId asEndpoint;
    if (auto u = Uuid::parse(clientId))
        asEndpoint = EndpointId{*u};
    int slot = seamless::HostColorAssigner::preferredSlot(asEndpoint);
    if (slot < 0 || static_cast<std::size_t>(slot) >= palette.size())
        slot = 0;
    return palette[static_cast<std::size_t>(slot)].toHex();
}

v1::WindowPlacement placementProto(const storage::WindowPlacementRecord& r) {
    v1::WindowPlacement p;
    p.set_id(r.id.toBytes());
    p.set_endpoint_id(r.endpointId.value.toBytes());
    p.set_app_key(r.appKey);
    p.set_title_key(r.titleKey);
    p.set_ordinal(static_cast<std::uint32_t>(std::max(0, r.ordinal)));
    p.set_topology(r.topology);
    p.set_display_id(r.displayId);
    p.set_x(r.x);
    p.set_y(r.y);
    p.set_width(static_cast<std::uint32_t>(std::max(0, r.width)));
    p.set_height(static_cast<std::uint32_t>(std::max(0, r.height)));
    p.set_desktop(r.desktop);
    p.set_snap(r.snap);
    p.set_minimised(r.minimised);
    p.set_maximised(r.maximised);
    p.set_last_used_unix_ms(r.lastUsedAt);
    return p;
}
}  // namespace

// ---------------------------------------------------------------- client identity

void Core::loadClientIdentity() {
    std::string id;
    if (auto v = settingString(*store_, "client.id"); v && Uuid::parse(*v))
        id = *v;
    if (id.empty()) {  // generated once; survives as long as the state directory does
        id = Uuid::generate().toString();
        (void)store_->settings.set("client.id", jsonString(id));
    }
    client_.set_id(id);
    std::string name = cleanText(settingString(*store_, "client.name").value_or(std::string()), 64);
    if (name.empty())
        name = cleanText(QSysInfo::machineHostName().toStdString(), 64);
    if (name.empty())
        name = "controller";
    client_.set_name(name);
    std::string color = settingString(*store_, "client.color").value_or(std::string());
    clientColorIsDefault_ = !seamless::Rgb::parseHex(color).has_value();
    client_.set_color(clientColorIsDefault_ ? derivedColor(id) : seamless::Rgb::parseHex(color)->toHex());
}

v1::ClientIdentity Core::clientIdentity() const {
    return client_;
}

Result<v1::ClientIdentity> Core::setClientIdentity(const v1::SetClientIdentityRequest& req) {
    const v1::ClientIdentity before = client_;
    if (!req.name().empty()) {
        const std::string name = cleanText(req.name(), 64);
        if (name.empty() || name != req.name())
            return fail(ErrorCode::InvalidArgument, "client name: 1-64 bytes, no control characters");
        if (auto st = store_->settings.set("client.name", jsonString(name)); !st)
            return std::unexpected(st.error());
    }
    if (!req.color().empty()) {
        if (req.color() == "default") {
            if (auto st = store_->settings.set("client.color", "\"\""); !st)
                return std::unexpected(st.error());
        } else {
            auto rgb = seamless::Rgb::parseHex(req.color());
            if (!rgb)
                return fail(ErrorCode::InvalidArgument, "client colour: expected #rrggbb or \"default\"");
            if (auto st = store_->settings.set("client.color", jsonString(rgb->toHex())); !st)
                return std::unexpected(st.error());
        }
    }
    loadClientIdentity();
    if (client_.name() != before.name() || client_.color() != before.color()) {
        audit(storage::AuditEventType::PolicyChange, "client.identity_changed", {}, {},
              {{"name", client_.name()}, {"color", client_.color()}});
        v1::StateEvent ev;
        *ev.mutable_client_identity_changed() = client_;
        broadcast(std::move(ev));
        // The identity travels in the agent hello: reconnect the agents so that the other
        // controllers see the new name / colour.
        std::vector<std::string> keys;
        for (const auto& [k, s] : sessions_)
            if (s->agent)
                keys.push_back(k);
        for (const auto& k : keys)
            if (auto* s = sessionByKey(k); s && session::isConnected(s->sm.state())) {
                startAgent(*s);
                publishSession(*s);
            }
    }
    return client_;
}

void Core::broadcastExcept(v1::StateEvent ev, const ClientState* except) {
    ev.set_sequence(++eventSeq_);
    ev.set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
    v1::CoreToClient out;
    *out.mutable_event() = std::move(ev);
    for (auto& [conn, c] : clients_)
        if (c.subscribed && &c != except)
            (void)conn->send(out);
}

// Endpoint-changing window / launcher commands: the same gate the window commands always had
// (no shield, live session) plus the view-only rule of input.
Status Core::windowGate(const SessionRt& s) const {
    if (shieldActive())
        return fail(ErrorCode::Unavailable, "session is not available (shield / controller lock)");
    if (!session::isConnected(s.sm.state()))
        return fail(ErrorCode::Unavailable, "session is not available");
    auto it = s.profile.protocol_options().find("view_only");
    if (it != s.profile.protocol_options().end() && it->second == "true")
        return fail(ErrorCode::PermissionDenied, "the connection profile is view-only");
    return {};
}

// ---------------------------------------------------------------- requests

bool Core::handleDesktopRequest(ClientState& c, std::uint64_t id, const v1::ClientToCore& msg) {
    using R = v1::ClientToCore;
    v1::Response r;
    r.set_request_id(id);
    auto done = [&](const Status& st) {
        if (st)
            sendOk(c, id);
        else
            sendError(c, id, st.error());
        return true;
    };
    auto err = [&](ErrorCode code, const char* text) {
        sendError(c, id, Error{code, text});
        return true;
    };
    auto placementsChanged = [&] {
        v1::StateEvent ev;
        ev.mutable_window_placements_changed();
        broadcastExcept(std::move(ev), &c);
    };
    switch (msg.request_case()) {
        case R::kGetClientIdentity:
            *r.mutable_client_identity()->mutable_identity() = client_;
            break;
        case R::kSetClientIdentity: {
            auto ci = setClientIdentity(msg.set_client_identity());
            if (!ci)
                return done(std::unexpected(ci.error()));
            *r.mutable_client_identity()->mutable_identity() = *ci;
            break;
        }
        case R::kListWindowPlacements: {
            const auto& q = msg.list_window_placements();
            if (q.topology_fingerprint().size() > 256)
                return err(ErrorCode::InvalidArgument, "topology fingerprint too long");
            auto rows = store_->windowPlacements.listForTopology(q.topology_fingerprint());
            if (!rows)
                return done(std::unexpected(rows.error()));
            auto* out = r.mutable_list_window_placements();
            for (const auto& row : *rows) {
                if (!q.endpoint_id().empty() && row.endpointId.value.toBytes() != q.endpoint_id())
                    continue;
                *out->add_placements() = placementProto(row);
            }
            break;
        }
        case R::kPutWindowPlacement: {
            const auto& p = msg.put_window_placement().placement();
            if (!endpoints_.count(p.endpoint_id()))
                return err(ErrorCode::NotFound, "placement: no such endpoint");
            if (p.width() > 65535 || p.height() > 65535 || p.ordinal() > 4096 ||
                std::abs(static_cast<long long>(p.x())) > 1000000 || std::abs(static_cast<long long>(p.y())) > 1000000)
                return err(ErrorCode::InvalidArgument, "placement: geometry out of range");
            storage::WindowPlacementRecord rec;
            if (!p.id().empty()) {
                auto u = Uuid::fromBytes(p.id());
                if (!u)
                    return err(ErrorCode::InvalidArgument, "placement: bad id");
                rec.id = *u;
            }
            rec.endpointId = persist::idFromBytes<EndpointId>(p.endpoint_id());
            rec.appKey = p.app_key();
            rec.titleKey = p.title_key();
            rec.ordinal = static_cast<std::int32_t>(p.ordinal());
            rec.topology = p.topology();
            rec.displayId = p.display_id();
            rec.x = p.x();
            rec.y = p.y();
            rec.width = static_cast<std::int32_t>(p.width());
            rec.height = static_cast<std::int32_t>(p.height());
            rec.desktop = p.desktop();
            rec.snap = p.snap();
            rec.minimised = p.minimised();
            rec.maximised = p.maximised();
            rec.lastUsedAt = p.last_used_unix_ms() > 0 ? p.last_used_unix_ms() : 0;
            auto stored = store_->windowPlacements.put(rec);
            if (!stored)
                return done(std::unexpected(stored.error()));
            count("window_placements_saved");
            *r.mutable_put_window_placement()->mutable_placement() = placementProto(*stored);
            placementsChanged();
            break;
        }
        case R::kDeleteWindowPlacement: {
            const auto& d = msg.delete_window_placement();
            std::int64_t deleted = 0;
            if (d.clear()) {
                std::optional<EndpointId> ep;
                if (!d.endpoint_id().empty()) {
                    if (!Uuid::fromBytes(d.endpoint_id()))
                        return err(ErrorCode::InvalidArgument, "placement: bad endpoint id");
                    ep = persist::idFromBytes<EndpointId>(d.endpoint_id());
                }
                auto n = store_->windowPlacements.clear(ep, d.topology_fingerprint());
                if (!n)
                    return done(std::unexpected(n.error()));
                deleted = *n;
            } else {
                auto u = Uuid::fromBytes(d.id());
                if (!u)
                    return err(ErrorCode::InvalidArgument, "placement: bad id");
                if (auto st = store_->windowPlacements.remove(*u); !st)
                    return done(st);
                deleted = 1;
            }
            r.mutable_delete_window_placement()->set_deleted(static_cast<std::uint32_t>(deleted));
            if (deleted > 0)
                placementsChanged();
            break;
        }
        case R::kGetDesktopState: {
            const auto& topo = msg.get_desktop_state().topology_fingerprint();
            if (topo.size() > 256)
                return err(ErrorCode::InvalidArgument, "desktop state: topology fingerprint too long");
            if (topo.empty()) {  // every topology (a shell loads them once at start)
                auto rows = store_->desktopStates.list();
                if (!rows)
                    return done(std::unexpected(rows.error()));
                std::size_t bytes = 0;
                auto* out = r.mutable_get_desktop_state();
                for (const auto& row : *rows) {
                    if (bytes + row.stateJson.size() > kMaxAppsPageBytes)
                        break;
                    bytes += row.stateJson.size();
                    auto* e = out->add_all();
                    e->set_topology_fingerprint(row.topology);
                    e->set_json(row.stateJson);
                }
                break;
            }
            auto v = store_->desktopStates.value(topo);
            if (!v)
                return done(std::unexpected(v.error()));
            r.mutable_get_desktop_state()->set_topology_fingerprint(topo);
            r.mutable_get_desktop_state()->set_json(v->value_or(std::string()));
            break;
        }
        case R::kPutDesktopState: {
            const auto& p = msg.put_desktop_state();
            if (p.json().size() > kMaxDesktopStateBytes)
                return err(ErrorCode::ResourceExhausted, "desktop state: document too large");
            if (!QJsonDocument::fromJson(QByteArray::fromStdString(p.json())).isObject())
                return err(ErrorCode::InvalidArgument, "desktop state: a JSON object is required");
            return done(store_->desktopStates.set(p.topology_fingerprint(), p.json()));
        }
        case R::kGetHostStats: {
            statsLeaseUntilMs_ = uptime_.elapsed() + kStatsLeaseMs;
            updateStatsDemand();
            auto* out = r.mutable_get_host_stats();
            for (const auto& [k, s] : sessions_)
                if (s->agent && s->projectionKey.empty())
                    *out->add_hosts() = hostStatsOf(*s);
            break;
        }
        case R::kListPresence: {
            const auto& want = msg.list_presence().endpoint_id();
            if (!want.empty() && !endpoints_.count(want))
                return err(ErrorCode::NotFound, "no such endpoint");
            auto* out = r.mutable_list_presence();
            for (const auto& [k, s] : sessions_) {
                if (!s->agent || !s->agentPresence || (!want.empty() && s->endpointKey != want))
                    continue;
                auto* e = out->add_endpoints();
                e->set_endpoint_id(s->endpointKey);
                e->set_session_id(s->key);
                for (const auto& pc : s->presence)
                    *e->add_clients() = pc;
            }
            break;
        }
        case R::kListApps: {
            if (listRemoteApps(msg.list_apps(), r.mutable_list_apps()))
                break;  // agentless launcher: the pinned list
            bool deferred = false;
            auto st = listApps(c, id, msg.list_apps(), &deferred);
            if (!st)
                return done(st);
            if (deferred)
                return true;
            fillAppsPage(msg.list_apps().endpoint_id(), msg.list_apps().offset(), msg.list_apps().without_icons(), true,
                         r.mutable_list_apps());
            break;
        }
        case R::kLaunchApp: {
            bool remoteApp = false;
            if (auto st = launchRemoteApp(c, id, msg.launch_app(), &remoteApp); !st)
                return done(st);
            if (remoteApp)
                return true;  // answered by the worker's RemoteAppLaunchResult
            auto st = launchApp(c, id, msg.launch_app());
            if (!st)
                return done(st);
            return true;  // answered by the agent's result
        }
        case R::kGetWindowIcon: {
            bool deferred = false;
            auto st = getWindowIcon(c, id, msg.get_window_icon(), &deferred);
            if (!st)
                return done(st);
            if (deferred)
                return true;
            const auto& q = msg.get_window_icon();
            auto* out = r.mutable_get_window_icon();
            out->set_session_id(q.session_id());
            out->set_window_id(q.window_id());
            auto* s = sessionByKey(q.session_id());
            if (auto it = s->windowIcons.find(q.window_id()); it != s->windowIcons.end() && it->second.serial != 0) {
                out->set_serial(it->second.serial);
                out->set_width(it->second.width);
                out->set_height(it->second.height);
                out->set_format("argb32");
                out->set_data(it->second.argb);
            }
            break;
        }
        default:
            return false;
    }
    if (id != 0)
        sendResponse(c, std::move(r));
    return true;
}

// ---------------------------------------------------------------- host stats / presence

v1::HostStats Core::hostStatsOf(const SessionRt& s) const {
    v1::HostStats h = s.hostStats;
    h.set_endpoint_id(s.endpointKey);
    h.set_session_id(s.key);
    h.set_online(s.agentProtocol >= 3 && s.agentStats);
    h.set_can_launch(s.agentApps);
    h.set_agent_protocol(static_cast<std::uint32_t>(std::max(0, s.agentProtocol)));
    if (h.windows() == 0 && h.sampled_unix_ms() == 0)
        h.set_windows(static_cast<std::uint32_t>(s.windows.size()));
    return h;
}

void Core::publishHostStats(const SessionRt& s) {
    v1::CoreToClient out;
    auto* ev = out.mutable_event();
    ev->set_sequence(++eventSeq_);
    ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
    *ev->mutable_host_stats_changed()->mutable_host() = hostStatsOf(s);
    for (auto& [conn, c] : clients_)
        if (c.subscribed && c.hostStats)
            (void)conn->send(out);
}

void Core::publishPresence(const SessionRt& s) {
    v1::StateEvent ev;
    auto* p = ev.mutable_presence_changed()->mutable_presence();
    p->set_endpoint_id(s.endpointKey);
    p->set_session_id(s.key);
    for (const auto& pc : s.presence)
        *p->add_clients() = pc;
    broadcast(std::move(ev));
}

// Fills the "who focused this window" fields from the presence list. focus_client_* name the client that
// last focused the window (kept while it is unfocused); focused_by_other is true only while the window
// HOLDS the remote keyboard focus and another client gave it. The comparison with our own client id
// is core's: nothing the agent says can make a window look locally focused.
void Core::stampWindow(const SessionRt& s, v1::RemoteWindow* w) const {
    w->clear_focus_client_name();
    w->clear_focus_client_color();
    w->set_focused_by_other(false);
    const std::string& id = w->focus_client_id();
    if (id.empty())
        return;
    if (id == client_.id()) {
        w->set_focus_client_name(client_.name());
        w->set_focus_client_color(client_.color());
        return;
    }
    w->set_focused_by_other((w->state_flags() & v1::WINDOW_STATE_FLAG_FOCUSED) != 0);
    for (const auto& pc : s.presence)
        if (pc.id() == id) {
            w->set_focus_client_name(pc.name());
            w->set_focus_client_color(pc.color());
        }
}

void Core::armDesktopTimer() {
    if (stopped_)
        return;
    if (!desktopTimer_) {
        desktopTimer_ = new QTimer(this);
        desktopTimer_->setInterval(500);
        connect(desktopTimer_, &QTimer::timeout, this, [this] { desktopTick(); });
    }
    if (!desktopTimer_->isActive())
        desktopTimer_->start();
}

// Statistics are only pulled from the agents while somebody looks at them.
void Core::updateStatsDemand() {
    if (stopped_)
        return;
    bool want = statsLeaseUntilMs_ > uptime_.elapsed();
    for (const auto& [conn, c] : clients_)
        want = want || (c.subscribed && c.hostStats);
    const int target = want ? kStatsIntervalMs : 0;
    for (auto& [k, s] : sessions_) {
        if (!s->agent || !s->agentStats || s->statsIntervalSent == target)
            continue;
        if (s->agent->subscribeStats(static_cast<std::uint32_t>(target))) {
            s->statsIntervalSent = target;
            count(target ? "host_stats_subscriptions" : "host_stats_unsubscriptions");
        }
    }
    if (statsLeaseUntilMs_ != 0)
        armDesktopTimer();
}

void Core::restampWindows(SessionRt& s) {
    for (auto& [id, w] : s.windows) {
        v1::RemoteWindow next = w;
        stampWindow(s, &next);
        if (next.focus_client_name() == w.focus_client_name() && next.focus_client_color() == w.focus_client_color() &&
            next.focused_by_other() == w.focused_by_other())
            continue;
        w = next;
        broadcastWindow(s, w, false);
    }
}

void Core::fillAppsPage(const std::string& endpointKey, std::uint32_t offset, bool withoutIcons, bool fromCache,
                        v1::ListAppsResponse* out) const {
    out->set_endpoint_id(endpointKey);
    out->set_from_cache(fromCache);
    auto it = appsCache_.find(endpointKey);
    if (it == appsCache_.end())
        return;
    const auto& apps = it->second;
    out->set_total(static_cast<std::uint32_t>(apps.size()));
    std::size_t bytes = 0;
    std::size_t i = std::min<std::size_t>(offset, apps.size());
    for (; i < apps.size(); ++i) {
        const std::size_t cost = apps[i].ByteSizeLong() - (withoutIcons ? apps[i].icon().size() : 0) + 16;
        if (bytes != 0 && bytes + cost > kMaxAppsPageBytes)
            break;
        bytes += cost;
        auto* app = out->add_apps();
        *app = apps[i];
        if (withoutIcons) {
            app->clear_icon();
            app->clear_icon_format();
            app->clear_icon_width();
            app->clear_icon_height();
        }
    }
    out->set_next_offset(i < apps.size() ? static_cast<std::uint32_t>(i) : 0);
}

// ---------------------------------------------------------------- launcher / icons (requests)

Status Core::listApps(ClientState& c, std::uint64_t id, const v1::ListAppsRequest& req, bool* deferred) {
    if (!endpoints_.count(req.endpoint_id()))
        return fail(ErrorCode::NotFound, "no such endpoint");
    const bool cached = appsCache_.count(req.endpoint_id()) != 0;
    // Later pages always come from the catalogue the first page was cut from.
    if (cached && (!req.refresh() || req.offset() != 0))
        return {};
    auto* s = sessionForEndpoint(req.endpoint_id());
    if (!s || !s->agent || s->agentProtocol == 0)
        return fail(ErrorCode::Unavailable, "the endpoint has no connected seamless agent");
    if (!s->agentApps)
        return fail(ErrorCode::Unsupported,
                    "the endpoint's seamless agent does not offer an application catalogue (protocol v3)");
    if (id == 0)
        return fail(ErrorCode::InvalidArgument, "list_apps needs a request id");
    if (s->agentPending.size() >= kMaxPendingPerSession)
        return fail(ErrorCode::ResourceExhausted, "too many requests waiting on the agent");
    auto r = s->agent->listApps();
    if (!r)
        return std::unexpected(r.error());
    SessionRt::AgentPending p;
    p.kind = SessionRt::AgentPending::Kind::Apps;
    p.clientSerial = c.serial;
    p.requestId = id;
    p.withoutIcons = req.without_icons();
    p.deadlineMs = uptime_.elapsed() + kAppsTimeoutMs;
    s->agentPending[*r] = p;
    armDesktopTimer();
    count("desktop_app_list_requests");
    *deferred = true;
    return {};
}

Status Core::launchApp(ClientState& c, std::uint64_t id, const v1::LaunchAppRequest& req) {
    if (!endpoints_.count(req.endpoint_id()))
        return fail(ErrorCode::NotFound, "no such endpoint");
    // An id from the catalogue, never a path or a command line (the agent refuses unknown ids as well).
    const std::string& app = req.app_id();
    bool valid = !app.empty() && app.size() <= 255 && app.front() != '-' && app.front() != '.';
    for (unsigned char ch : app)
        valid = valid && (std::isalnum(ch) || ch == '.' || ch == '_' || ch == '-' || ch == '+' || ch == '@');
    if (!valid)
        return fail(ErrorCode::InvalidArgument, "launch takes a desktop entry id (e.g. firefox.desktop)");
    auto* s = sessionForEndpoint(req.endpoint_id());
    if (!s || !s->agent || s->agentProtocol == 0)
        return fail(ErrorCode::Unavailable, "the endpoint has no connected seamless agent");
    if (auto gate = windowGate(*s); !gate) {
        count("desktop_app_launch_refused");
        return gate;
    }
    if (!s->agentApps)
        return fail(ErrorCode::Unsupported, "the endpoint's seamless agent cannot launch applications (protocol v3)");
    if (s->agentPending.size() >= kMaxPendingPerSession)
        return fail(ErrorCode::ResourceExhausted, "too many requests waiting on the agent");
    using Appearance = seamless::LaunchAppearance;
    const auto appearance = req.appearance() == v1::LaunchAppRequest::DARK    ? Appearance::Dark
                            : req.appearance() == v1::LaunchAppRequest::LIGHT ? Appearance::Light
                                                                              : Appearance::Default;
    auto r = s->agent->launchApp(app, appearance);
    if (!r)
        return std::unexpected(r.error());
    // Metadata only: which endpoint, which catalogue id.
    audit(storage::AuditEventType::AppLaunch, "app.launch", s->endpointKey, s->key, {{"app", app}});
    count("desktop_app_launches");
    log::info(kLog, "app.launch", {{"session", s->id.toString()}, {"app", app}});
    if (id == 0)
        return {};  // fire-and-forget: nobody to answer
    SessionRt::AgentPending p;
    p.kind = SessionRt::AgentPending::Kind::Launch;
    p.clientSerial = c.serial;
    p.requestId = id;
    p.deadlineMs = uptime_.elapsed() + kLaunchTimeoutMs;
    s->agentPending[*r] = p;
    armDesktopTimer();
    return {};
}

Status Core::getWindowIcon(ClientState& c, std::uint64_t id, const v1::GetWindowIconRequest& req, bool* deferred) {
    auto* s = sessionByKey(req.session_id());
    if (!s)
        return fail(ErrorCode::NotFound, "no such remote window");
    auto wit = s->windows.find(req.window_id());
    if (wit == s->windows.end())
        return fail(ErrorCode::NotFound, "no such remote window");
    const std::uint32_t serial = wit->second.icon_serial();
    if (serial == 0) {  // the window has no icon: answered with serial 0
        s->windowIcons.erase(req.window_id());
        return {};
    }
    if (auto it = s->windowIcons.find(req.window_id()); it != s->windowIcons.end() && it->second.serial == serial)
        return {};
    if (!s->agent || !s->agentIcons)
        return fail(ErrorCode::Unsupported, "the endpoint's seamless agent does not deliver icons (protocol v3)");
    if (id == 0)
        return fail(ErrorCode::InvalidArgument, "get_window_icon needs a request id");
    if (s->agentPending.size() >= kMaxPendingPerSession)
        return fail(ErrorCode::ResourceExhausted, "too many requests waiting on the agent");
    auto r = s->agent->requestIcon(req.window_id());
    if (!r)
        return std::unexpected(r.error());
    SessionRt::AgentPending p;
    p.kind = SessionRt::AgentPending::Kind::Icon;
    p.clientSerial = c.serial;
    p.requestId = id;
    p.window = req.window_id();
    p.deadlineMs = uptime_.elapsed() + kIconTimeoutMs;
    s->agentPending[*r] = p;
    armDesktopTimer();
    count("desktop_icon_requests");
    *deferred = true;
    return {};
}

// ---------------------------------------------------------------- events from a v3 agent

bool Core::agentDesktopEvent(SessionRt& s, const void* agentClientEvent) {
    const auto& ev = *static_cast<const seamless::AgentClientEvent*>(agentClientEvent);
    if (const auto* p = std::get_if<seamless::PresenceChanged>(&ev)) {
        std::vector<v1::PresenceClient> next;
        for (const auto& ci : p->clients) {
            if (next.size() >= 16)
                break;
            v1::PresenceClient pc;
            pc.set_id(cleanText(ci.id, 64));
            pc.set_name(cleanText(ci.name, 64));
            // Another client's colour is drawn as local chrome: anything that is not #rrggbb is dropped.
            if (auto rgb = seamless::Rgb::parseHex(ci.color))
                pc.set_color(rgb->toHex());
            pc.set_input(ci.input);
            pc.set_self(ci.self || ci.id == client_.id());
            next.push_back(std::move(pc));
        }
        s.presence = std::move(next);
        count("presence_changes");
        publishPresence(s);
        restampWindows(s);
        return true;
    }
    if (const auto* f = std::get_if<seamless::FocusOwnerChanged>(&ev)) {
        // The tracker reports the same change as a WindowEvent (RemoteWindow::focusClient); this keeps
        // core right even when only the owner changed on an otherwise unchanged window.
        auto it = s.windows.find(f->window);
        if (it != s.windows.end() && it->second.focus_client_id() != f->client) {
            it->second.set_focus_client_id(f->client.substr(0, 64));
            stampWindow(s, &it->second);
            broadcastWindow(s, it->second, false);
        }
        count("focus_owner_changes");
        return true;
    }
    if (const auto* ic = std::get_if<seamless::WindowIconReceived>(&ev)) {
        const auto& icon = ic->icon;
        const bool sane =
            icon.width > 0 && icon.height > 0 && icon.width <= 256 && icon.height <= 256 &&
            icon.argb.size() == static_cast<std::size_t>(icon.width) * static_cast<std::size_t>(icon.height) * 4;
        if (sane && s.windows.count(icon.id)) {
            auto& slot = s.windowIcons[icon.id];
            slot.serial = icon.serial;
            slot.width = static_cast<std::uint32_t>(icon.width);
            slot.height = static_cast<std::uint32_t>(icon.height);
            slot.argb.assign(reinterpret_cast<const char*>(icon.argb.data()), icon.argb.size());
            count("desktop_icons_received");
        }
        // Everybody waiting for this window's icon is answered now (the result line follows).
        for (auto it = s.agentPending.begin(); it != s.agentPending.end();) {
            if (it->second.kind != SessionRt::AgentPending::Kind::Icon || it->second.window != icon.id) {
                ++it;
                continue;
            }
            if (auto* c = clientBySerial(it->second.clientSerial)) {
                v1::Response r;
                r.set_request_id(it->second.requestId);
                auto* out = r.mutable_get_window_icon();
                out->set_session_id(s.key);
                out->set_window_id(icon.id);
                if (auto cached = s.windowIcons.find(icon.id); sane && cached != s.windowIcons.end()) {
                    out->set_serial(cached->second.serial);
                    out->set_width(cached->second.width);
                    out->set_height(cached->second.height);
                    out->set_format("argb32");
                    out->set_data(cached->second.argb);
                }
                sendResponse(*c, std::move(r));
            }
            it = s.agentPending.erase(it);
        }
        return true;
    }
    if (const auto* al = std::get_if<seamless::AppsListed>(&ev)) {
        std::vector<v1::AppInfo> apps;
        for (const auto& a : al->apps) {
            if (apps.size() >= kMaxApps)
                break;
            if (a.id.empty() || a.id.size() > 255)
                continue;
            v1::AppInfo out;
            out.set_id(a.id);
            out.set_name(cleanText(a.name, 128));
            out.set_generic_name(cleanText(a.genericName, 128));
            out.set_comment(cleanText(a.comment, 256));
            for (const auto& cat : a.categories) {
                if (out.categories_size() >= 16)
                    break;
                out.add_categories(cleanText(cat, 48));
            }
            const bool png = a.iconFormat == seamless::IconFormat::Png,
                       argb = a.iconFormat == seamless::IconFormat::Argb32;
            const bool dims = a.iconWidth > 0 && a.iconHeight > 0 && a.iconWidth <= 256 && a.iconHeight <= 256;
            if (!a.icon.empty() && a.icon.size() <= kMaxAppIconBytes && dims &&
                (png || (argb && a.icon.size() == static_cast<std::size_t>(a.iconWidth) *
                                                      static_cast<std::size_t>(a.iconHeight) * 4))) {
                out.set_icon(a.icon.data(), a.icon.size());
                out.set_icon_format(png ? "png" : "argb32");
                out.set_icon_width(static_cast<std::uint32_t>(a.iconWidth));
                out.set_icon_height(static_cast<std::uint32_t>(a.iconHeight));
            }
            apps.push_back(std::move(out));
        }
        appsCache_[s.endpointKey] = std::move(apps);
        count("desktop_app_lists");
        auto it = s.agentPending.find(al->req);
        if (it != s.agentPending.end() && it->second.kind == SessionRt::AgentPending::Kind::Apps) {
            if (auto* c = clientBySerial(it->second.clientSerial)) {
                v1::Response r;
                r.set_request_id(it->second.requestId);
                fillAppsPage(s.endpointKey, 0, it->second.withoutIcons, false, r.mutable_list_apps());
                sendResponse(*c, std::move(r));
            }
            s.agentPending.erase(it);
        }
        return true;
    }
    if (const auto* hs = std::get_if<seamless::HostStatsUpdated>(&ev)) {
        const auto& st = hs->stats;
        const auto finite = [](double v, double max) { return std::isfinite(v) ? std::clamp(v, 0.0, max) : 0.0; };
        auto& h = s.hostStats;
        h.set_hostname(cleanText(st.hostname, 255));
        h.set_load1(finite(st.load1, 1e6));
        h.set_load5(finite(st.load5, 1e6));
        h.set_load15(finite(st.load15, 1e6));
        h.set_cpus(std::min<std::uint32_t>(st.cpus, 65536));
        h.set_cpu_percent(finite(st.cpuPercent, 100.0));
        h.set_mem_total(st.memTotal);
        h.set_mem_available(std::min(st.memAvailable, st.memTotal));
        h.set_swap_total(st.swapTotal);
        h.set_swap_free(std::min(st.swapFree, st.swapTotal));
        h.set_uptime_s(st.uptimeSeconds);
        h.set_windows(st.windows);
        h.set_sampled_unix_ms(persist::nowMs());
        count("host_stats_samples");
        publishHostStats(s);
        return true;
    }
    return false;
}

void Core::agentRequestCompleted(SessionRt& s, std::uint64_t req, bool ok, const std::string& error) {
    auto it = s.agentPending.find(req);
    if (it == s.agentPending.end())
        return;
    const SessionRt::AgentPending p = it->second;
    s.agentPending.erase(it);
    auto* c = clientBySerial(p.clientSerial);
    const std::string why = cleanText(error, 120);
    using K = SessionRt::AgentPending::Kind;
    switch (p.kind) {
        case K::Launch:
            count(ok ? "desktop_app_launch_ok" : "desktop_app_launch_failed");
            if (!ok)
                log::warn(kLog, "app.launch_failed", {{"session", s.id.toString()}, {"reason", why}});
            if (!c)
                break;
            if (ok)
                sendOk(*c, p.requestId);
            else if (why == "unknown_app")
                sendError(*c, p.requestId, Error{ErrorCode::NotFound, "the endpoint has no application with that id"});
            else
                sendError(*c, p.requestId,
                          Error{ErrorCode::Unavailable, "the endpoint could not launch the application (" + why + ")"});
            break;
        case K::Apps:  // a successful listing was answered by AppsListed already
            if (c)
                sendError(*c, p.requestId,
                          Error{ErrorCode::Unavailable, "the agent did not list its applications (" + why + ")"});
            break;
        case K::Icon: {
            if (!c)
                break;
            if (!ok && why != "no_icon") {
                sendError(*c, p.requestId,
                          Error{ErrorCode::Unavailable, "the agent did not deliver the icon (" + why + ")"});
                break;
            }
            v1::Response r;  // "no_icon" (or a result without an icon line): the window has none
            r.set_request_id(p.requestId);
            r.mutable_get_window_icon()->set_session_id(s.key);
            r.mutable_get_window_icon()->set_window_id(p.window);
            sendResponse(*c, std::move(r));
            break;
        }
    }
}

// The agent connection ended (or is being replaced): nobody is left waiting, and nothing of the last
// connection is presented as current.
void Core::agentDesktopReset(SessionRt& s, const std::string& why) {
    for (const auto& [req, p] : s.agentPending)
        if (auto* c = clientBySerial(p.clientSerial))
            sendError(*c, p.requestId, Error{ErrorCode::Unavailable, why});
    s.agentPending.clear();
    s.windowIcons.clear();
    const bool hadPresence = !s.presence.empty();
    const bool wasV3 = s.agentProtocol != 0;
    s.presence.clear();
    s.agentProtocol = 0;
    s.agentMultiInput = s.agentAppAudio = s.agentApps = s.agentStats = s.agentIcons = s.agentPresence =
        s.agentWindowStates = false;
    s.statsIntervalSent = 0;
    s.hostStats.Clear();
    if (stopped_)
        return;
    if (hadPresence)
        publishPresence(s);
    if (wasV3)
        publishHostStats(s);
}

void Core::desktopTick() {
    const qint64 now = uptime_.elapsed();
    bool pending = false;
    for (auto& [k, s] : sessions_) {
        for (auto it = s->agentPending.begin(); it != s->agentPending.end();) {
            if (it->second.deadlineMs > now) {
                ++it;
                continue;
            }
            if (auto* c = clientBySerial(it->second.clientSerial))
                sendError(*c, it->second.requestId,
                          Error{ErrorCode::Timeout, "the seamless agent did not answer in time"});
            count("desktop_agent_timeouts");
            it = s->agentPending.erase(it);
        }
        pending = pending || !s->agentPending.empty();
    }
    if (statsLeaseUntilMs_ != 0 && statsLeaseUntilMs_ <= now) {
        statsLeaseUntilMs_ = 0;
        updateStatsDemand();
    }
    if (!pending && statsLeaseUntilMs_ == 0 && desktopTimer_)
        desktopTimer_->stop();
}

}  // namespace remotewm::core
