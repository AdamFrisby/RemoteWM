// Observability (design §34): per-session counters, GetDiagnostics and the redacted core
// document that `remotewm diagnostics collect` bundles. Never contains secrets, clipboard
// contents or keystrokes; host names, addresses and user names are replaced by stable
// aliases unless the export policy (include_names) keeps the endpoint display names.
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLibraryInfo>
#include <deque>
#include <mutex>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/ipc/auth.h"

namespace remotewm::core {

namespace {
std::mutex g_ringMutex;
std::deque<std::string> g_ring;
std::size_t g_ringMax = 0;

QString qs(const std::string& s) {
    return QString::fromStdString(s);
}

void replaceAll(std::string& text, const std::string& from, const std::string& to) {
    if (from.size() < 3)
        return;  // too short to be identifying; avoids mangling the JSON
    for (std::size_t pos = 0; (pos = text.find(from, pos)) != std::string::npos; pos += to.size())
        text.replace(pos, from.size(), to);
}

QJsonObject capsJson(const v1::Capabilities& c) {
    return QJsonObject{{"protocol", qs(v1::Protocol_Name(c.protocol()))},
                       {"mode", qs(v1::SessionMode_Name(c.mode()))},
                       {"dynamic_resolution", c.video().dynamic_resolution()},
                       {"multi_monitor", c.video().multi_monitor()},
                       {"remote_cursor", c.video().remote_cursor()},
                       {"unicode_text", c.input().unicode_text()},
                       {"physical_scancodes", c.input().physical_scancodes()},
                       {"clipboard_text", c.clipboard().text()},
                       {"audio_playback", c.audio().playback()},
                       {"audio_capture", c.audio().capture()},
                       {"suppress_output", c.session().suppress_output()},
                       {"encrypted_transport", c.identity().encrypted_transport()},
                       {"peer_verified", c.identity().peer_verified()},
                       {"seamless_windows", c.seamless_windows()}};
}
}  // namespace

void Core::installLogRing(std::size_t maxLines) {
    {
        std::lock_guard lock(g_ringMutex);
        g_ringMax = maxLines;
    }
    log::setSink([](log::Level, std::string_view, std::string_view, const std::string& line) {
        std::fputs((line + "\n").c_str(), stderr);
        std::lock_guard lock(g_ringMutex);
        g_ring.push_back(line.substr(0, 2048));
        while (g_ring.size() > g_ringMax)
            g_ring.pop_front();
    });
}

void Core::appendLogLine(const std::string& line) {
    if (line.empty())
        return;
    std::fputs((line + "\n").c_str(), stderr);
    std::lock_guard lock(g_ringMutex);
    if (g_ringMax == 0)
        return;
    g_ring.push_back(line.substr(0, 2048));
    while (g_ring.size() > g_ringMax)
        g_ring.pop_front();
}

std::vector<std::string> Core::recentLogLines() {
    std::lock_guard lock(g_ringMutex);
    return {g_ring.begin(), g_ring.end()};
}

void Core::noteFrame(SessionRt& s) {
    const qint64 now = uptime_.elapsed();
    ++s.framesRelayed;
    s.lastFrameMs = now;
    ++s.fpsWindowFrames;
    if (s.fpsWindowStartMs == 0)
        s.fpsWindowStartMs = now;
    if (const qint64 span = now - s.fpsWindowStartMs; span >= 1000) {
        s.relayFpsX10 = static_cast<std::uint32_t>(s.fpsWindowFrames * 10000 / static_cast<std::uint64_t>(span));
        s.fpsWindowStartMs = now;
        s.fpsWindowFrames = 0;
    }
}

void Core::noteState(SessionRt& s) {
    s.stateSinceMs = uptime_.elapsed();
}

void Core::fillDiagnostics(const v1::GetDiagnosticsRequest& req, v1::GetDiagnosticsResponse* d) {
    const qint64 now = uptime_.elapsed();
    for (const auto& [k, v] : counters_)
        (*d->mutable_counters())[k] = v;
    (*d->mutable_counters())["clients"] = static_cast<std::int64_t>(clients_.size());
    (*d->mutable_counters())["sessions"] = static_cast<std::int64_t>(sessions_.size());
    (*d->mutable_counters())["async_tasks_pending"] = runner_ ? static_cast<std::int64_t>(runner_->pending()) : 0;
    std::int64_t restarts = 0, reconnects = 0;
    for (const auto& [k, s] : sessions_) {
        auto* m = d->add_session_metrics();
        m->set_session_id(k);
        m->set_endpoint_id(s->endpointKey);
        *m->mutable_metrics() = s->metrics;
        m->set_reconnect_count(s->reconnectCount);
        m->set_frames_relayed(s->framesRelayed);
        // A window with no frame for 2 s reads as 0 fps rather than the last busy second.
        m->set_relay_fps_x10(s->lastFrameMs >= 0 && now - s->lastFrameMs < 2000 ? s->relayFpsX10 : 0);
        m->set_input_forwarded(s->inputForwarded);
        m->set_input_dropped(s->inputDropped);
        m->set_input_route_latency_us_avg(
            s->routeLatencySamples ? static_cast<std::uint32_t>(s->routeLatencySumUs / s->routeLatencySamples) : 0);
        m->set_input_route_latency_us_max(s->routeLatencyMaxUs);
        m->set_worker_restarts(s->workerRestarts);
        m->set_state_duration_ms(static_cast<std::uint64_t>(std::max<qint64>(0, now - s->stateSinceMs)));
        m->set_visibility(session::isConnected(s->sm.state()) ? effectiveTier(*s) : v1::VISIBILITY_TIER_DISCONNECTED);
        m->set_state(static_cast<v1::SessionState>(static_cast<int>(s->sm.state()) + 1));
        m->set_frames_dropped(s->metrics.frames_dropped());
        restarts += s->workerRestarts;
        reconnects += s->reconnectCount;
    }
    (*d->mutable_counters())["worker_restarts"] = restarts;
    (*d->mutable_counters())["session_reconnects"] = reconnects;

    // Aliases: endpoint-1, endpoint-2, ... in id order (stable for one store).
    std::map<std::string, std::string> aliasOf;
    for (const auto& [k, e] : endpoints_)
        aliasOf[k] = "endpoint-" + std::to_string(aliasOf.size() + 1);

    if (req.include_audit()) {
        storage::AuditQuery q;
        q.limit = std::clamp<std::int64_t>(req.audit_limit(), 1, 1000);
        if (auto rows = store_->audit.query(q)) {
            for (const auto& row : *rows) {
                auto* a = d->add_audit();
                a->set_unix_ms(row.timestamp);
                const auto meta = QJsonDocument::fromJson(QByteArray::fromStdString(row.metadataJson)).object();
                const std::string action = meta.value("action").toString().toStdString();
                a->set_action(action);
                a->set_category(action.substr(0, action.find('.')));
                if (row.endpointId)
                    a->set_endpoint_id(row.endpointId->value.toBytes());
                if (row.sessionId)
                    a->set_session_id(row.sessionId->value.toBytes());
                a->set_detail(row.metadataJson);
            }
        }
    }

    QJsonObject doc;
    doc["format"] = "remotewm-core-diagnostics/2";
    doc["redaction"] =
        req.include_names()
            ? "no secrets, clipboard contents or keystrokes; addresses and user names removed; endpoint display names "
              "kept"
            : "no secrets, clipboard contents or keystrokes; host names, addresses and user names replaced by aliases";
    doc["versions"] = QJsonObject{{"core", kCoreVersion},
                                  {"schema", static_cast<int>(ipc::kSchemaVersion)},
                                  {"qt", QString::fromLatin1(qVersion())},
                                  {"build", QStringLiteral(__DATE__ " " __TIME__)},
                                  {"compiler", QStringLiteral(__VERSION__)}};
    int schema = 0;
    if (auto v = store_->schemaVersion())
        schema = *v;
    doc["database"] =
        QJsonObject{{"schema_version", schema}, {"integrity_ok", store_->integrityCheck(true).has_value()}};
    doc["vault"] = QJsonObject{{"sealer", options_.vaultSealer}, {"unlocked", vault_ && vault_->isUnlocked()}};
    QJsonObject settings;
    {
        google::protobuf::Map<std::string, std::string> pol;
        fillPolicy(&pol);
        for (const auto& [k, v] : pol)
            settings[qs(k)] = qs(v);
    }
    settings["restore_on_start_option"] = options_.restoreOnStart;
    settings["watch_desktop_lock"] = options_.watchDesktopLock;
    doc["settings"] = settings;
    doc["state"] = QJsonObject{{"shield_active", shieldActive()},
                               {"controller_locked", controllerLocked_},
                               {"sleeping", sleeping_},
                               {"uptime_ms", static_cast<double>(now)},
                               {"audio_mode", audio::toString(audio_.mode())},
                               {"workspaces", static_cast<int>(workspaces_.size())},
                               {"relays_enrolled", static_cast<int>(companionViews().size())},
                               {"projections", static_cast<int>(projections_.size())},
                               {"active_workspace_set", !activeWorkspace_.empty()}};
    QJsonArray displays;  // topology description without serial numbers
    for (const auto& disp : displayTopology_.displays())
        displays.append(QJsonObject{{"width", static_cast<int>(disp.geometry().width())},
                                    {"height", static_cast<int>(disp.geometry().height())},
                                    {"x", disp.geometry().x()},
                                    {"y", disp.geometry().y()},
                                    {"scale", disp.scale()},
                                    {"primary", disp.primary()},
                                    {"rotation", static_cast<int>(disp.rotation_degrees())}});
    doc["topology"] = QJsonObject{{"displays", displays},
                                  {"profiles", static_cast<int>(topologies_.size())},
                                  {"active_profile_set", !activeTopology_.empty()}};
    QJsonArray eps;
    for (const auto& [k, e] : endpoints_) {
        const v1::ConnectionProfile* p = nullptr;
        for (const auto& cp : e.profiles())
            if (!p || cp.is_default())
                p = &cp;
        QJsonObject o{
            {"id", qs(persist::idFromBytes<EndpointId>(k).toString())},
            {"alias", qs(aliasOf[k])},
            {"os", qs(v1::OsFamily_Name(e.os_family()))},
            {"trust_zone", qs(v1::TrustZone_Name(e.trust_zone()))},
            {"protocol", qs(p ? v1::Protocol_Name(p->protocol()) : std::string())},
            {"persistence", qs(p ? std::string(domain::toString(persistenceOf(e, *p))) : std::string())},
            {"wake_configured", e.has_wake_on_lan() && !e.wake_on_lan().mac_address().empty()},
            {"wake_via_relay", !e.wake_on_lan().relay_id().empty() || !e.wake_on_lan().relay_address().empty()},
            {"credential_linked", p && !p->credential_id().empty()},
            {"address_count", e.addresses_size()}};
        if (req.include_names())
            o["display_name"] = qs(e.display_name());
        eps.append(o);
    }
    doc["endpoints"] = eps;
    QJsonArray sess;
    for (const auto& [k, s] : sessions_) {
        QJsonObject o{
            {"id", qs(s->id.toString())},
            {"endpoint", qs(aliasOf[s->endpointKey])},
            {"state", qs(std::string(session::toString(s->sm.state())))},
            {"tier", qs(v1::VisibilityTier_Name(
                         session::isConnected(s->sm.state()) ? effectiveTier(*s) : v1::VISIBILITY_TIER_DISCONNECTED))},
            {"state_duration_ms", static_cast<double>(std::max<qint64>(0, now - s->stateSinceMs))},
            {"reconnects", static_cast<int>(s->reconnectCount)},
            {"worker_restarts", static_cast<int>(s->workerRestarts)},
            {"frames_relayed", static_cast<double>(s->framesRelayed)},
            {"relay_fps", s->lastFrameMs >= 0 && now - s->lastFrameMs < 2000 ? s->relayFpsX10 / 10.0 : 0.0},
            {"worker_fps", s->metrics.current_fps_x10() / 10.0},
            {"frames_dropped", static_cast<double>(s->metrics.frames_dropped())},
            {"decode_time_us_avg", static_cast<int>(s->metrics.decode_time_us_avg())},
            {"rtt_ms", static_cast<int>(s->metrics.round_trip_ms())},
            {"worker_rss_bytes", static_cast<double>(s->metrics.rss_bytes())},
            {"input_forwarded", static_cast<double>(s->inputForwarded)},
            {"input_dropped", static_cast<double>(s->inputDropped)},
            {"input_route_latency_us_avg",
             s->routeLatencySamples ? static_cast<double>(s->routeLatencySumUs / s->routeLatencySamples) : 0.0},
            {"input_route_latency_us_max", static_cast<double>(s->routeLatencyMaxUs)},
            {"worker_input_latency_us_avg", static_cast<int>(s->metrics.input_latency_us_avg())},
            {"audio", qs(s->audio.action())},
            {"remote_locked", s->remoteLocked},
            {"last_error_code", qs(v1::ErrorCode_Name(s->lastError.code()))}};
        if (s->haveCaps)
            o["capabilities"] = capsJson(s->caps);
        sess.append(o);
    }
    doc["sessions"] = sess;
    doc["clipboard"] = QJsonDocument::fromJson(QByteArray::fromStdString(broker_.diagnosticsJson())).object();

    // Everything free-form below goes through the alias pass: nothing that names a host,
    // an address or a user survives, whatever a log statement or an error message contained.
    std::vector<std::pair<std::string, std::string>> redactions;
    for (const auto& [k, e] : endpoints_) {
        const std::string& alias = aliasOf[k];
        if (!req.include_names()) {
            redactions.emplace_back(e.display_name(), alias);
            redactions.emplace_back(e.alias(), alias);
        }
        for (const auto& a : e.addresses())
            redactions.emplace_back(a, alias + "-address");
        redactions.emplace_back(e.wake_on_lan().mac_address(), alias + "-mac");
        redactions.emplace_back(e.wake_on_lan().relay_address(), alias + "-relay");
        redactions.emplace_back(e.wake_on_lan().broadcast_address(), alias + "-broadcast");
        for (const auto& p : e.profiles()) {
            redactions.emplace_back(p.host(), alias + "-address");
            redactions.emplace_back(p.gateway_host(), alias + "-gateway");
            redactions.emplace_back(p.username(), "user");
            redactions.emplace_back(p.domain(), "domain");
        }
    }
    for (const auto& r : companionViews()) {
        redactions.emplace_back(r.record.address.host, "relay-address");
        redactions.emplace_back(r.name, "relay");
        redactions.emplace_back(r.record.name, "relay");
    }
    for (const auto& [k, pr] : projections_) {
        redactions.emplace_back(pr->p.alias(), "projection");
        redactions.emplace_back(pr->p.source_name(), "desktop");
    }
    if (auto creds = persist::loadCredentials(*store_))
        for (const auto& c : *creds) {
            redactions.emplace_back(c.username(), "user");
            redactions.emplace_back(c.name(), "credential");
        }
    redactions.emplace_back(QDir::homePath().toStdString(), "~");
    redactions.emplace_back(qEnvironmentVariable("USER").toStdString(), "user");
    // Longest first so a short name inside a longer one cannot leave a fragment behind.
    std::sort(redactions.begin(), redactions.end(),
              [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    auto redact = [&](std::string text) {
        for (const auto& [from, to] : redactions)
            replaceAll(text, from, to);
        return text;
    };

    if (req.include_logs()) {
        QJsonArray logs;
        for (const auto& line : recentLogLines())
            logs.append(qs(redact(line)));
        doc["recent_logs"] = logs;
    }
    QJsonArray lastErrors;
    for (const auto& [k, s] : sessions_)
        if (s->lastError.code() != v1::ERROR_CODE_OK)
            lastErrors.append(QJsonObject{{"endpoint", qs(aliasOf[s->endpointKey])},
                                          {"code", qs(v1::ErrorCode_Name(s->lastError.code()))},
                                          {"message", qs(redact(s->lastError.message()))}});
    doc["last_errors"] = lastErrors;
    d->set_json(QJsonDocument(doc).toJson(QJsonDocument::Compact).toStdString());
    // Audit rows are metadata by construction (§32.6); still pass their detail through the aliases.
    for (auto& a : *d->mutable_audit())
        a.set_detail(redact(a.detail()));
}

}  // namespace remotewm::core
