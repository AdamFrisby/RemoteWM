// remotewm-core: local API server, persistence wiring and command registry.
#include "core.h"

#include <QCoreApplication>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QStandardPaths>
#include <QThreadPool>
#include <QTimer>
#include <algorithm>
#include <filesystem>
#include <thread>

#include "dev_sealer.h"
#ifdef REMOTEWM_CORE_HAVE_LOCK_WATCHER
#include "lock_watcher.h"
#endif
#include "persist.h"
#include "remotewm/base/legacy_paths.h"
#include "remotewm/base/log.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/framing.h"
#include "remotewm/ipc/paths.h"
#include "remotewm/network/probe.h"

namespace remotewm::core {

using session::SessionState;
namespace {
const char* kLog = "core.api";

v1::ErrorCode protoCode(ErrorCode c) {
    return static_cast<v1::ErrorCode>(static_cast<int>(c) + 1);
}

std::string lowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string arg(const std::map<std::string, std::string>& a, const char* key) {
    auto it = a.find(key);
    return it == a.end() ? std::string() : it->second;
}
}  // namespace

Core::Core(Options options, QObject* parent) : QObject(parent), options_(std::move(options)) {
    uptime_.start();
    controllerId_ = ControllerId::generate();
}

Core::~Core() {
    stop();
    runner_.reset();  // joins a task that is still running; queued ones are dropped
}

Status Core::start() {
    dataDir_ = options_.dataDir;
#ifdef _WIN32
    if (dataDir_.isEmpty())  // %LOCALAPPDATA%\RemoteWM (ADR 0016): per user, not roaming (DPAPI blobs, pipes' state)
        dataDir_ = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/RemoteWM");
#endif
    if (dataDir_.isEmpty()) {
        const QByteArray xdg = qgetenv("XDG_DATA_HOME");
        const QString base = xdg.isEmpty() ? QDir::homePath() + "/.local/share" : QString::fromLocal8Bit(xdg);
        dataDir_ = base + "/remotewm";
        // State from before the RemoteWM rename lived in $XDG_DATA_HOME/rws: move it once (database, vault, companion
        // identities and enrolments), never over an existing new directory.
        (void)migrateLegacyPath((base + "/rws").toStdString(), dataDir_.toStdString());
    }
    if (auto s = ipc::ensurePrivateDir(dataDir_); !s)
        return s;
    (void)migrateLegacyDatabase(std::filesystem::path(dataDir_.toStdString()) / "rws.sqlite",
                                std::filesystem::path(dataDir_.toStdString()) / "remotewm.sqlite");
    storage::StoreOptions so;
    so.appVersion = kCoreVersion;
    auto store = storage::Store::open(std::filesystem::path(dataDir_.toStdString()) / "remotewm.sqlite", so);
    if (!store)
        return std::unexpected(store.error());
    store_ = std::move(*store);
    if (auto id = store_->settings.value("core.controller_id"); id && *id) {
        const auto doc = QJsonDocument::fromJson(QByteArray::fromStdString("[" + **id + "]"));
        if (auto parsed = ControllerId::parse(doc.array().at(0).toString().toStdString()))
            controllerId_ = *parsed;
    } else {
        (void)store_->settings.set("core.controller_id", "\"" + controllerId_.toString() + "\"");
    }
    loadClientIdentity();
    if (auto s = openVault(); !s)
        return s;
    if (auto s = reloadFromStore(); !s)
        return s;
    loadProjections();
    runner_ = std::make_unique<network::AsyncRunner>(4, 256);
    openCompanionStore();
    registerCommands();
    loadPolicySettings();
    initTransfers();

    socketPath_ = options_.socketPath.isEmpty() ? ipc::coreSocketPath() : options_.socketPath;
    server_ = new ipc::Server(this);
    connect(server_, &ipc::Server::newConnection, this, &Core::onClient);
    connect(server_, &ipc::Server::peerRejected, this, [this](quint32 uid, qint32) {
        count("clients_rejected_uid");
        log::warn(kLog, "client.rejected_uid", {{"uid", uid}});
    });
    if (auto s = server_->listen(socketPath_); !s)
        return s;
#ifdef REMOTEWM_CORE_HAVE_LOCK_WATCHER
    if (options_.watchDesktopLock) {
        auto* watcher = new LockWatcher({[this](bool locked) { handleControllerLock(locked); },
                                         [this](bool sleeping) { handlePrepareForSleep(sleeping); }},
                                        this);
        const QString sources = watcher->start();
        log::info(kLog, "lock_watcher.started",
                  {{"sources", sources.isEmpty() ? std::string("none") : sources.toStdString()}});
    }
#endif
    log::info(kLog, "core.started",
              {{"socket", socketPath_.toStdString()},
               {"data_dir", dataDir_.toStdString()},
               {"vault_sealer", options_.vaultSealer.toStdString()},
               {"vault_unlocked", vault_ && vault_->isUnlocked()},
               {"endpoints", endpoints_.size()}});
    // §38.1 morning restore: once the loop runs, bring back the last workspace and its sessions.
    QTimer::singleShot(0, this, [this] {
        if (!stopped_)
            restoreAtStart();
    });
    return {};
}

void Core::stop() {
    if (stopped_)
        return;
    stopped_ = true;
    stopTransfers();
    detachProjectionsAtShutdown();  // transports only; the companions keep the outputs and their applications
    if (runner_)
        runner_->shutdown();
    closeProjectionTunnels();
    std::vector<std::string> keys;
    for (auto& [k, s] : sessions_)
        keys.push_back(k);
    for (const auto& k : keys)
        if (auto* s = sessionByKey(k)) {
            s->userStopped = true;
            if (s->worker && s->proc) {  // orderly exit: Shutdown, then wait briefly before killing
                v1::CoreToWorker m;
                m.mutable_shutdown()->set_grace_ms(500);
                sendToWorker(*s, m);
                s->worker->flush(200);
                QProcess* p = s->proc;
                p->disconnect(this);
                p->waitForFinished(1500);
            }
            teardownWorker(*s, false);
            dropSurfaces(*s);
            if (s->server)
                s->server->close();
        }
    if (server_)
        server_->close();
    for (auto& [conn, c] : clients_) {
        conn->disconnect(this);
        conn->close();
    }
    clients_.clear();
    if (vault_)
        vault_->lock();
    log::info(kLog, "core.stopped");
}

Status Core::openVault() {
    const std::filesystem::path dir(dataDir_.toStdString());
    std::unique_ptr<vault::IKeySealer> sealer;
    const std::string kind = options_.vaultSealer.toStdString();
    if (kind == "secret-service") {
        // Opened on a helper thread (startVaultOpen): the keyring may show a dialog, which must not hold up start-up
        // (systemd's start timeout) or the event loop. A vault that does not exist yet is created when the first
        // password is saved, so a login without RemoteWM set up never raises the keyring's "create a wallet" wizard.
        if (std::filesystem::exists(dir / "vault.bin"))
            QTimer::singleShot(0, this, [this] { startVaultOpen("start"); });
        else
            vaultError_ = "no vault yet: it is created when the first password is saved";
        return {};
    } else if (kind == "passphrase-stdin") {
        *passphrase_ = options_.passphrase;
        vault::secureZero(options_.passphrase.data(), options_.passphrase.size());
        options_.passphrase.clear();
        auto holder = passphrase_;
        sealer = std::make_unique<vault::PassphraseSealer>(
            dir / "vault.key.sealed", [holder]() -> Result<vault::SecureBuffer> {
                if (holder->empty())
                    return fail(ErrorCode::Locked, "vault passphrase not provided");
                return vault::SecureBuffer::copyFromText(*holder);
            });
    } else if (kind == "insecure-dev-file") {
        log::warn(kLog, "vault.insecure_dev_sealer",
                  {{"warning", "vault key is stored UNPROTECTED on disk; tests and demos only"}});
        sealer = std::make_unique<InsecureDevFileSealer>(dir / "vault.key.INSECURE");
    } else {
        return fail(ErrorCode::InvalidArgument, "unknown --vault-sealer value");
    }
    vault_ = std::make_unique<vault::Vault>(dir / "vault.bin", std::move(sealer));
    auto st = vault_->fileExists() ? vault_->unlock() : vault_->create();
    if (!st) {
        vaultError_ = st.error().message;
        log::warn(kLog, "vault.locked", {{"reason", vaultError_}});
    }
    if (kind == "passphrase-stdin" && vault_->isUnlocked()) {
        vault::secureZero(passphrase_->data(), passphrase_->size());
        passphrase_->clear();
    }
    return {};
}

void Core::startVaultOpen(const char* why) {
    if (vaultOpening_ || (vault_ && vault_->isUnlocked()) || options_.vaultSealer != "secret-service" || stopped_)
        return;
    vaultOpening_ = true;
    vaultError_ = "waiting for the desktop wallet (Secret Service): answer its prompt if one is shown";
    log::info(kLog, "vault.opening", {{"why", std::string(why)}});
    const std::filesystem::path file = std::filesystem::path(dataDir_.toStdString()) / "vault.bin";
    QPointer<Core> self(this);
    // Detached: a dialog nobody answers must not block shutdown; the result is dropped if core is gone by then.
    std::thread([self, file] {
        std::unique_ptr<vault::Vault> v;
        std::string error;
        if (auto p = vault::probeOsKeySealer(); !p) {
            error = std::string(vault::osKeySealerName()) + " unavailable: " + p.error().message;
        } else {
            // Secret Service on Linux, DPAPI next to vault.bin on Windows (ADR 0016).
            v = std::make_unique<vault::Vault>(file, vault::makeOsKeySealer(file.parent_path(), "default"));
            auto st = v->fileExists() ? v->unlock() : v->create();
            if (!st)
                error = st.error().message;
        }
        auto holder = std::make_shared<std::unique_ptr<vault::Vault>>(std::move(v));
        if (auto* app = QCoreApplication::instance())
            QMetaObject::invokeMethod(
                app,
                [self, holder, error] {
                    if (self)
                        self->finishVaultOpen(std::move(*holder), error);
                },
                Qt::QueuedConnection);
    }).detach();
}

void Core::finishVaultOpen(std::unique_ptr<vault::Vault> v, const std::string& error) {
    vaultOpening_ = false;
    if (stopped_)
        return;
    if (v)
        vault_ = std::move(v);
    const bool unlocked = vault_ && vault_->isUnlocked();
    vaultError_ = unlocked ? std::string() : (error.empty() ? std::string("vault locked") : error);
    if (unlocked)
        log::info(kLog, "vault.opened");
    else
        log::warn(kLog, "vault.locked", {{"reason", vaultError_}});
    v1::StateEvent ev;
    ev.mutable_shield_changed()->set_shield_active(shieldActive());
    ev.mutable_shield_changed()->set_controller_locked(controllerLocked_);
    ev.mutable_shield_changed()->set_vault_locked(!unlocked);
    broadcast(std::move(ev));
    // Replay what waited, once: a failed open answers them with the reason instead of starting another attempt.
    auto waiters = std::move(vaultWaiters_);
    vaultWaiters_.clear();
    auto sessions = std::move(vaultWaitingSessions_);
    vaultWaitingSessions_.clear();
    vaultOpenRedispatch_ = true;
    for (auto& w : waiters) {
        if (auto* c = clientBySerial(w.clientSerial))
            handleRequest(*c, w.request);
        if (w.request.has_set_credential() && w.request.set_credential().has_secret()) {
            auto* sec = w.request.mutable_set_credential()->mutable_secret()->mutable_secret();
            vault::secureZero(sec->data(), sec->size());
        }
    }
    for (auto& [key, req] : sessions)
        if (auto* s = sessionByKey(key))
            onAuthRequested(*s, req);
    vaultOpenRedispatch_ = false;
    if (unlocked)
        evaluatePersistence("vault unlocked", true);  // §14.2: connect automatically after vault unlock
}

Status Core::reloadFromStore() {
    auto eps = persist::loadEndpoints(*store_);
    if (!eps)
        return std::unexpected(eps.error());
    endpoints_.clear();
    std::vector<seamless::HostColorAssigner::Assignment> restore;
    for (auto& e : *eps) {
        if (auto rgb = seamless::Rgb::parseHex(e.colour()))
            colors_.setOverride(persist::idFromBytes<EndpointId>(e.id()), *rgb);
        endpoints_[e.id()] = std::move(e);
    }
    auto wss = persist::loadWorkspaces(*store_);
    if (!wss)
        return std::unexpected(wss.error());
    workspaces_.clear();
    for (auto& w : *wss)
        workspaces_[w.id()] = std::move(w);
    sanitizeWorkspaceVariants();
    auto tops = persist::loadTopologies(*store_);
    if (!tops)
        return std::unexpected(tops.error());
    topologies_.clear();
    for (auto& t : *tops)
        topologies_[t.id()] = std::move(t);
    return {};
}

void Core::handleControllerLock(bool locked) {
    if (stopped_)
        return;
    count(locked ? "desktop_lock_signals" : "desktop_unlock_signals");
    setShield(shieldManual_, locked);
}

// §5.11 / SES-011. Sleep: shield (input released, pixels hidden, audio muted) and stop
// reconnect attempts, the network is about to disappear. Resume: lift the sleep shield (a
// desktop that locks on suspend keeps its own lock shield), re-establish every transport that
// died, and leave workspaces, tiles and the input target (none) exactly as they were.
void Core::handlePrepareForSleep(bool sleeping) {
    if (stopped_ || sleeping == sleeping_)
        return;
    sleeping_ = sleeping;
    if (sleeping) {
        count("desktop_sleep_signals");
        setShieldState(shieldManual_, controllerLocked_, true);
        for (auto& [k, s] : sessions_)
            s->reconnectTimer->stop();
        log::info(kLog, "controller.sleeping");
        return;
    }
    count("desktop_resume_signals");
    log::info(kLog, "controller.resumed");
    setShieldState(shieldManual_, controllerLocked_, false);
    for (auto& [k, s] : sessions_) {  // reconnect pass: do not wait out a long backoff after resume
        if (s->userStopped)
            continue;
        const auto st = s->sm.state();
        if (st != SessionState::Reconnecting &&
            !(st == SessionState::Probing && !s->workerLive && !s->wakeTimer->isActive()))
            continue;
        s->sched.reset();
        s->reconnectTimer->start(250);
    }
    evaluatePersistence("resume", true);
}

// The active workspace's tile list changed: re-derive which sessions it hides, then let the
// persistence policy connect / disconnect accordingly.
void Core::activeWorkspaceEdited() {
    for (auto& [k, s] : sessions_) {
        const bool hidden = hiddenByActiveWorkspace(*s);
        if (hidden == s->hiddenByWorkspace)
            continue;
        s->hiddenByWorkspace = hidden;
        if (hidden && focused_ == k)
            setFocus({});
        applyVisibility(*s);
        publishSession(*s);
    }
    evaluatePersistence("active workspace edited");
}

ClientState* Core::clientBySerial(std::uint64_t serial) {
    for (auto& [conn, c] : clients_)
        if (c.serial == serial)
            return &c;
    return nullptr;
}

// ---------------- events ----------------

void Core::broadcast(v1::StateEvent ev, Audience audience) {
    ev.set_sequence(++eventSeq_);
    ev.set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
    v1::CoreToClient out;
    *out.mutable_event() = std::move(ev);
    for (auto& [conn, c] : clients_) {
        if (!c.subscribed)
            continue;
        if (audience == Audience::Frames && !c.frames)
            continue;
        if (audience == Audience::Audit && !c.audit)
            continue;
        (void)conn->send(out);
    }
}

void Core::notify(const std::string& severity, const std::string& text, const std::string& endpointKey) {
    v1::StateEvent ev;
    ev.mutable_notification()->set_severity(severity);
    ev.mutable_notification()->set_text(text);
    ev.mutable_notification()->set_endpoint_id(endpointKey);
    broadcast(std::move(ev));
}

void Core::audit(storage::AuditEventType type, const std::string& action, const std::string& endpointKey,
                 const std::string& sessionKey, const std::map<std::string, std::string>& detail) {
    QJsonObject meta;  // metadata only (§32.6): never content, secrets or keystrokes
    meta["action"] = QString::fromStdString(action);
    for (const auto& [k, v] : detail)
        meta[QString::fromStdString(k)] = QString::fromStdString(v.substr(0, 256));
    storage::AuditEventRecord rec;
    rec.type = type;
    if (auto u = Uuid::fromBytes(endpointKey))
        rec.endpointId = EndpointId{*u};
    if (auto u = Uuid::fromBytes(sessionKey))
        rec.sessionId = SessionId{*u};
    rec.metadataJson = QJsonDocument(meta).toJson(QJsonDocument::Compact).toStdString();
    if (store_)
        (void)store_->audit.append(rec);
    count("audit_events");
    v1::StateEvent ev;
    auto* a = ev.mutable_audit();
    a->set_unix_ms(persist::nowMs());
    a->set_category(action.substr(0, action.find('.')));
    a->set_action(action);
    a->set_endpoint_id(endpointKey);
    a->set_session_id(sessionKey);
    a->set_detail(rec.metadataJson);
    broadcast(std::move(ev), Audience::Audit);
}

v1::FocusState Core::focusState() const {
    v1::FocusState f = reportedFocus_;
    f.set_session_id(focused_);
    f.set_workspace_id(activeWorkspace_);
    if (focused_.empty()) {
        f.clear_tile_id();
        f.set_window_id(0);
        f.set_input_captured(false);
    } else if (f.tile_id().empty()) {
        // Focus set by a command (slot/endpoint): name the tile showing that endpoint, preferring
        // the active workspace, so shells can highlight it.
        auto sit = sessions_.find(focused_);
        if (sit != sessions_.end()) {
            for (const auto& [wk, w] : workspaces_)
                for (const auto& t : w.tiles())
                    if ((sit->second->projectionKey.empty()
                             ? t.endpoint_id() == sit->second->endpointKey && t.projection_id().empty()
                             : t.projection_id() == sit->second->projectionKey) &&
                        (f.tile_id().empty() || wk == activeWorkspace_)) {
                        f.set_tile_id(t.id());
                        if (f.workspace_id().empty())
                            f.set_workspace_id(wk);
                    }
        }
    }
    return f;
}

void Core::fillStatus(v1::GetStatusResponse* out) const {
    out->set_core_version(kCoreVersion);
    out->set_vault_locked(!vault_ || !vault_->isUnlocked());
    out->set_controller_locked(controllerLocked_);
    out->set_shield_active(shieldActive());
    out->set_active_workspace_id(activeWorkspace_);
    *out->mutable_focus() = focusState();
    out->set_endpoint_count(static_cast<std::uint32_t>(endpoints_.size()));
    std::uint32_t connected = 0;
    for (const auto& [k, s] : sessions_)
        connected += session::isConnected(s->sm.state()) ? 1 : 0;
    out->set_connected_session_count(connected);
    out->set_uptime_ms(uptime_.elapsed());
    bool shell = false;
    for (const auto& [conn, c] : clients_)
        shell = shell || (c.kind == v1::CLIENT_KIND_SHELL && c.helloDone);
    out->set_shell_attached(shell);
    out->set_active_topology_profile_id(activeTopology_);
    out->set_audio_mode(audio::toString(audio_.mode()));
    out->set_lock_policy(std::string(domain::toString(lockPolicy_)));
    out->set_sleeping(sleeping_);
    out->set_end_of_day_policy(endOfDayPolicy_);
    *out->mutable_client() = client_;
}

v1::Endpoint Core::decorated(const v1::Endpoint& e) const {
    v1::Endpoint out = e;
    auto* st = out.mutable_status();
    st->Clear();
    if (const auto comp = companionForEndpoint(e.id()))
        for (auto sc : comp->record.grantedScopes)
            st->add_companion_scopes(companion_client::toString(sc));
    for (const auto& [k, s] : sessions_) {
        if (s->endpointKey != e.id() || !s->projectionKey.empty())
            continue;
        st->set_seamless_mode(s->seamlessMode);
        st->set_seamless_detail(seamlessDetailText(*s));
        st->add_session_ids(k);
        if (session::isConnected(s->sm.state()))
            st->set_reachability(v1::REACHABILITY_REACHABLE);
        else if (s->sm.state() == SessionState::Waking || s->sm.state() == SessionState::Probing)
            st->set_reachability(v1::REACHABILITY_WAKING);
        if (s->lastError.code() != v1::ERROR_CODE_OK)
            *st->mutable_last_error() = s->lastError;
        if (s->connectedSinceMs)
            st->set_last_seen_unix_ms(s->connectedSinceMs);
    }
    fillTier(e, st);
    fillStreamStatus(e, st);
    return out;
}

v1::Workspace Core::decorated(const v1::Workspace& w) const {
    v1::Workspace out = w;
    out.set_active(w.id() == activeWorkspace_);
    for (auto& t : *out.mutable_tiles()) {
        for (const auto& [k, s] : sessions_) {
            // A projection tile (Tile.projection_id) is bound to that projection's transport session.
            if (t.projection_id().empty() ? (s->endpointKey != t.endpoint_id() || !s->projectionKey.empty())
                                          : s->projectionKey != t.projection_id())
                continue;
            t.set_session_id(k);
            t.set_visibility(session::isConnected(s->sm.state()) ? effectiveTier(*s)
                                                                 : v1::VISIBILITY_TIER_DISCONNECTED);
        }
    }
    return out;
}

void Core::fillSnapshot(v1::Snapshot* out, const ClientState* viewer) {
    fillStatus(out->mutable_status());
    for (const auto& [k, e] : endpoints_)
        *out->add_endpoints() = decorated(e);
    for (const auto& [k, w] : workspaces_)
        *out->add_workspaces() = decorated(w);
    for (const auto& [k, t] : topologies_)
        *out->add_topologies() = decorated(t);
    for (const auto& [k, s] : sessions_)
        *out->add_sessions() = toProto(*s, viewer);
    for (const auto& [k, pr] : projections_)
        *out->add_projections() = toProto(*pr);
}

// The snapshot as this client may see it (Session.surfaces / RemoteWindow.surface_id depend on
// what it subscribed with).
void Core::sendSnapshot(ClientState& c) {
    v1::CoreToClient out;
    auto* ev = out.mutable_event();
    ev->set_sequence(++eventSeq_);
    ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
    fillSnapshot(ev->mutable_snapshot(), &c);
    (void)c.conn->send(out);
}

void Core::publishEndpoint(const std::string& endpointKey, bool removed) {
    auto it = endpoints_.find(endpointKey);
    v1::StateEvent ev;
    if (it != endpoints_.end())
        *ev.mutable_endpoint_changed()->mutable_endpoint() = decorated(it->second);
    else
        ev.mutable_endpoint_changed()->mutable_endpoint()->set_id(endpointKey);
    ev.mutable_endpoint_changed()->set_removed(removed);
    broadcast(std::move(ev));
}

// ---------------- edits ----------------

const v1::Endpoint* Core::resolveEndpoint(const std::string& ref) const {
    if (ref.empty()) {
        auto it = sessions_.find(focused_);
        if (it == sessions_.end())
            return nullptr;
        auto e = endpoints_.find(it->second->endpointKey);
        return e == endpoints_.end() ? nullptr : &e->second;
    }
    if (auto u = Uuid::parse(ref)) {
        auto e = endpoints_.find(u->toBytes());
        if (e != endpoints_.end())
            return &e->second;
    }
    for (const auto& [k, e] : endpoints_)
        if (!e.alias().empty() && e.alias() == ref)
            return &e;
    const v1::Endpoint* found = nullptr;
    for (const auto& [k, e] : endpoints_) {
        if (lowerCopy(e.display_name()) != lowerCopy(ref))
            continue;
        if (found)
            return nullptr;  // ambiguous
        found = &e;
    }
    return found;
}

Result<v1::Endpoint> Core::upsertEndpoint(v1::Endpoint e) {
    if (e.display_name().empty() || e.display_name().size() > 256)
        return fail(ErrorCode::InvalidArgument, "endpoint display name is required (<= 256 bytes)");
    if (e.profiles_size() > 32 || e.addresses_size() > 32 || e.tags_size() > 64)
        return fail(ErrorCode::ResourceExhausted, "too many profiles/addresses/tags");
    const bool create = e.id().empty() || persist::idFromBytes<EndpointId>(e.id()).isNil();
    if (create)
        e.set_id(EndpointId::generate().value.toBytes());
    else if (!endpoints_.count(e.id()))
        return fail(ErrorCode::NotFound, "no such endpoint");
    e.clear_status();
    for (auto& p : *e.mutable_profiles()) {
        if (persist::idFromBytes<ConnectionProfileId>(p.id()).isNil())
            p.set_id(ConnectionProfileId::generate().value.toBytes());
        p.set_endpoint_id(e.id());
        if (auto st = normaliseRemoteApps(p); !st)
            return std::unexpected(st.error());
    }
    railFallback_.erase(e.id());  // a changed profile may allow RemoteApp again
    const auto id = persist::idFromBytes<EndpointId>(e.id());
    if (auto rgb = seamless::Rgb::parseHex(e.colour())) {
        colors_.setOverride(id, *rgb);
        e.set_colour(rgb->toHex());
    } else if (!e.colour().empty()) {
        return fail(ErrorCode::InvalidArgument, "colour must be #rrggbb");
    } else {
        e.set_colour(colors_.colorFor(id).rgb.toHex());  // stable host colour, persisted on the endpoint
    }
    if (!e.companion_id().empty() && e.companion_id().size() != 16)
        return fail(ErrorCode::InvalidArgument,
                    "companion_id must be the 16-byte id of an enrolled companion (ListRelays)");
    const bool companionChanged = !create && endpoints_[e.id()].companion_id() != e.companion_id();
    if (!create && e.last_fingerprint_sha256().empty())
        e.set_last_fingerprint_sha256(endpoints_[e.id()].last_fingerprint_sha256());
    if (auto s = persist::saveEndpoint(*store_, e); !s)
        return std::unexpected(s.error());
    for (const auto& p : e.profiles()) {
        if (!p.credential_id().empty())
            bindCredential(p.credential_id(), e.id());
        if (!p.gateway_credential_id().empty())
            bindCredential(p.gateway_credential_id(), e.id());
        if (p.gateway_port() > 65535 || p.gateway_host().size() > 253 || p.gateway_username().size() > 256 ||
            p.drive_name().size() > 32)
            return fail(ErrorCode::InvalidArgument, "gateway / drive settings out of range");
    }
    if (companionChanged)
        companionRemovedFromEndpoint(e.id());  // projections / tunnels of the old companion end
    endpoints_[e.id()] = e;
    if (auto* s = sessionForEndpoint(e.id()); s && s->sm.state() == SessionState::Offline)
        (void)ensureSession(e);
    // A session that waits for a password, and the user just saved the endpoint with a credential linked (its
    // settings dialog / the setup): connect again so the new credential is used, instead of leaving it waiting.
    if (auto* s = sessionForEndpoint(e.id()); s && !create && s->sm.state() == SessionState::AuthRequired) {
        bool linked = false;
        for (const auto& p : e.profiles())
            linked = linked || !p.credential_id().empty();
        if (linked) {
            log::info(kLog, "session.auth_retry_after_edit", {{"session", s->id.toString()}});
            teardownWorker(*s, false);
            forceOffline(*s);
            (void)ensureSession(e);
            (void)connectEndpoint(e, true);
        }
    }
    count(create ? "endpoints_created" : "endpoints_updated");
    publishEndpoint(e.id());
    return decorated(e);
}

// Persists "this credential may be released to this endpoint". Linking a credential to an
// endpoint's profile through the authenticated API is the user's explicit binding.
void Core::bindCredential(const std::string& credentialKey, const std::string& endpointKey) {
    auto creds = persist::loadCredentials(*store_);
    if (!creds)
        return;
    for (auto& c : *creds) {
        if (c.id() != credentialKey)
            continue;
        for (const auto& a : c.allowed_endpoint_ids())
            if (a == endpointKey)
                return;
        c.add_allowed_endpoint_ids(endpointKey);
        (void)persist::saveCredential(*store_, c);
        audit(storage::AuditEventType::PolicyChange, "credential.bound_to_endpoint", endpointKey, {});
    }
}

Status Core::deleteEndpoint(const std::string& key) {
    if (!endpoints_.count(key))
        return fail(ErrorCode::NotFound, "no such endpoint");
    std::vector<std::string> owned;
    for (const auto& [pk, pr] : projections_)
        if (pr->p.endpoint_id() == key)
            owned.push_back(pk);
    for (const auto& pk : owned)
        (void)deleteProjection(pk);
    desktopCache_.erase(key);
    appsCache_.erase(key);
    if (auto* s = sessionForEndpoint(key))
        removeSession(s->key);
    const auto id = persist::idFromBytes<EndpointId>(key);
    if (auto s = store_->endpoints.remove(id); !s)
        return s;
    colors_.forget(id);
    broker_.forgetEndpoint(id);
    endpoints_.erase(key);
    // Tiles referencing the endpoint were updated by storage (FK); refresh the cache.
    if (auto wss = persist::loadWorkspaces(*store_)) {
        for (auto& w : *wss) {
            auto* tiles = w.mutable_tiles();
            for (int i = tiles->size() - 1; i >= 0; --i)
                if (tiles->Get(i).endpoint_id() == key)
                    tiles->DeleteSubrange(i, 1);
            (void)persist::saveWorkspace(*store_, w);
            workspaces_[w.id()] = w;
        }
    }
    publishEndpoint(key, true);
    return {};
}

// Workspace variants per topology (Workspace.variant_of): the variants of one base workspace
// form a family; activating any member activates the member whose topology_profile_id is the
// active topology profile, else the base.
std::string Core::resolveWorkspaceVariant(const std::string& workspaceKey) const {
    auto it = workspaces_.find(workspaceKey);
    if (it == workspaces_.end())
        return workspaceKey;
    const std::string base = it->second.variant_of().empty() ? workspaceKey : it->second.variant_of();
    if (!workspaces_.count(base) || activeTopology_.empty())
        return workspaceKey;  // no topology reported: exactly what was asked
    for (const auto& [k, w] : workspaces_)
        if (w.variant_of() == base && w.topology_profile_id() == activeTopology_)
            return k;
    return base;
}

// A variant whose base is gone (partial import, hand-edited store) is an ordinary workspace.
void Core::sanitizeWorkspaceVariants() {
    for (auto& [k, w] : workspaces_) {
        if (w.variant_of().empty())
            continue;
        auto base = workspaces_.find(w.variant_of());
        if (base != workspaces_.end() && base->first != k && base->second.variant_of().empty())
            continue;
        log::warn(kLog, "workspace.variant_without_base",
                  {{"workspace", persist::idFromBytes<WorkspaceId>(k).toString()}});
        w.clear_variant_of();
    }
}

// The active topology or the family changed: keep the active workspace on the right variant.
void Core::followTopologyVariant() {
    if (stopped_ || activeWorkspace_.empty())
        return;
    const std::string target = resolveWorkspaceVariant(activeWorkspace_);
    if (target == activeWorkspace_ || !workspaces_.count(target))
        return;
    log::info(kLog, "workspace.variant_follows_topology",
              {{"workspace", persist::idFromBytes<WorkspaceId>(target).toString()}});
    count("workspace_variant_switches");
    (void)activateWorkspace(target, false, nullptr);
}

// Deleting a base workspace deletes its variants with it.
Status Core::deleteWorkspace(const std::string& key) {
    if (!workspaces_.count(key))
        return fail(ErrorCode::NotFound, "no such workspace");
    std::vector<std::string> doomed;
    for (const auto& [k, w] : workspaces_)
        if (w.variant_of() == key)
            doomed.push_back(k);
    doomed.push_back(key);
    const std::string base = workspaces_[key].variant_of();
    for (const auto& k : doomed) {
        auto it = workspaces_.find(k);
        if (auto st = store_->workspaces.remove(persist::idFromBytes<WorkspaceId>(k)); !st)
            return st;
        v1::StateEvent ev;
        *ev.mutable_workspace_changed()->mutable_workspace() = it->second;
        ev.mutable_workspace_changed()->set_removed(true);
        const bool wasActive = activeWorkspace_ == k;
        workspaces_.erase(it);
        broadcast(std::move(ev));
        if (!wasActive)
            continue;
        activeWorkspace_.clear();
        if (!base.empty() && workspaces_.count(base)) {  // the active variant went away: its base takes over
            (void)activateWorkspace(base, false, nullptr);
        } else {
            (void)store_->settings.set("core.active_workspace", "[\"\"]");
            activeWorkspaceEdited();  // nothing is hidden by a workspace any more
        }
    }
    return {};
}

Result<v1::Workspace> Core::upsertWorkspace(v1::Workspace w) {
    if (persist::idFromBytes<WorkspaceId>(w.id()).isNil())
        w.set_id(WorkspaceId::generate().value.toBytes());
    if (!w.variant_of().empty()) {
        auto base = workspaces_.find(w.variant_of());
        if (base == workspaces_.end() || base->first == w.id())
            return fail(ErrorCode::InvalidArgument, "variant_of must name another existing workspace");
        if (!base->second.variant_of().empty())
            return fail(ErrorCode::InvalidArgument, "variant_of must name a base workspace (variants do not nest)");
        auto topo = topologies_.find(w.topology_profile_id());
        if (topo == topologies_.end())
            return fail(ErrorCode::InvalidArgument,
                        "a workspace variant needs topology_profile_id of an existing topology profile");
        if (base->second.topology_profile_id() == w.topology_profile_id())
            return fail(ErrorCode::AlreadyExists, "the base workspace is itself bound to this topology profile");
        for (const auto& [k, other] : workspaces_) {
            if (k == w.id())
                continue;
            if (other.variant_of() == w.id())
                return fail(ErrorCode::InvalidArgument, "a workspace that has variants cannot become a variant");
            if (other.variant_of() == w.variant_of() && other.topology_profile_id() == w.topology_profile_id())
                return fail(ErrorCode::AlreadyExists,
                            "this workspace already has a variant for that topology profile ('" + other.name() + "')");
        }
        w.set_slot(0);  // a variant is reached through its base (slots are unique)
        if (w.name().empty())
            w.set_name((base->second.name() + " @ " + topo->second.name()).substr(0, 256));
    }
    if (w.name().empty() || w.name().size() > 256)
        return fail(ErrorCode::InvalidArgument, "workspace name is required");
    if (w.tiles_size() > 256 || w.zones_size() > 64)
        return fail(ErrorCode::ResourceExhausted, "too many tiles/zones");
    for (auto& z : *w.mutable_zones())
        if (persist::idFromBytes<ZoneId>(z.id()).isNil())
            z.set_id(ZoneId::generate().value.toBytes());
    for (auto& t : *w.mutable_tiles()) {
        if (persist::idFromBytes<TileId>(t.id()).isNil())
            t.set_id(TileId::generate().value.toBytes());
        if (!t.endpoint_id().empty() && !endpoints_.count(t.endpoint_id()))
            return fail(ErrorCode::InvalidArgument, "tile references an unknown endpoint");
    }
    if (auto s = persist::saveWorkspace(*store_, w); !s)
        return std::unexpected(s.error());
    workspaces_[w.id()] = w;
    if (w.id() == activeWorkspace_)
        activeWorkspaceEdited();
    v1::StateEvent ev;
    *ev.mutable_workspace_changed()->mutable_workspace() = decorated(w);
    broadcast(std::move(ev));
    followTopologyVariant();  // e.g. a variant for the active topology was just added to the active family
    auto now = workspaces_.find(w.id());
    return decorated(now == workspaces_.end() ? w : now->second);
}

Result<v1::CredentialInfo> Core::setCredential(const v1::SetCredentialRequest& req) {
    if (req.source_case() == v1::SetCredentialRequest::kPromptInShell) {
        auto st = forwardUiCommand("credential.prompt", {});
        if (!st)
            return std::unexpected(st.error());
        return req.credential();
    }
    const bool hasSecret = req.source_case() == v1::SetCredentialRequest::kSecret;
    if (hasSecret && !req.secret().sensitive())
        return fail(ErrorCode::InvalidArgument, "secret entry must be marked sensitive");
    if (hasSecret && (req.secret().secret().empty() || req.secret().secret().size() > 4096))
        return fail(ErrorCode::InvalidArgument, "secret size out of range");
    if (hasSecret && (!vault_ || !vault_->isUnlocked()))
        return fail(ErrorCode::Locked, "credential vault is locked" + (vaultError_.empty() ? "" : ": " + vaultError_));

    v1::CredentialInfo info = req.credential();
    auto* target = req.for_session_id().empty() ? nullptr : sessionByKey(req.for_session_id());
    if (!req.for_session_id().empty() && !target)
        return fail(ErrorCode::NotFound, "no such session");
    const bool store = !target || req.remember();
    const auto kind =
        info.kind() == v1::CREDENTIAL_KIND_VNC_PASSWORD ? vault::SecretKind::VncPassword : vault::SecretKind::Password;
    if (store) {
        if (persist::idFromBytes<CredentialId>(info.id()).isNil())
            info.set_id(CredentialId::generate().value.toBytes());
        if (info.name().empty())
            return fail(ErrorCode::InvalidArgument, "credential name is required");
        if (target) {  // stored while answering a session's prompt: bind it to that endpoint
            bool have = false;
            for (const auto& a : info.allowed_endpoint_ids())
                have = have || a == target->endpointKey;
            if (!have)
                info.add_allowed_endpoint_ids(target->endpointKey);
        }
        if (auto s = persist::saveCredential(*store_, info); !s)
            return std::unexpected(s.error());
        if (hasSecret) {
            auto buf = vault::SecureBuffer::copyFromText(req.secret().secret());
            if (!buf)
                return std::unexpected(buf.error());
            auto put = vault_->put(persist::idFromBytes<CredentialId>(info.id()), kind, *buf);
            if (!put)
                return std::unexpected(put.error());
        }
        info.set_has_secret(hasSecret);
        count("credentials_stored");
    }
    if (target && hasSecret) {
        SessionRt& s = *target;
        if (s.sm.state() != SessionState::AuthRequired)
            return fail(ErrorCode::InvalidArgument, "session is not waiting for a credential");
        if (req.auth_request_id() != 0 && req.auth_request_id() != s.pendingAuth.request_id())
            return fail(ErrorCode::InvalidArgument, "stale authentication request id");
        const bool forGateway = s.pendingAuth.kind() == v1::CREDENTIAL_KIND_GATEWAY_PASSWORD;
        if (store) {  // remembered: becomes the profile's (gateway) credential
            if (forGateway)
                s.profile.set_gateway_credential_id(info.id());
            else
                s.profile.set_credential_id(info.id());
            if (auto it = endpoints_.find(s.endpointKey); it != endpoints_.end()) {
                for (auto& p : *it->second.mutable_profiles()) {
                    if (p.id() != s.profile.id())
                        continue;
                    if (forGateway)
                        p.set_gateway_credential_id(info.id());
                    else
                        p.set_credential_id(info.id());
                }
                (void)persist::saveEndpoint(*store_, it->second);
            }
        }
        s.lastError.Clear();
        s.userStopped = false;
        applyEvent(s, session::SessionEvent::UserResolvedAuth);
        s.attemptWatchdog->start(options_.attemptTimeoutMs);
        if (s.worker && s.helloOk && s.pendingAuth.request_id() != 0) {
            v1::CoreToWorker m;
            auto* pc = m.mutable_provide_credential();
            pc->set_request_id(s.pendingAuth.request_id());
            pc->set_kind(s.pendingAuth.kind());
            pc->set_username(!info.username().empty()                              ? info.username()
                             : forGateway && !s.profile.gateway_username().empty() ? s.profile.gateway_username()
                                                                                   : s.profile.username());
            pc->set_domain(!info.domain().empty()                              ? info.domain()
                           : forGateway && !s.profile.gateway_domain().empty() ? s.profile.gateway_domain()
                                                                               : s.profile.domain());
            if (auto buf = vault::SecureBuffer::copyFromText(req.secret().secret()))
                (void)sendCredentialToWorker(s, m, std::move(*buf));
        } else if (store) {
            beginAttempt(s);
        } else {
            forceOffline(s);
            publishSession(s);
            return fail(ErrorCode::Unavailable, "worker is gone; store the credential (remember) and reconnect");
        }
        s.pendingAuth.Clear();
        publishSession(s);
    }
    return info;
}

// ---------------- commands ----------------

Status Core::forwardUiCommand(const std::string& id, const Args& args) {
    v1::StateEvent ev;
    ev.set_sequence(++eventSeq_);
    ev.set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
    ev.mutable_ui_command()->set_command_id(id);
    for (const auto& [k, v] : args)
        (*ev.mutable_ui_command()->mutable_args())[k] = v;
    v1::CoreToClient out;
    *out.mutable_event() = std::move(ev);
    int sent = 0;
    for (auto& [conn, c] : clients_)
        if (c.subscribed && c.kind == v1::CLIENT_KIND_SHELL && conn->send(out))
            ++sent;
    if (sent == 0)
        return fail(ErrorCode::Unavailable, "UI command needs an attached shell; none is subscribed");
    return {};
}

void Core::registerCommands() {
    (void)domain::registerBuiltinCommands(registry_);
    auto extra = [&](const char* id, const char* title, domain::CommandCategory cat, bool endpointArg) {
        domain::CommandDescriptor d;
        d.id = id;
        d.title = title;
        d.category = cat;
        if (endpointArg) {
            domain::ArgSpec a;
            a.name = "endpoint";
            a.help = "endpoint reference";
            d.args.push_back(a);
        }
        (void)registry_.registerCommand(std::move(d));
    };
    extra("endpoint.test", "Test endpoint reachability", domain::CommandCategory::Session, true);
    extra("tile.focus.endpoint", "Focus endpoint", domain::CommandCategory::Tile, true);
    extra("security.unshield", "Remove shield", domain::CommandCategory::Security, false);
    registerAudioCommands();
    registerProjectionCommands();
    registerDisplayCommands();
    registerCommand("session.end_of_day", "End of day: close remote transports per policy",
                    domain::CommandCategory::Session, {"mode"},
                    [this](const Args& a, ResultMap* r) { return endOfDay(a, r); });
    registerCommand("policy.set", "Change a core policy setting", domain::CommandCategory::Security, {"key", "value"},
                    [this](const Args& a, ResultMap* r) -> Status {
                        if (auto st = setPolicy(arg(a, "key"), arg(a, "value")); !st)
                            return st;
                        audit(storage::AuditEventType::PolicyChange, "policy.changed", {}, {},
                              {{"key", arg(a, "key")}, {"value", arg(a, "value")}});
                        fillPolicy(r);
                        return {};
                    });
    registerCommand("policy.get", "Show core policy settings", domain::CommandCategory::Security, {},
                    [this](const Args&, ResultMap* r) -> Status {
                        fillPolicy(r);
                        return {};
                    });
    registerCommand("clipboard.confirm", "Answer a cross-zone paste confirmation", domain::CommandCategory::Clipboard,
                    {"request", "allow"}, [this](const Args& a, ResultMap* r) { return clipboardConfirm(a, r); });
    registerCommand("topology.activate", "Activate a display topology profile", domain::CommandCategory::Workspace,
                    {"name", "id"}, [this](const Args& a, ResultMap* r) -> Status {
                        for (const auto& [k, t] : topologies_) {
                            const bool byId = !arg(a, "id").empty() &&
                                              persist::idFromBytes<TopologyProfileId>(k).toString() == arg(a, "id");
                            const bool byName =
                                !arg(a, "name").empty() && lowerCopy(t.name()) == lowerCopy(arg(a, "name"));
                            if (!byId && !byName)
                                continue;
                            setActiveTopology(k);
                            (*r)["topology"] = t.name();
                            return {};
                        }
                        return fail(ErrorCode::NotFound, "no such topology profile");
                    });

    auto endpointArg = [this](const Args& a) -> Result<const v1::Endpoint*> {
        const auto* e = resolveEndpoint(arg(a, "endpoint"));
        if (!e)
            return fail(ErrorCode::NotFound, "endpoint not found (or ambiguous / nothing focused)");
        return e;
    };
    auto focusedOrArgSession = [this](const Args& a) -> SessionRt* {
        if (arg(a, "endpoint").empty())
            return sessionByKey(focused_);
        const auto* e = resolveEndpoint(arg(a, "endpoint"));
        return e ? sessionForEndpoint(e->id()) : nullptr;
    };

    handlers_["session.connect"] = [=, this](const Args& a, ResultMap* r) -> Status {
        auto e = endpointArg(a);
        if (!e)
            return std::unexpected(e.error());
        if (auto d = a.find("desktop"); d != a.end() && d->second == "true")  // tier 1: open the RDP/VNC desktop too
            if (auto sr = ensureSession(**e); sr && (*sr)->sm.state() == session::SessionState::Offline)
                (*sr)->desktopRequested = true;
        auto st = connectEndpoint(**e, true);
        if (st)
            if (auto* s = sessionForEndpoint((*e)->id()))
                (*r)["session"] = s->id.toString();
        return st;
    };
    handlers_["session.reconnect"] = [=, this](const Args& a, ResultMap*) -> Status {
        auto e = endpointArg(a);
        if (!e)
            return std::unexpected(e.error());
        const v1::Endpoint copy = **e;
        if (auto* s = sessionForEndpoint(copy.id()))
            disconnectSession(*s, v1::DISCONNECT_REASON_USER);
        if (auto d = a.find("desktop"); d != a.end() && d->second == "true")
            if (auto sr = ensureSession(copy))
                (*sr)->desktopRequested = true;
        return connectEndpoint(copy, true);
    };
    handlers_["session.disconnect"] = [=, this](const Args& a, ResultMap*) -> Status {
        auto* s = focusedOrArgSession(a);
        if (!s)
            return fail(ErrorCode::NotFound, "no session for that endpoint");
        return disconnectSession(*s, v1::DISCONNECT_REASON_USER);
    };
    handlers_["session.wake"] = [=, this](const Args& a, ResultMap* r) -> Status {
        auto e = endpointArg(a);
        if (!e)
            return std::unexpected(e.error());
        const std::string endpointKey = (*e)->id();
        auto st = wake(**e, r);
        if (auto* s = sessionForEndpoint(endpointKey); st && s) {  // an explicit wake is an explicit connect
            s->userRequested = true;
            s->userDisconnected = false;
            s->endOfDay = false;
        }
        return st;
    };
    handlers_["session.output.toggle"] = [=, this](const Args& a, ResultMap* r) -> Status {
        auto* s = focusedOrArgSession(a);
        if (!s || !session::isConnected(s->sm.state()))
            return fail(ErrorCode::Unavailable, "no connected session");
        s->outputSuppressedByUser = !s->outputSuppressedByUser;
        if (s->outputSuppressedByUser && focused_ == s->key)
            setFocus({});
        applyVisibility(*s);
        publishSession(*s);
        (*r)["suppressed"] = s->outputSuppressedByUser ? "true" : "false";
        return {};
    };
    handlers_["session.special_key.send"] = [this](const Args& a, ResultMap*) -> Status {
        auto* s = sessionByKey(focused_);
        if (!s || !inputEligible(*s))
            return fail(ErrorCode::Unavailable, "no input-eligible focused session");
        const std::string key = arg(a, "key").empty() ? "ctrl_alt_del" : arg(a, "key");
        v1::SpecialKey k = v1::SPECIAL_KEY_UNSPECIFIED;
        if (key == "ctrl_alt_del")
            k = v1::SPECIAL_KEY_SECURE_ATTENTION;
        else if (key == "print_screen")
            k = v1::SPECIAL_KEY_PRINT_SCREEN;
        else if (key == "super")
            k = v1::SPECIAL_KEY_SUPER;
        else if (key == "alt_tab")
            k = v1::SPECIAL_KEY_ALT_TAB;
        else
            return fail(ErrorCode::Unsupported, "special key '" + key + "' is not supported");
        v1::CoreToWorker m;
        m.mutable_send_special_key()->set_key(k);
        return sendToWorker(*s, m) ? Status{} : fail(ErrorCode::Unavailable, "worker not reachable");
    };
    handlers_["security.shield"] = [this](const Args& a, ResultMap* r) -> Status {
        // `enabled=true|false` (shell) or `state=on|off|toggle`; no argument = shield on.
        const std::string state = arg(a, "state"), enabled = arg(a, "enabled");
        const bool on = !enabled.empty()    ? (enabled == "true" || enabled == "1")
                        : state == "toggle" ? !shieldManual_
                                            : state != "off";
        setShield(on, controllerLocked_);
        (*r)["shield_active"] = shieldActive() ? "true" : "false";
        return {};
    };
    handlers_["security.unshield"] = [this](const Args&, ResultMap* r) -> Status {
        setShield(false, controllerLocked_);
        (*r)["shield_active"] = shieldActive() ? "true" : "false";
        if (shieldActive())
            return fail(ErrorCode::Locked, "controller is locked; shield stays active");
        return {};
    };
    handlers_["security.input.release"] = [this](const Args&, ResultMap*) -> Status {
        for (auto& [k, s] : sessions_)
            releaseInput(*s);
        setFocus({});
        return {};
    };
    handlers_["tile.focus.clear"] = [this](const Args&, ResultMap*) -> Status {
        setFocus({});
        return {};
    };
    auto focusEndpoint = [this](const v1::Endpoint& e, ResultMap* r) -> Status {
        if (shieldActive())
            return fail(ErrorCode::Locked, "shield is active");
        auto s = ensureSession(e);
        if (!s)
            return std::unexpected(s.error());
        setFocus((*s)->key);
        (*r)["session"] = (*s)->id.toString();
        (*r)["input_enabled"] = inputEligible(**s) ? "true" : "false";
        return {};
    };
    handlers_["tile.focus.endpoint"] = [=, this](const Args& a, ResultMap* r) -> Status {
        auto e = endpointArg(a);
        if (!e)
            return std::unexpected(e.error());
        return focusEndpoint(**e, r);
    };
    handlers_["tile.focus.slot"] = [=, this](const Args& a, ResultMap* r) -> Status {
        const std::string slot = arg(a, "slot");
        for (const auto& [k, e] : endpoints_)
            if (e.slot() != 0 && std::to_string(e.slot()) == slot)
                return focusEndpoint(e, r);
        return fail(ErrorCode::NotFound, "no endpoint in that slot");
    };
    handlers_["workspace.activate"] = [this](const Args& a, ResultMap* r) -> Status {
        for (const auto& [k, w] : workspaces_) {
            const bool bySlot = !arg(a, "slot").empty() && w.slot() != 0 && std::to_string(w.slot()) == arg(a, "slot");
            const bool byName = !arg(a, "name").empty() && lowerCopy(w.name()) == lowerCopy(arg(a, "name"));
            if (!bySlot && !byName)
                continue;
            // The family member for the active topology profile (fallback: the base workspace);
            // exact=true activates precisely the named workspace.
            const std::string asked = k;
            const std::string key = arg(a, "exact") == "true" ? asked : resolveWorkspaceVariant(asked);
            const std::string base = workspaces_[key].variant_of();
            auto st = activateWorkspace(key, true, r);
            if (st) {
                (*r)["workspace_id"] = persist::idFromBytes<WorkspaceId>(key).toString();
                (*r)["base_workspace_id"] = persist::idFromBytes<WorkspaceId>(base.empty() ? key : base).toString();
                (*r)["variant"] = base.empty() ? "false" : "true";
                (*r)["topology_profile_id"] = activeTopology_.empty()
                                                  ? std::string()
                                                  : persist::idFromBytes<TopologyProfileId>(activeTopology_).toString();
            }
            return st;
        }
        return fail(ErrorCode::NotFound, "no such workspace");
    };
    handlers_["clipboard.paste"] = [this](const Args& a, ResultMap* r) { return clipboardPaste(a, r); };
    handlers_["clipboard.clear"] = [this](const Args&, ResultMap*) -> Status {
        clipboardClear();
        return {};
    };
    handlers_["endpoint.test"] = [=, this](const Args& a, ResultMap* r) -> Status {
        auto e = endpointArg(a);
        if (!e)
            return std::unexpected(e.error());
        const v1::ConnectionProfile* p = nullptr;
        for (const auto& cp : (*e)->profiles())
            if (!p || cp.is_default())
                p = &cp;
        if (!p)
            return fail(ErrorCode::InvalidArgument, "endpoint has no connection profile");
        if (p->protocol() == v1::PROTOCOL_FAKE)
            return fail(ErrorCode::Unsupported, "simulated endpoints cannot be probed");
        auto [host, port] = targetOf(**e, *p);
        network::ProbeOptions po;
        po.timeout = std::chrono::milliseconds(800);  // short, bounded: runs on the core loop
        auto res = network::tcpProbe(host, port, po);
        if (!res)
            return std::unexpected(res.error());
        (*r)["outcome"] = network::toString(res->outcome);
        (*r)["service_reachable"] = res->serviceReachable() ? "true" : "false";
        (*r)["host_alive"] = res->hostAlive() ? "true" : "false";
        (*r)["elapsed_ms"] = std::to_string(res->elapsed.count());
        return {};
    };
    // Presentation-only commands live in the shell; core forwards them when a shell is attached.
    for (const char* id :
         {"workspace.overview", "workspace.edit.toggle", "workspace.layout.save", "palette.show",
          "tile.focus.direction", "tile.focus.previous", "tile.focus.cycle_recent", "tile.zoom.toggle", "tile.move",
          "tile.resize", "tile.peek", "tile.swap.direction", "tile.pip.toggle", "tile.fit.toggle",
          "input.capture.escape", "session.inspect", "projection.inspect", "clipboard.history"}) {
        const std::string sid = id;
        handlers_[sid] = [this, sid](const Args& a, ResultMap* r) -> Status {
            auto st = forwardUiCommand(sid, a);
            if (st)
                (*r)["forwarded_to"] = "shell";
            return st;
        };
    }
    // Everything else in the registry (power actions, file transfer, persistence toggle,
    // projection.stop/focus) has no handler and reports Unsupported.
}

void Core::registerCommand(const char* id, const char* title, domain::CommandCategory cat,
                           std::initializer_list<const char*> args, CmdHandler handler) {
    domain::CommandDescriptor d;
    d.id = id;
    d.title = title;
    d.category = cat;
    for (const char* name : args) {
        domain::ArgSpec a;
        a.name = name;
        d.args.push_back(a);
    }
    (void)registry_.registerCommand(std::move(d));
    handlers_[id] = std::move(handler);
}

Status Core::invokeCommand(const v1::InvokeCommandRequest& req, v1::InvokeCommandResponse* out) {
    const auto* d = registry_.lookup(req.command_id());
    if (!d)
        return fail(ErrorCode::NotFound, "unknown command '" + req.command_id().substr(0, 64) + "'");
    if (req.args_size() > 16)
        return fail(ErrorCode::InvalidArgument, "too many arguments");
    Args all, declared;
    for (const auto& [k, v] : req.args()) {
        if (k.size() > 64 || v.size() > 1024)
            return fail(ErrorCode::InvalidArgument, "argument too large");
        all[k] = v;
        for (const auto& spec : d->args)
            if (spec.name == k)
                declared[k] = v;
    }
    if (auto st = registry_.validateArgs(d->id, declared); !st)
        return st;
    if (d->flags.requiresConfirm && arg(all, "confirm") != "true")
        return fail(ErrorCode::PermissionDenied, "command requires explicit confirmation (confirm=true)");
    auto h = handlers_.find(d->id);
    count("commands_invoked");
    if (h == handlers_.end()) {
        count("commands_unsupported");
        return fail(ErrorCode::Unsupported, "command '" + d->id + "' is not implemented by remotewm-core");
    }
    auto st = h->second(all, out->mutable_result());
    log::info(kLog, "command.invoked", {{"command", d->id}, {"ok", st.has_value()}});
    if (!st)
        return st;
    auto acc = out->result().find("accepted");
    out->set_accepted(acc == out->result().end() || acc->second != "false");
    return {};
}

// ---------------- client connections ----------------

void Core::onClient(ipc::Connection* conn) {
    clients_[conn] = ClientState{conn, ++clientSerial_};
    count("clients_connected");
    connect(conn, &ipc::Connection::messageReceived, this, [this, conn](const QByteArray& payload) {
        auto parsed = ipc::parseMessage<v1::ClientToCore>(payload);
        if (!parsed) {
            conn->reject(QStringLiteral("malformed protobuf payload"));
            return;
        }
        const auto kind = parsed->request_case();
        const bool sensitive = kind == v1::ClientToCore::kSetCredential || kind == v1::ClientToCore::kUnlockVault ||
                               kind == v1::ClientToCore::kRelayEnrol;
        auto it = clients_.find(conn);
        if (it != clients_.end())
            handleRequest(it->second, *parsed);
        if (sensitive) {
            auto wipe = [](std::string* text) { vault::secureZero(text->data(), text->size()); };
            if (parsed->has_set_credential() && parsed->set_credential().has_secret())
                wipe(parsed->mutable_set_credential()->mutable_secret()->mutable_secret());
            if (parsed->has_unlock_vault())
                wipe(parsed->mutable_unlock_vault()->mutable_passphrase()->mutable_secret());
            if (parsed->has_relay_enrol())
                wipe(parsed->mutable_relay_enrol()->mutable_code()->mutable_secret());
            // Client -> core secrets still arrive inline (SetCredential, UnlockVault, enrolment
            // codes): wipe every copy core holds. handleRequest() zeroised the parsed fields; this
            // clears the received frame (QByteArray is shared, so the bytes are wiped in place).
            vault::secureZero(const_cast<char*>(payload.constData()), static_cast<std::size_t>(payload.size()));
            count("sensitive_requests_wiped");
        }
    });
    connect(conn, &ipc::Connection::protocolError, this, [this](const QString& reason) {
        count("clients_protocol_errors");
        log::warn(kLog, "client.protocol_error", {{"reason", reason.toStdString()}});
    });
    connect(conn, &ipc::Connection::disconnected, this, [this, conn] {
        auto it = clients_.find(conn);
        if (it == clients_.end())
            return;
        const bool wasShell = it->second.kind == v1::CLIENT_KIND_SHELL;
        const std::uint64_t serial = it->second.serial;
        clients_.erase(it);
        conn->deleteLater();
        if (!stopped_)
            clientUnsubscribed(serial);
        bool shellLeft = false;
        for (auto& [c, st] : clients_)
            shellLeft = shellLeft || st.kind == v1::CLIENT_KIND_SHELL;
        // The input source vanished: fail closed, release everything on the focused target.
        if (wasShell && !shellLeft && !focused_.empty() && !stopped_)
            setFocus({});
    });
}

void Core::sendResponse(ClientState& c, v1::Response&& r) {
    v1::CoreToClient out;
    *out.mutable_response() = std::move(r);
    (void)c.conn->send(out);
}

void Core::sendError(ClientState& c, std::uint64_t requestId, const Error& e) {
    if (requestId == 0)
        return;
    v1::Response r;
    r.set_request_id(requestId);
    r.mutable_error()->set_code(protoCode(e.code));
    r.mutable_error()->set_message(e.message);
    sendResponse(c, std::move(r));
}

void Core::sendOk(ClientState& c, std::uint64_t requestId) {
    if (requestId == 0)
        return;
    v1::Response r;
    r.set_request_id(requestId);
    r.mutable_ok();
    sendResponse(c, std::move(r));
}

void Core::handleRequest(ClientState& c, const v1::ClientToCore& msg) {
    using R = v1::ClientToCore;
    const std::uint64_t id = msg.request_id();
    count("requests");
    if (msg.request_case() == R::REQUEST_NOT_SET) {
        c.conn->reject(QStringLiteral("request without a body"));
        return;
    }
    if (!c.helloDone) {
        if (msg.request_case() != R::kHello) {
            c.conn->reject(QStringLiteral("hello required first"));
            return;
        }
        auto ver = ipc::verifyClientHello(msg.hello());
        if (!ver) {
            sendError(c, id ? id : 1, ver.error());
            c.conn->flush(200);
            c.conn->reject(QStringLiteral("version negotiation failed"));
            return;
        }
        c.helloDone = true;
        c.kind = msg.hello().client_kind();
        v1::Response r;
        r.set_request_id(id);
        r.mutable_hello()->set_schema_version(*ver);
        r.mutable_hello()->set_core_version(kCoreVersion);
        r.mutable_hello()->set_max_message_bytes(c.conn->maxMessageBytes());
        r.mutable_hello()->set_controller_id(controllerId_.value.toBytes());
        sendResponse(c, std::move(r));
        return;
    }
    v1::Response r;
    r.set_request_id(id);
    auto done = [&](const Status& st) {
        if (st)
            sendOk(c, id);
        else
            sendError(c, id, st.error());
    };

    switch (msg.request_case()) {
        case R::kHello:
            c.conn->reject(QStringLiteral("duplicate hello"));
            return;
        case R::kGetStatus:
            fillStatus(r.mutable_get_status());
            break;
        case R::kListEndpoints:
            r.mutable_list_endpoints();
            for (const auto& [k, e] : endpoints_)
                *r.mutable_list_endpoints()->add_endpoints() = decorated(e);
            break;
        case R::kGetEndpoint: {
            const v1::Endpoint* e = nullptr;
            if (msg.get_endpoint().selector_case() == v1::GetEndpointRequest::kId) {
                auto it = endpoints_.find(msg.get_endpoint().id());
                if (it != endpoints_.end())
                    e = &it->second;
            } else if (!msg.get_endpoint().alias_or_name().empty()) {
                e = resolveEndpoint(msg.get_endpoint().alias_or_name());
            }
            if (!e)
                return sendError(c, id, Error{ErrorCode::NotFound, "endpoint not found"});
            *r.mutable_get_endpoint()->mutable_endpoint() = decorated(*e);
            break;
        }
        case R::kListWorkspaces:
            r.mutable_list_workspaces();
            for (const auto& [k, w] : workspaces_)
                *r.mutable_list_workspaces()->add_workspaces() = decorated(w);
            break;
        case R::kListTopologies:
            r.mutable_list_topologies();
            for (const auto& [k, t] : topologies_)
                *r.mutable_list_topologies()->add_topologies() = decorated(t);
            break;
        case R::kListSessions:
            r.mutable_list_sessions();
            for (const auto& [k, s] : sessions_)
                *r.mutable_list_sessions()->add_sessions() = toProto(*s, &c);
            break;
        case R::kListProjections:
            r.mutable_list_projections();
            for (const auto& [k, pr] : projections_)
                *r.mutable_list_projections()->add_projections() = toProto(*pr);
            break;
        case R::kListVirtualDesktops:
            return listVirtualDesktops(c, id, msg.list_virtual_desktops());  // answered once the companions replied
        case R::kUpsertProjection: {
            auto p = upsertProjection(msg.upsert_projection().projection());
            if (!p)
                return sendError(c, id, p.error());
            *r.mutable_upsert_projection()->mutable_projection() = *p;
            break;
        }
        case R::kDeleteProjection:
            return done(deleteProjection(msg.delete_projection().id()));
        case R::kGetDiagnostics:
            fillDiagnostics(msg.get_diagnostics(), r.mutable_get_diagnostics());
            break;
        case R::kRelayEnrol:
            relayEnrol(c, id, msg.relay_enrol());
            {  // the one-time code is a secret: wipe the parsed request
                auto& sec = const_cast<std::string&>(msg.relay_enrol().code().secret());
                vault::secureZero(sec.data(), sec.size());
            }
            return;  // answered when the relay call completes
        case R::kListRelays:
            fillRelays(r.mutable_list_relays());
            break;
        case R::kDeleteRelay:
            return done(deleteRelay(msg.delete_relay()));
        case R::kDeleteTopology:
            return done(deleteTopology(msg.delete_topology().id()));
        case R::kListCredentials: {
            auto creds = persist::loadCredentials(*store_);
            if (!creds)
                return sendError(c, id, creds.error());
            std::vector<vault::RecordInfo> records;
            if (vault_ && vault_->isUnlocked())
                if (auto l = vault_->list())
                    records = *l;
            r.mutable_list_credentials();
            for (auto& ci : *creds) {
                for (const auto& rec : records)
                    if (rec.credentialId.value.toBytes() == ci.id())
                        ci.set_has_secret(true);
                *r.mutable_list_credentials()->add_credentials() = ci;
            }
            break;
        }
        case R::kUpsertEndpoint: {
            auto e = upsertEndpoint(msg.upsert_endpoint().endpoint());
            if (!e)
                return sendError(c, id, e.error());
            *r.mutable_upsert_endpoint()->mutable_endpoint() = *e;
            break;
        }
        case R::kDeleteEndpoint:
            return done(deleteEndpoint(msg.delete_endpoint().id()));
        case R::kUpsertWorkspace: {
            auto w = upsertWorkspace(msg.upsert_workspace().workspace());
            if (!w)
                return sendError(c, id, w.error());
            *r.mutable_upsert_workspace()->mutable_workspace() = *w;
            break;
        }
        case R::kDeleteWorkspace:
            return done(deleteWorkspace(msg.delete_workspace().id()));
        case R::kSetCredential: {
            if (msg.set_credential().has_secret() && options_.vaultSealer == "secret-service" &&
                !(vault_ && vault_->isUnlocked()) && !vaultOpenRedispatch_) {
                startVaultOpen("credential");
                if (vaultOpening_) {  // answered when the keyring answered (finishVaultOpen)
                    vaultWaiters_.push_back({c.serial, msg});
                    auto& sec = const_cast<std::string&>(msg.set_credential().secret().secret());
                    vault::secureZero(sec.data(), sec.size());
                    return;
                }
            }
            auto ci = setCredential(msg.set_credential());
            // The parsed request is a short-lived local of the IPC layer; wipe its secret bytes now.
            if (msg.set_credential().has_secret()) {
                auto& sec = const_cast<std::string&>(msg.set_credential().secret().secret());
                vault::secureZero(sec.data(), sec.size());
            }
            if (!ci)
                return sendError(c, id, ci.error());
            *r.mutable_set_credential()->mutable_credential() = *ci;
            break;
        }
        case R::kDeleteCredential: {
            const auto cid = persist::idFromBytes<CredentialId>(msg.delete_credential().id());
            if (vault_ && vault_->isUnlocked())
                (void)vault_->removeCredential(cid);
            return done(store_->credentials.remove(cid));
        }
        case R::kUpsertTopology: {
            auto t = upsertTopology(msg.upsert_topology().topology());
            if (!t)
                return sendError(c, id, t.error());
            *r.mutable_upsert_topology()->mutable_topology() = *t;
            break;
        }
        case R::kUnlockVault: {
            if (options_.vaultSealer == "secret-service") {
                // No passphrase: open (or create) the vault through the desktop wallet now, e.g. from the first-run
                // setup, so its prompt shows up while the user expects it.
                if (vault_ && vault_->isUnlocked())
                    return done(Status{});
                if (!vaultOpenRedispatch_) {
                    startVaultOpen("unlock request");
                    if (vaultOpening_) {
                        vaultWaiters_.push_back({c.serial, msg});
                        return;
                    }
                }
                return sendError(c, id, Error{ErrorCode::Locked, "credential vault is locked: " + vaultError_});
            }
            if (!vault_ || options_.vaultSealer != "passphrase-stdin")
                return sendError(c, id, Error{ErrorCode::Unsupported, "vault sealer does not take a passphrase"});
            if (!msg.unlock_vault().passphrase().sensitive() || msg.unlock_vault().passphrase().secret().size() > 1024)
                return sendError(c, id, Error{ErrorCode::InvalidArgument, "passphrase entry must be marked sensitive"});
            *passphrase_ = msg.unlock_vault().passphrase().secret();
            {
                auto& sec = const_cast<std::string&>(msg.unlock_vault().passphrase().secret());
                vault::secureZero(sec.data(), sec.size());
            }
            auto st = vault_->isUnlocked() ? Status{} : (vault_->fileExists() ? vault_->unlock() : vault_->create());
            vault::secureZero(passphrase_->data(), passphrase_->size());
            passphrase_->clear();
            if (st) {
                vaultError_.clear();
                v1::StateEvent ev;
                ev.mutable_shield_changed()->set_shield_active(shieldActive());
                ev.mutable_shield_changed()->set_controller_locked(controllerLocked_);
                ev.mutable_shield_changed()->set_vault_locked(false);
                broadcast(std::move(ev));
                evaluatePersistence("vault unlocked", true);  // §14.2: connect automatically after vault unlock
            }
            return done(st);
        }
        case R::kCertificateDecision:
            return done(decideIdentity(msg.certificate_decision()));
        case R::kInvokeCommand: {
            auto st = invokeCommand(msg.invoke_command(), r.mutable_invoke_command());
            if (!st)
                return sendError(c, id, st.error());
            break;
        }
        case R::kWindowCommand: {
            const auto& wc = msg.window_command().command();
            auto* s = sessionByKey(wc.session_id());
            if (!s || !s->windows.count(wc.window_id()))
                return sendError(c, id, Error{ErrorCode::NotFound, "no such remote window"});
            // Desktop-mode minimise is local presentation state (pauses this controller's stream only).
            const bool localMinimise = wc.desktop_mode() && wc.action() == v1::WINDOW_ACTION_MINIMIZE && s->agent;
            if (!localMinimise && (shieldActive() || !session::isConnected(s->sm.state())))
                return sendError(c, id, Error{ErrorCode::Unavailable, "session is not available"});
            // The shared-state commands of ADR 0010 (and everything a desktop-mode client sends) also obey
            // the view-only rule of input; the older actions keep their gate unchanged.
            const bool sharedState =
                wc.action() == v1::WINDOW_ACTION_MAXIMIZE || wc.action() == v1::WINDOW_ACTION_RESTORE ||
                wc.action() == v1::WINDOW_ACTION_FULLSCREEN || wc.action() == v1::WINDOW_ACTION_UNFULLSCREEN;
            if (!localMinimise && (sharedState || wc.desktop_mode()))
                if (auto gate = windowGate(*s); !gate)
                    return done(gate);
            if (s->agent)
                return done(agentWindowCommand(*s, wc));
            if (railActive(*s))
                return done(railWindowCommand(*s, wc));
            if (wc.desktop_mode() || wc.action() >= v1::WINDOW_ACTION_FULLSCREEN)
                return sendError(c, id, Error{ErrorCode::Unsupported, "this session has no seamless agent"});
            v1::CoreToWorker m;
            *m.mutable_window_command() = wc;
            return done(sendToWorker(*s, m) ? Status{} : fail(ErrorCode::Unavailable, "worker not reachable"));
        }
        case R::kSubscribe: {
            c.subscribed = true;
            c.frames = msg.subscribe().frame_notifications();
            c.audit = msg.subscribe().audit();
            c.fdRings = msg.subscribe().accepts_fd_rings();
            c.windowSurfaces = msg.subscribe().window_surfaces();
            c.hostStats = msg.subscribe().host_stats();
            c.warnedFdOnly = false;
            sendOk(c, id);
            // The snapshot is this client's view: a legacy shell is not shown fd-only surfaces, a
            // window_surfaces client gets RemoteWindow.surface_id for windows that have a stream.
            if (msg.subscribe().include_snapshot())
                sendSnapshot(c);
            // What the snapshot cannot carry: ring descriptors (one surface_changed per live fd
            // surface, desktop and per-window alike, to the ring reader only) and named
            // per-window surfaces.
            c.subscribeOrder = ++subscribeSeq_;
            if (c.fdRings)
                electRingReader(&c);
            else if (c.serial == ringReader_)
                clientUnsubscribed(c.serial);
            sendLiveSurfaces(c, false);
            if (hidesFdSurfaces(&c)) {
                bool any = false;
                for (const auto& [k, s] : sessions_)
                    any = any || !s->surfaceFds.empty();
                if (any)
                    warnLegacyClient(c, "subscribed while fd-only surfaces are live");
            }
            updateWindowStreamDemand(c.windowSurfaces);  // a new presenter of rings that already exist gets keyframes
            sendPendingPrompts(c);
            updateStatsDemand();
            if (c.hostStats)  // what is known right now; samples follow as the agents report
                for (const auto& [k, s] : sessions_)
                    if (s->agent && s->projectionKey.empty()) {
                        v1::CoreToClient out;
                        out.mutable_event()->set_sequence(++eventSeq_);
                        out.mutable_event()->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
                        *out.mutable_event()->mutable_host_stats_changed()->mutable_host() = hostStatsOf(*s);
                        (void)c.conn->send(out);
                    }
            return;
        }
        case R::kUnsubscribe: {
            c.subscribed = c.frames = c.audit = c.fdRings = c.windowSurfaces = c.hostStats = false;
            sendOk(c, id);
            clientUnsubscribed(c.serial);
            updateStatsDemand();
            return;
        }
        case R::kExportData: {
            Result<std::string> json =
                msg.export_data().workspace_id().empty()
                    ? store_->exportJson()
                    : store_->exportWorkspaceJson(persist::idFromBytes<WorkspaceId>(msg.export_data().workspace_id()));
            if (!json)
                return sendError(c, id, json.error());
            r.mutable_export_data()->set_json(*json);
            break;
        }
        case R::kImportData: {
            if (msg.import_data().dry_run())
                return sendError(c, id, Error{ErrorCode::Unsupported, "dry-run import is not implemented"});
            for (const auto& [k, s] : sessions_)
                if (s->sm.state() != SessionState::Offline)
                    return sendError(c, id, Error{ErrorCode::Unavailable, "disconnect all sessions before importing"});
            const auto before = endpoints_.size();
            // An export carries the settings table: this controller must not take over the exporting
            // controller's client identity (two clients with one id on the same agent).
            std::map<std::string, std::optional<std::string>> identity;
            for (const char* key : {"client.id", "client.name", "client.color"})
                if (auto v = store_->settings.value(key))
                    identity[key] = *v;
            auto rep = store_->importJson(msg.import_data().json(), msg.import_data().overwrite()
                                                                        ? storage::ImportMode::Replace
                                                                        : storage::ImportMode::Merge);
            for (const auto& [key, value] : identity) {
                if (value)
                    (void)store_->settings.set(key, *value);
                else
                    (void)store_->settings.remove(key);
            }
            loadClientIdentity();
            appsCache_.clear();
            if (!rep)
                return sendError(c, id, rep.error());
            std::vector<std::string> keys;
            for (auto& [k, s] : sessions_)
                keys.push_back(k);
            for (const auto& k : keys)
                removeSession(k);
            if (auto st = reloadFromStore(); !st)
                return sendError(c, id, st.error());
            desktopCache_.clear();
            loadProjections();
            if (!workspaces_.count(activeWorkspace_))
                activeWorkspace_.clear();
            if (!topologies_.count(activeTopology_))
                activeTopology_.clear();
            if (displayTopology_.displays_size() > 0)
                onDisplayTopology(v1::DisplayTopology(displayTopology_));
            auto* ir = r.mutable_import_data();
            ir->set_endpoints_imported(static_cast<std::uint32_t>(
                msg.import_data().overwrite() ? endpoints_.size()
                                              : endpoints_.size() - std::min(before, endpoints_.size())));
            ir->set_workspaces_imported(static_cast<std::uint32_t>(workspaces_.size()));
            if (rep->unresolvedReferences > 0)
                ir->add_warnings("some tile/zone references could not be resolved");
            for (auto& [conn, cl] : clients_)  // everything may have changed: resend a snapshot
                if (cl.subscribed)
                    sendSnapshot(cl);
            break;
        }
        // ---- fire-and-forget reports and input ----
        case R::kOpenWebLink:
            if (c.subscribed && c.kind == v1::CLIENT_KIND_SHELL)
                openWebLink(msg.open_web_link());
            return;
        case R::kMicrophoneSamples:
            if (c.subscribed && c.kind == v1::CLIENT_KIND_SHELL)
                routeMicrophone(msg.microphone_samples());
            return;
        case R::kInput:
            routeInput(msg.input());
            return;
        case R::kReportFocus: {
            const auto& f = msg.report_focus().focus();
            std::string key = f.session_id();
            if (key.empty() && !f.tile_id().empty()) {
                for (const auto& [wk, w] : workspaces_)
                    for (const auto& t : w.tiles())
                        if (t.id() == f.tile_id()) {
                            // A focused tile whose endpoint is not connected yet still gets a
                            // (offline) session so focus sticks and input starts once it is ready.
                            auto eit = endpoints_.find(t.endpoint_id());
                            if (eit == endpoints_.end())
                                continue;
                            if (auto s = ensureSession(eit->second))
                                key = (*s)->key;
                        }
            }
            setFocus(key, &f);
            return sendOk(c, id);
        }
        case R::kReportDisplayTopology:
            if (msg.report_display_topology().topology().displays_size() > 32)
                return sendError(c, id, Error{ErrorCode::ResourceExhausted, "too many displays"});
            onDisplayTopology(msg.report_display_topology().topology());
            return sendOk(c, id);
        case R::kReportLockState:
            setShield(shieldManual_, msg.report_lock_state().controller_locked());
            return sendOk(c, id);
        case R::kReportTileGeometry: {
            const auto& g = msg.report_tile_geometry();
            std::string endpointKey;
            const v1::Tile* tile = nullptr;
            // A projection tile, or the projection's session id, addresses that transport session.
            SessionRt* projected = nullptr;
            if (auto* direct = sessionByKey(g.tile_id()); direct && !direct->projectionKey.empty())
                projected = direct;
            for (const auto& [wk, w] : workspaces_)
                for (const auto& t : w.tiles()) {
                    if (t.id() != g.tile_id())
                        continue;
                    endpointKey = t.endpoint_id();
                    tile = &t;
                    if (auto* pr = projectionByKey(t.projection_id()))
                        projected = sessionByKey(pr->sessionKey);
                }
            if (projected) {
                if (g.visibility() == v1::VISIBILITY_TIER_UNSPECIFIED ||
                    g.visibility() > v1::VISIBILITY_TIER_HIDDEN_PERSISTENT)
                    return sendError(c, id, Error{ErrorCode::InvalidArgument, "invalid visibility tier"});
                projected->requestedTier = g.visibility();
                if (g.visibility() != v1::VISIBILITY_TIER_HIDDEN_PERSISTENT)
                    projected->hiddenByWorkspace = false;
                applyVisibility(*projected);
                publishSession(*projected);
                return sendOk(c, id);
            }
            // Shells without persisted tiles may address a session (or endpoint) id directly.
            if (endpointKey.empty())
                if (auto* s = sessionByKey(g.tile_id()))
                    endpointKey = s->endpointKey;
            if (endpointKey.empty() && endpoints_.count(g.tile_id()))
                endpointKey = g.tile_id();
            if (endpointKey.empty() || g.visibility() == v1::VISIBILITY_TIER_UNSPECIFIED ||
                g.visibility() > v1::VISIBILITY_TIER_HIDDEN_PERSISTENT)
                return sendError(c, id, Error{ErrorCode::InvalidArgument, "unknown tile or invalid visibility tier"});
            tierByEndpoint_[endpointKey] = g.visibility();
            if (auto* s = sessionForEndpoint(endpointKey)) {
                s->requestedTier = g.visibility();
                // An explicit report from the shell that it shows the tile wins over the
                // "not in the active workspace" default.
                if (g.visibility() != v1::VISIBILITY_TIER_HIDDEN_PERSISTENT)
                    s->hiddenByWorkspace = false;
                applyVisibility(*s);
                autoResizeForTile(*s, tile, g);
                publishSession(*s);
            }
            evaluatePersistence("tile visibility");  // WhileVisible profiles follow the tile
            return sendOk(c, id);
        }
        case R::kReportWindowVisibility:
            return done(reportWindowVisibility(msg.report_window_visibility()));
        case R::kClipboardOffer:
            return controllerClipboardOffer(c, id, msg.clipboard_offer());
        case R::kClipboardRequest:
            return controllerClipboardRequest(c, id, msg.clipboard_request());
        case R::kClipboardData:
            return controllerClipboardData(c, id, msg.clipboard_data());
        default:
            if (handleDesktopRequest(c, id, msg))
                return;
            if (handleTransferRequest(c, id, msg))
                return;
            return sendError(c, id, Error{ErrorCode::Unsupported, "request not supported"});
    }
    if (id != 0)
        sendResponse(c, std::move(r));
}

}  // namespace remotewm::core
