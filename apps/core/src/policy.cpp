// Session policy (design §14): persistence policies, controller-lock policy, workspace
// activation, end-of-day behaviour and morning restore. Decisions come from libs/session
// (decidePersistence, onControllerLock, framePolicyFor); this file feeds them core's state
// and executes the outcome.
#include <QJsonArray>
#include <QJsonDocument>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"

namespace remotewm::core {

using session::SessionState;
namespace {
const char* kLog = "core.policy";

std::string jsonString(const std::string& v) {
    return QJsonDocument(QJsonArray{QString::fromStdString(v)}).toJson(QJsonDocument::Compact).toStdString();
}
std::string fromJsonString(const std::string& json) {
    return QJsonDocument::fromJson(QByteArray::fromStdString(json)).array().at(0).toString().toStdString();
}
std::string lowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
const std::pair<const char*, v1::TrustZone> kZones[] = {{"personal", v1::TRUST_ZONE_PERSONAL},
                                                        {"work", v1::TRUST_ZONE_WORK},
                                                        {"restricted", v1::TRUST_ZONE_RESTRICTED},
                                                        {"untrusted", v1::TRUST_ZONE_UNTRUSTED},
                                                        {"custom", v1::TRUST_ZONE_CUSTOM}};
}  // namespace

// ---------------- settings ----------------

void Core::loadPolicySettings() {
    auto get = [&](const char* key) -> std::string {
        auto v = store_->settings.value(key);
        return v && *v ? fromJsonString(**v) : std::string();
    };
    // Stored values were validated when set; an unreadable value keeps the secure default.
    for (const char* key :
         {"lock_policy", "sensitive_zones", "end_of_day", "restore_on_start", "controller_trust_zone"}) {
        const std::string v = get((std::string("policy.") + key).c_str());
        if (!v.empty())
            (void)setPolicy(key, v);
    }
}

void Core::fillPolicy(ResultMap* out) const {
    (*out)["lock_policy"] = std::string(domain::toString(lockPolicy_));
    std::string zones;
    for (const auto& [name, zone] : kZones)
        if (sensitiveZones_.count(zone))
            zones += (zones.empty() ? "" : ",") + std::string(name);
    (*out)["sensitive_zones"] = zones;
    (*out)["end_of_day"] = endOfDayPolicy_;
    (*out)["restore_on_start"] = restoreSetting_ ? "true" : "false";
    (*out)["controller_trust_zone"] = clipboard::toString(controllerZone_);
}

Status Core::setPolicy(const std::string& key, const std::string& valueIn) {
    const std::string value = lowerCopy(valueIn);
    if (key == "lock_policy") {
        domain::ControllerLockPolicy p;
        if (!domain::fromString(value, p))
            return fail(ErrorCode::InvalidArgument,
                        "lock_policy must be shielded_persistence, disconnect_sensitive or disconnect_all");
        lockPolicy_ = p;
    } else if (key == "sensitive_zones") {
        std::set<int> zones;
        std::size_t start = 0;
        while (start <= value.size()) {
            const auto comma = std::min(value.find(',', start), value.size());
            const std::string name = value.substr(start, comma - start);
            start = comma + 1;
            if (name.empty() || name == "none")
                continue;
            bool known = false;
            for (const auto& [n, z] : kZones)
                if (name == n) {
                    zones.insert(z);
                    known = true;
                }
            if (!known)
                return fail(ErrorCode::InvalidArgument,
                            "unknown trust zone '" + name + "' (personal, work, restricted, untrusted, custom)");
        }
        sensitiveZones_ = std::move(zones);
    } else if (key == "end_of_day") {
        if (value != "keep" && value != "disconnect_all" && value != "disconnect_sensitive")
            return fail(ErrorCode::InvalidArgument, "end_of_day must be keep, disconnect_all or disconnect_sensitive");
        endOfDayPolicy_ = value;
    } else if (key == "restore_on_start") {
        if (value != "true" && value != "false")
            return fail(ErrorCode::InvalidArgument, "restore_on_start must be true or false");
        restoreSetting_ = value == "true";
    } else if (key == "controller_trust_zone") {
        auto z = clipboard::parseTrustZone(value);
        if (!z)
            return fail(ErrorCode::InvalidArgument,
                        "controller_trust_zone must be personal, work, production, lab or untrusted");
        controllerZone_ = *z;
    } else {
        return fail(ErrorCode::NotFound,
                    "unknown policy key '" + key.substr(0, 64) +
                        "' (lock_policy, sensitive_zones, end_of_day, restore_on_start, controller_trust_zone)");
    }
    return store_->settings.set("policy." + key, jsonString(value));
}

// ---------------- persistence (§14.2) ----------------

domain::PersistencePolicy Core::persistenceOf(const v1::Endpoint& e, const v1::ConnectionProfile& p) const {
    v1::PersistencePolicy pp = p.persistence_policy();
    if (pp == v1::PERSISTENCE_POLICY_UNSPECIFIED) {
        // A workspace may set the policy for endpoints that have none of their own.
        auto wit = workspaces_.find(activeWorkspace_);
        if (wit != workspaces_.end() && wit->second.activation_policy() != v1::PERSISTENCE_POLICY_UNSPECIFIED)
            for (const auto& t : wit->second.tiles())
                if (t.endpoint_id() == e.id())
                    pp = wit->second.activation_policy();
    }
    if (pp == v1::PERSISTENCE_POLICY_UNSPECIFIED || pp > v1::PERSISTENCE_POLICY_NEVER_AUTO_CONNECT)
        return domain::PersistencePolicy::MaintainWhileControllerLoggedIn;  // recommended default
    return static_cast<domain::PersistencePolicy>(static_cast<int>(pp) - 1);
}

bool Core::inActiveWorkspace(const std::string& endpointKey) const {
    auto wit = workspaces_.find(activeWorkspace_);
    if (wit == workspaces_.end())
        return false;
    for (const auto& t : wit->second.tiles())
        if (t.endpoint_id() == endpointKey)
            return true;
    return false;
}

bool Core::isSensitive(const std::string& endpointKey, const v1::ConnectionProfile& p) const {
    if (p.persistence_policy() == v1::PERSISTENCE_POLICY_SENSITIVE_DISCONNECT_ON_LOCK)
        return true;
    auto it = endpoints_.find(endpointKey);
    return it != endpoints_.end() && sensitiveZones_.count(it->second.trust_zone()) > 0;
}

session::PersistenceDecision Core::persistenceDecision(const v1::Endpoint& e, const SessionRt* s) const {
    const v1::ConnectionProfile* profile = s ? &s->profile : nullptr;
    if (!profile)
        for (const auto& p : e.profiles())
            if (!profile || p.is_default())
                profile = &p;
    if (!profile)
        return {};
    const bool inWs = inActiveWorkspace(e.id());
    session::PersistenceContext c;
    c.controllerLocked = controllerLocked_;
    c.vaultUnlocked = vault_ && vault_->isUnlocked();
    c.workspaceActive = inWs;
    c.endpointNeeded = inWs || (s && s->everNeeded);
    c.tileVisible =
        inWs && (!s || (s->requestedTier != v1::VISIBILITY_TIER_HIDDEN_PERSISTENT && !s->outputSuppressedByUser));
    c.userRequestedConnect = s && s->userRequested;
    c.userDisconnected = s && (s->userDisconnected || s->endOfDay);
    return session::decidePersistence(persistenceOf(e, *profile), c);
}

// One pass over every endpoint: start what the policy wants connected, close what it no
// longer wants. Never blocks (connects and wakes are asynchronous). `deliberate` passes
// (workspace activation, unlock, resume, vault unlock, start) always try; incidental ones
// (tile reports, layout edits) leave an endpoint that just failed alone for a while, so an
// unreachable host is not hammered outside the reconnect backoff.
void Core::evaluatePersistence(const char* why, bool deliberate) {
    if (stopped_ || sleeping_)
        return;
    constexpr qint64 kAutoConnectCooldownMs = 30000;
    const qint64 now = uptime_.elapsed();
    std::vector<std::string> toConnect, toDisconnect;
    for (const auto& [key, e] : endpoints_) {
        SessionRt* s = sessionForEndpoint(key);
        if (s && inActiveWorkspace(key))
            s->everNeeded = true;
        const auto d = persistenceDecision(e, s);
        const bool offline = !s || s->sm.state() == SessionState::Offline;
        const bool cooling = !deliberate && s && s->lastError.code() != v1::ERROR_CODE_OK &&
                             s->lastAutoConnectMs >= 0 && now - s->lastAutoConnectMs < kAutoConnectCooldownMs;
        if (offline && d.autoConnect && !shieldActive() && !cooling)
            toConnect.push_back(key);
        else if (s && !offline && !d.wantConnected && !s->userRequested && s->sm.state() != SessionState::Disconnecting)
            toDisconnect.push_back(key);
    }
    for (const auto& key : toDisconnect)
        if (auto* s = sessionForEndpoint(key)) {
            log::info(kLog, "policy.disconnect", {{"session", s->id.toString()}, {"why", why}});
            count("policy_disconnects");
            disconnectSession(*s, v1::DISCONNECT_REASON_POLICY);
        }
    for (const auto& key : toConnect) {
        auto it = endpoints_.find(key);
        if (it == endpoints_.end())
            continue;
        log::info(kLog, "policy.auto_connect",
                  {{"endpoint", persist::idFromBytes<EndpointId>(key).toString()}, {"why", why}});
        count("policy_auto_connects");
        const v1::Endpoint copy = it->second;
        autoConnect(copy);
        if (auto* s = sessionForEndpoint(key)) {
            s->everNeeded = true;
            s->lastAutoConnectMs = now;
        }
    }
}

// §14.6: runs after the shield is up. Shielded Persistence keeps transports; Disconnect
// Sensitive drops sensitive / production profiles; Disconnect All drops everything. A profile
// with SensitiveDisconnectOnLock is dropped under every policy (SES-010).
void Core::applyLockPolicy() {
    std::vector<std::string> toDrop;
    for (auto& [k, s] : sessions_) {
        if (s->sm.state() == SessionState::Offline)
            continue;
        auto eit = endpoints_.find(s->endpointKey);
        if (eit == endpoints_.end())
            continue;
        session::LockTraits traits;
        traits.sensitiveProfile = isSensitive(s->endpointKey, s->profile);
        traits.persistence = persistenceOf(eit->second, s->profile);
        if (session::onControllerLock(lockPolicy_, traits).disconnect)
            toDrop.push_back(k);
    }
    for (const auto& k : toDrop)
        if (auto* s = sessionByKey(k)) {
            count("lock_disconnects");
            disconnectSession(*s, v1::DISCONNECT_REASON_CONTROLLER_LOCK);
        }
}

std::uint32_t Core::targetFpsFor(const SessionRt& s, v1::VisibilityTier tier) const {
    if (tier == v1::VISIBILITY_TIER_UNSPECIFIED || tier > v1::VISIBILITY_TIER_DISCONNECTED)
        return 0;
    session::FrameContext ctx;
    ctx.supportsSuppressOutput = s.haveCaps && s.caps.session().suppress_output();
    const auto fp = session::framePolicyFor(static_cast<domain::VisibilityTier>(static_cast<int>(tier) - 1), ctx);
    return fp.targetFps > 0 ? static_cast<std::uint32_t>(fp.targetFps) : 0;
}

// ---------------- workspace activation (§11.1) ----------------

Status Core::activateWorkspace(const std::string& workspaceKey, bool explicitByUser, ResultMap* result) {
    auto wit = workspaces_.find(workspaceKey);
    if (wit == workspaces_.end())
        return fail(ErrorCode::NotFound, "no such workspace");
    const v1::Workspace& w = wit->second;
    const std::string previous = activeWorkspace_;
    activeWorkspace_ = workspaceKey;
    (void)store_->settings.set("core.active_workspace",
                               jsonString(persist::idFromBytes<WorkspaceId>(workspaceKey).toString()));
    count("workspace_activations");

    // Visibility tiers (step 6): what the workspace does not show becomes HiddenPersistent —
    // suppressed, not disconnected (§38.5). What it shows returns to its reported tier.
    for (auto& [k, s] : sessions_) {
        const bool hidden = hiddenByActiveWorkspace(*s);
        if (explicitByUser)
            s->endOfDay = false;
        if (hidden == s->hiddenByWorkspace)
            continue;
        s->hiddenByWorkspace = hidden;
        if (hidden && focused_ == k)
            setFocus({});  // SES-002: hidden sessions cannot hold input
        applyVisibility(*s);
        publishSession(*s);
    }
    // Focus (steps 8-9): None until the user (or the shell, once the preferred tile is
    // input-ready) focuses deliberately. Core never focuses on its own.

    // Audio policy (step 7): per-workspace mode and pinned tiles.
    if (w.audio_mode() == v1::AUDIO_MODE_MUTED || w.audio_mode() == v1::AUDIO_MODE_DISABLED) {
        if (w.audio_mode() == v1::AUDIO_MODE_MUTED)
            (void)audio_.setMode(audio::AudioMode::MuteAll);
    } else if (w.audio_mode() == v1::AUDIO_MODE_FOLLOW_FOCUS) {
        (void)audio_.setMode(audio::AudioMode::FollowFocus);
    }
    for (const auto& t : w.tiles())
        if (auto* s = sessionForEndpoint(t.endpoint_id()); s && s->audioRegistered && t.audio_pinned())
            (void)audio_.setPinned(s->id, true);
    syncAudio();

    // Sessions (step 4): connect / wake what the workspace needs; never waits for the network.
    evaluatePersistence("workspace activated", true);

    v1::StateEvent ev;
    *ev.mutable_workspace_changed()->mutable_workspace() = decorated(w);
    ev.mutable_workspace_changed()->set_activated(true);
    broadcast(std::move(ev));
    if (auto pit = workspaces_.find(previous); pit != workspaces_.end() && previous != workspaceKey) {
        v1::StateEvent pe;
        *pe.mutable_workspace_changed()->mutable_workspace() = decorated(pit->second);
        broadcast(std::move(pe));
    }
    if (result) {
        (*result)["workspace"] = w.name();
        (*result)["tiles"] = std::to_string(w.tiles_size());
    }
    return {};
}

// §38.1 morning restore: the last active workspace comes back and its sessions start
// connecting (waking sleeping endpoints) as soon as core is up and the vault is unlocked.
void Core::restoreAtStart() {
    if (!options_.restoreOnStart || !restoreSetting_)
        return;
    if (auto v = store_->settings.value("core.active_workspace"); v && *v) {
        auto id = WorkspaceId::parse(fromJsonString(**v));
        if (id && workspaces_.count(id->value.toBytes())) {
            log::info(kLog, "workspace.restored_at_start", {{"workspace", id->toString()}});
            count("workspace_restores");
            (void)activateWorkspace(id->value.toBytes(), false, nullptr);
        }
    }
    // Sessions that were up when core last ran (a crash and restart, or a login after a logout without "end of
    // day"): connect them again; the workspace above may already have.
    if (auto v = store_->settings.value("core.wanted_endpoints"); v && *v) {
        const auto doc = QJsonDocument::fromJson(QByteArray::fromStdString(**v));
        int restored = 0;
        for (const auto& item : doc.array()) {
            auto id = EndpointId::parse(item.toString().toStdString());
            if (!id)
                continue;
            const auto it = endpoints_.find(id->value.toBytes());
            if (it == endpoints_.end())
                continue;
            if (auto* s = sessionForEndpoint(it->first); s && s->sm.state() != SessionState::Offline)
                continue;
            // As the user's own request: they asked for this session before the restart, and a policy pass (e.g.
            // "vault unlocked" right after start) must not disconnect it again for not being in a workspace.
            if (connectEndpoint(it->second, true))
                ++restored;
        }
        if (restored) {
            log::info(kLog, "sessions.restored_at_start", {{"count", restored}});
            count("session_restores");
        }
    }
}

void Core::scheduleSaveWantedSessions() {
    if (stopped_ || !store_)
        return;
    if (!wantedSaveTimer_) {
        wantedSaveTimer_ = new QTimer(this);
        wantedSaveTimer_->setSingleShot(true);
        wantedSaveTimer_->setInterval(2000);
        connect(wantedSaveTimer_, &QTimer::timeout, this, [this] {
            if (stopped_)
                return;  // shutting down: every session goes offline, which is not what the user wants next time
            QJsonArray ids;
            for (const auto& [k, s] : sessions_)
                if (s->projectionKey.empty() && !s->userStopped && s->sm.state() != SessionState::Offline)
                    ids.append(QString::fromStdString(persist::idFromBytes<EndpointId>(s->endpointKey).toString()));
            const std::string json = QJsonDocument(ids).toJson(QJsonDocument::Compact).toStdString();
            if (json == wantedSaved_)
                return;
            wantedSaved_ = json;
            (void)store_->settings.set("core.wanted_endpoints", json);
        });
    }
    if (!wantedSaveTimer_->isActive())
        wantedSaveTimer_->start();
}

// ---------------- end of day (§5.14) ----------------

// Closes remote TRANSPORTS only. Never logs out, locks, sleeps or powers off an endpoint.
Status Core::endOfDay(const Args& args, ResultMap* result) {
    auto it = args.find("mode");
    const std::string mode = it == args.end() || it->second.empty() ? endOfDayPolicy_ : lowerCopy(it->second);
    if (mode != "keep" && mode != "disconnect_all" && mode != "disconnect_sensitive")
        return fail(ErrorCode::InvalidArgument, "mode must be keep, disconnect_all or disconnect_sensitive");
    // Save the active workspace and the focus target so the next start / activation restores them.
    if (!activeWorkspace_.empty())
        (void)store_->settings.set("core.active_workspace",
                                   jsonString(persist::idFromBytes<WorkspaceId>(activeWorkspace_).toString()));
    if (auto* f = sessionByKey(focused_))
        (void)store_->settings.set("core.last_focus_endpoint",
                                   jsonString(persist::idFromBytes<EndpointId>(f->endpointKey).toString()));
    int closed = 0, kept = 0;
    std::vector<std::string> keys;
    for (auto& [k, s] : sessions_)
        keys.push_back(k);
    for (const auto& k : keys) {
        auto* s = sessionByKey(k);
        if (!s || s->sm.state() == SessionState::Offline)
            continue;
        const bool drop =
            mode == "disconnect_all" || (mode == "disconnect_sensitive" && isSensitive(s->endpointKey, s->profile));
        if (!drop) {
            ++kept;
            continue;
        }
        disconnectSession(*s, v1::DISCONNECT_REASON_POLICY);
        s->endOfDay = true;  // stays closed until the next explicit activation / connect
        ++closed;
    }
    if (mode != "keep")
        setFocus({});
    audit(storage::AuditEventType::PolicyChange, "session.end_of_day", {}, {},
          {{"mode", mode}, {"disconnected", std::to_string(closed)}, {"kept", std::to_string(kept)}});
    count("end_of_day_runs");
    (*result)["mode"] = mode;
    (*result)["disconnected"] = std::to_string(closed);
    (*result)["kept"] = std::to_string(kept);
    (*result)["note"] = "remote transports closed only; no endpoint was logged out or powered down";
    return {};
}

}  // namespace remotewm::core
