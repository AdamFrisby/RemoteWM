#include "persist.h"

#include <google/protobuf/util/json_util.h>

#include <QJsonArray>
#include <QJsonDocument>
#include <chrono>

namespace remotewm::core::persist {

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string toJson(const google::protobuf::Message& m) {
    std::string out;
    google::protobuf::util::JsonPrintOptions o;
    if (!google::protobuf::util::MessageToJsonString(m, &out, o).ok())
        return "{}";
    return out;
}

bool fromJson(const std::string& json, google::protobuf::Message* out) {
    google::protobuf::util::JsonParseOptions o;
    o.ignore_unknown_fields = true;
    return google::protobuf::util::JsonStringToMessage(json, out, o).ok();
}

namespace {

std::string stringListJson(const google::protobuf::RepeatedPtrField<std::string>& v) {
    QJsonArray a;
    for (const auto& s : v)
        a.append(QString::fromStdString(s));
    return QJsonDocument(a).toJson(QJsonDocument::Compact).toStdString();
}

std::vector<std::string> stringListFromJson(const std::string& json) {
    std::vector<std::string> out;
    const auto doc = QJsonDocument::fromJson(QByteArray::fromStdString(json));
    for (const auto& v : doc.array())
        out.push_back(v.toString().toStdString());
    return out;
}

std::optional<std::string> zoneToText(v1::TrustZone z, const std::string& name) {
    switch (z) {
        case v1::TRUST_ZONE_PERSONAL:
            return "personal";
        case v1::TRUST_ZONE_WORK:
            return "work";
        case v1::TRUST_ZONE_RESTRICTED:
            return "restricted";
        case v1::TRUST_ZONE_UNTRUSTED:
            return "untrusted";
        case v1::TRUST_ZONE_CUSTOM:
            return "custom:" + name;
        default:
            return std::nullopt;
    }
}

void zoneFromText(const std::optional<std::string>& t, v1::Endpoint* e) {
    if (!t)
        return;
    if (*t == "personal")
        e->set_trust_zone(v1::TRUST_ZONE_PERSONAL);
    else if (*t == "work")
        e->set_trust_zone(v1::TRUST_ZONE_WORK);
    else if (*t == "restricted")
        e->set_trust_zone(v1::TRUST_ZONE_RESTRICTED);
    else if (*t == "untrusted")
        e->set_trust_zone(v1::TRUST_ZONE_UNTRUSTED);
    else {
        e->set_trust_zone(v1::TRUST_ZONE_CUSTOM);
        e->set_trust_zone_name(t->rfind("custom:", 0) == 0 ? t->substr(7) : *t);
    }
}

template <typename T>
std::optional<T> optId(const std::string& raw) {
    if (auto u = Uuid::fromBytes(raw); u && !u->isNil())
        return T{*u};
    return std::nullopt;
}

}  // namespace

Status saveEndpoint(storage::Store& store, const v1::Endpoint& e) {
    const auto id = idFromBytes<EndpointId>(e.id());
    if (id.isNil())
        return fail(ErrorCode::InvalidArgument, "endpoint id missing");

    storage::EndpointRecord rec;
    if (auto existing = store.endpoints.get(id))
        rec = *existing;
    rec.id = id;
    rec.displayName = e.display_name();
    rec.presentationAlias = e.alias().empty() ? std::nullopt : std::optional<std::string>(e.alias());
    rec.osFamily = static_cast<std::int32_t>(e.os_family());
    rec.trustZone = zoneToText(e.trust_zone(), e.trust_zone_name());
    rec.directSlot = e.slot() == 0 ? std::nullopt : std::optional<std::int32_t>(static_cast<std::int32_t>(e.slot()));
    rec.notes = e.notes().empty() ? std::nullopt : std::optional<std::string>(e.notes());
    rec.tagsJson = stringListJson(e.tags());
    rec.hostColor = e.colour().empty() ? std::nullopt : std::optional<std::string>(e.colour());
    rec.lastIdentityFingerprint =
        e.last_fingerprint_sha256().empty() ? std::nullopt : std::optional<std::string>(e.last_fingerprint_sha256());
    if (rec.createdAt == 0)
        rec.createdAt = nowMs();
    rec.updatedAt = nowMs();
    if (auto s = store.endpoints.upsert(rec); !s)
        return s;

    if (auto old = store.endpointAddresses.listForEndpoint(id))
        for (const auto& a : *old)
            (void)store.endpointAddresses.remove(a.id);
    int prio = 0;
    for (const auto& addr : e.addresses()) {
        storage::EndpointAddressRecord a;
        a.id = Uuid::generate();
        a.endpointId = id;
        a.address = addr;
        a.priority = prio++;
        if (auto s = store.endpointAddresses.insert(a); !s)
            return s;
    }

    if (auto old = store.connectionProfiles.listForEndpoint(id)) {
        for (const auto& p : *old) {
            bool keep = false;
            for (const auto& np : e.profiles())
                keep = keep || idFromBytes<ConnectionProfileId>(np.id()) == p.id;
            if (!keep)
                (void)store.connectionProfiles.remove(p.id);
        }
    }
    for (const auto& p : e.profiles()) {
        storage::ConnectionProfileRecord r;
        r.id = idFromBytes<ConnectionProfileId>(p.id());
        if (r.id.isNil())
            return fail(ErrorCode::InvalidArgument, "connection profile id missing");
        r.endpointId = id;
        r.name = p.name().empty() ? "default" : p.name();
        r.protocol = static_cast<std::int32_t>(p.protocol());
        r.sessionMode = static_cast<std::int32_t>(p.session_mode());
        if (p.port() != 0)
            r.port = static_cast<std::int32_t>(p.port());
        r.settingsJson = toJson(p);
        if (auto cred = optId<CredentialId>(p.credential_id()); cred && store.credentials.get(*cred))
            r.credentialRef = cred;
        if (auto s = store.connectionProfiles.upsert(r); !s)
            return s;
    }

    if (auto old = store.wakeProfiles.listForEndpoint(id))
        for (const auto& w : *old)
            (void)store.wakeProfiles.remove(w.id);
    if (e.has_wake_on_lan() && !e.wake_on_lan().mac_address().empty()) {
        storage::WakeProfileRecord w;
        w.id = Uuid::generate();
        w.endpointId = id;
        w.macAddress = e.wake_on_lan().mac_address();
        w.settingsJson = toJson(e.wake_on_lan());
        if (auto s = store.wakeProfiles.insert(w); !s)
            return s;
    }
    // The companion running on the endpoint (Endpoint.companion_id), as a UUID string ("" = none).
    {
        const auto comp = Uuid::fromBytes(e.companion_id());
        (void)store.settings.set(
            "endpoint.companion." + id.toString(),
            QJsonDocument(QJsonArray{QString::fromStdString(comp && !comp->isNil() ? comp->toString() : std::string())})
                .toJson(QJsonDocument::Compact)
                .toStdString());
    }
    if (!e.icon().empty())
        (void)store.settings.set(
            "endpoint.icon." + id.toString(),
            QJsonDocument(QJsonArray{QString::fromStdString(e.icon())}).toJson(QJsonDocument::Compact).toStdString());
    return {};
}

Result<std::vector<v1::Endpoint>> loadEndpoints(storage::Store& store) {
    auto rows = store.endpoints.list();
    if (!rows)
        return std::unexpected(rows.error());
    std::vector<v1::Endpoint> out;
    for (const auto& r : *rows) {
        v1::Endpoint e;
        e.set_id(r.id.value.toBytes());
        e.set_display_name(r.displayName);
        if (r.presentationAlias)
            e.set_alias(*r.presentationAlias);
        e.set_os_family(static_cast<v1::OsFamily>(r.osFamily));
        zoneFromText(r.trustZone, &e);
        if (r.directSlot)
            e.set_slot(static_cast<std::uint32_t>(*r.directSlot));
        if (r.notes)
            e.set_notes(*r.notes);
        for (auto& t : stringListFromJson(r.tagsJson))
            e.add_tags(t);
        if (r.hostColor)
            e.set_colour(*r.hostColor);
        if (r.lastIdentityFingerprint)
            e.set_last_fingerprint_sha256(*r.lastIdentityFingerprint);
        if (auto addrs = store.endpointAddresses.listForEndpoint(r.id))
            for (const auto& a : *addrs)
                e.add_addresses(a.address);
        if (auto profiles = store.connectionProfiles.listForEndpoint(r.id)) {
            for (const auto& p : *profiles) {
                auto* np = e.add_profiles();
                if (!fromJson(p.settingsJson, np) || np->id().empty()) {
                    np->Clear();
                    np->set_name(p.name);
                    np->set_protocol(static_cast<v1::Protocol>(p.protocol));
                    np->set_session_mode(static_cast<v1::SessionMode>(p.sessionMode));
                    if (p.port)
                        np->set_port(static_cast<std::uint32_t>(*p.port));
                    if (p.credentialRef)
                        np->set_credential_id(p.credentialRef->value.toBytes());
                }
                np->set_id(p.id.value.toBytes());
                np->set_endpoint_id(r.id.value.toBytes());
            }
        }
        if (auto wakes = store.wakeProfiles.listForEndpoint(r.id); wakes && !wakes->empty()) {
            if (!fromJson(wakes->front().settingsJson, e.mutable_wake_on_lan()))
                e.mutable_wake_on_lan()->Clear();
            e.mutable_wake_on_lan()->set_mac_address(wakes->front().macAddress);
        }
        if (auto icon = store.settings.value("endpoint.icon." + r.id.toString()); icon && *icon) {
            auto v = stringListFromJson(**icon);
            if (!v.empty())
                e.set_icon(v.front());
        }
        if (auto comp = store.settings.value("endpoint.companion." + r.id.toString()); comp && *comp) {
            auto v = stringListFromJson(**comp);
            if (!v.empty())
                if (auto u = Uuid::parse(v.front()))
                    e.set_companion_id(u->toBytes());
        }
        out.push_back(std::move(e));
    }
    return out;
}

Status saveWorkspace(storage::Store& store, const v1::Workspace& w) {
    storage::WorkspaceBundle b;
    b.workspace.id = idFromBytes<WorkspaceId>(w.id());
    if (b.workspace.id.isNil())
        return fail(ErrorCode::InvalidArgument, "workspace id missing");
    if (auto existing = store.workspaces.get(b.workspace.id))
        b.workspace = *existing;
    b.workspace.name = w.name();
    b.workspace.directSlot =
        w.slot() == 0 ? std::nullopt : std::optional<std::int32_t>(static_cast<std::int32_t>(w.slot()));
    b.workspace.topologyId = optId<TopologyProfileId>(w.topology_profile_id());
    if (b.workspace.topologyId && !store.topologies.get(*b.workspace.topologyId))
        b.workspace.topologyId.reset();
    v1::Workspace persisted = w;
    persisted.set_active(false);
    for (auto& t : *persisted.mutable_tiles()) {
        t.clear_session_id();
        t.clear_visibility();
    }
    b.workspace.policyJson = toJson(persisted);
    b.workspace.privacyMode = w.privacy_mode();
    b.workspace.protectedLayout = w.protected_layout();
    if (b.workspace.createdAt == 0)
        b.workspace.createdAt = nowMs();
    b.workspace.updatedAt = nowMs();
    int ordinal = 0;
    for (const auto& z : w.zones()) {
        storage::ZoneRecord r;
        r.id = idFromBytes<ZoneId>(z.id());
        if (r.id.isNil())
            return fail(ErrorCode::InvalidArgument, "zone id missing");
        r.workspaceId = b.workspace.id;
        r.topologyId = b.workspace.topologyId;
        r.name = z.name();
        r.displayRef = z.display_key();
        r.x = z.rect().x();
        r.y = z.rect().y();
        r.width = z.rect().width();
        r.height = z.rect().height();
        r.ordinal = ordinal++;
        b.zones.push_back(r);
    }
    for (const auto& t : w.tiles()) {
        storage::TileRecord r;
        r.id = idFromBytes<TileId>(t.id());
        if (r.id.isNil())
            return fail(ErrorCode::InvalidArgument, "tile id missing");
        r.workspaceId = b.workspace.id;
        r.zoneId = optId<ZoneId>(t.zone_id());
        r.endpointId = optId<EndpointId>(t.endpoint_id());
        r.profileId = optId<ConnectionProfileId>(t.connection_profile_id());
        if (r.profileId && !store.connectionProfiles.get(*r.profileId))
            r.profileId.reset();
        r.x = t.rect().x();
        r.y = t.rect().y();
        r.width = t.rect().width() > 0 ? t.rect().width() : 1.0;
        r.height = t.rect().height() > 0 ? t.rect().height() : 1.0;
        r.zOrder = t.z_order();
        r.fitMode = static_cast<std::int32_t>(t.fit_mode());
        r.audioPinned = t.audio_pinned();
        r.labelVisible = t.label_visible();
        r.inputEligible = t.input_eligible();
        r.layoutLocked = t.layout_locked();
        b.tiles.push_back(r);
    }
    return store.workspaces.saveBundle(b);
}

Result<std::vector<v1::Workspace>> loadWorkspaces(storage::Store& store) {
    auto rows = store.workspaces.list();
    if (!rows)
        return std::unexpected(rows.error());
    std::vector<v1::Workspace> out;
    for (const auto& r : *rows) {
        v1::Workspace w;
        if (!fromJson(r.policyJson, &w) || w.id().empty()) {
            w.Clear();
            w.set_name(r.name);
            if (r.directSlot)
                w.set_slot(static_cast<std::uint32_t>(*r.directSlot));
            if (r.topologyId)
                w.set_topology_profile_id(r.topologyId->value.toBytes());
            w.set_privacy_mode(r.privacyMode);
            w.set_protected_layout(r.protectedLayout);
            if (auto b = store.workspaces.loadBundle(r.id)) {
                for (const auto& z : b->zones) {
                    auto* nz = w.add_zones();
                    nz->set_id(z.id.value.toBytes());
                    nz->set_name(z.name);
                    nz->set_display_key(z.displayRef);
                    nz->mutable_rect()->set_x(z.x);
                    nz->mutable_rect()->set_y(z.y);
                    nz->mutable_rect()->set_width(z.width);
                    nz->mutable_rect()->set_height(z.height);
                }
                for (const auto& t : b->tiles) {
                    auto* nt = w.add_tiles();
                    nt->set_id(t.id.value.toBytes());
                    if (t.zoneId)
                        nt->set_zone_id(t.zoneId->value.toBytes());
                    if (t.endpointId)
                        nt->set_endpoint_id(t.endpointId->value.toBytes());
                    if (t.profileId)
                        nt->set_connection_profile_id(t.profileId->value.toBytes());
                    nt->mutable_rect()->set_x(t.x);
                    nt->mutable_rect()->set_y(t.y);
                    nt->mutable_rect()->set_width(t.width);
                    nt->mutable_rect()->set_height(t.height);
                    nt->set_z_order(t.zOrder);
                    nt->set_fit_mode(static_cast<v1::FitMode>(t.fitMode));
                    nt->set_audio_pinned(t.audioPinned);
                    nt->set_label_visible(t.labelVisible);
                    nt->set_input_eligible(t.inputEligible);
                    nt->set_layout_locked(t.layoutLocked);
                }
            }
        }
        w.set_id(r.id.value.toBytes());
        out.push_back(std::move(w));
    }
    return out;
}

Status saveTopology(storage::Store& store, const v1::TopologyProfile& t) {
    storage::TopologyProfileRecord r;
    r.id = idFromBytes<TopologyProfileId>(t.id());
    if (r.id.isNil())
        return fail(ErrorCode::InvalidArgument, "topology id missing");
    if (auto existing = store.topologies.get(r.id))
        r = *existing;
    r.name = t.name();
    r.fingerprintJson =
        QJsonDocument(QJsonArray{QString::fromStdString(t.fingerprint())}).toJson(QJsonDocument::Compact).toStdString();
    v1::TopologyProfile persisted = t;
    persisted.set_active(false);
    r.matchPolicyJson = toJson(persisted);
    if (r.createdAt == 0)
        r.createdAt = nowMs();
    r.updatedAt = nowMs();
    return store.topologies.upsert(r);
}

Result<std::vector<v1::TopologyProfile>> loadTopologies(storage::Store& store) {
    auto rows = store.topologies.list();
    if (!rows)
        return std::unexpected(rows.error());
    std::vector<v1::TopologyProfile> out;
    for (const auto& r : *rows) {
        v1::TopologyProfile t;
        if (!fromJson(r.matchPolicyJson, &t))
            t.Clear();
        t.set_id(r.id.value.toBytes());
        t.set_name(r.name);
        out.push_back(std::move(t));
    }
    return out;
}

Status saveCredential(storage::Store& store, const v1::CredentialInfo& c) {
    storage::CredentialProfileRecord r;
    r.id = idFromBytes<CredentialId>(c.id());
    if (r.id.isNil())
        return fail(ErrorCode::InvalidArgument, "credential id missing");
    if (auto existing = store.credentials.get(r.id))
        r = *existing;
    r.label = c.name().empty() ? r.id.toString() : c.name();
    r.username = c.username().empty() ? std::nullopt : std::optional<std::string>(c.username());
    r.domain = c.domain().empty() ? std::nullopt : std::optional<std::string>(c.domain());
    r.authType = static_cast<std::int32_t>(c.kind());
    r.sealedSecretLocator = "vault:" + r.id.toString();
    QJsonArray allowed;
    for (const auto& raw : c.allowed_endpoint_ids())
        if (auto u = Uuid::fromBytes(raw))
            allowed.append(QString::fromStdString(u->toString()));
    r.allowedEndpointsJson = QJsonDocument(allowed).toJson(QJsonDocument::Compact).toStdString();
    if (c.last_validated_unix_ms() != 0)
        r.lastValidatedAt = c.last_validated_unix_ms();
    return store.credentials.upsert(r);
}

Result<std::vector<v1::CredentialInfo>> loadCredentials(storage::Store& store) {
    auto rows = store.credentials.list();
    if (!rows)
        return std::unexpected(rows.error());
    std::vector<v1::CredentialInfo> out;
    for (const auto& r : *rows) {
        v1::CredentialInfo c;
        c.set_id(r.id.value.toBytes());
        c.set_name(r.label);
        if (r.username)
            c.set_username(*r.username);
        if (r.domain)
            c.set_domain(*r.domain);
        c.set_kind(static_cast<v1::CredentialKind>(r.authType));
        for (const auto& s : stringListFromJson(r.allowedEndpointsJson))
            if (auto u = Uuid::parse(s))
                c.add_allowed_endpoint_ids(u->toBytes());
        if (r.lastValidatedAt)
            c.set_last_validated_unix_ms(*r.lastValidatedAt);
        out.push_back(std::move(c));
    }
    return out;
}

std::string pinnedFingerprint(storage::Store& store, const ConnectionProfileId& profile) {
    auto pinned = store.knownIdentities.pinnedForProfile(profile);
    if (!pinned || pinned->empty())
        return {};
    std::string fp = pinned->back().fingerprint;
    for (const auto& p : *pinned)
        if (p.lastSeenAt >= pinned->back().lastSeenAt)
            fp = p.fingerprint;
    if (fp.rfind("sha256:", 0) == 0)
        fp = fp.substr(7);
    return fp;
}

Status pinFingerprint(storage::Store& store, const ConnectionProfileId& profile, const std::string& fingerprint) {
    if (auto old = store.knownIdentities.pinnedForProfile(profile)) {
        for (auto rec : *old) {
            rec.state = storage::IdentityState::Superseded;
            (void)store.knownIdentities.update(rec);
        }
    }
    const std::string stored = "sha256:" + fingerprint;
    storage::KnownIdentityRecord rec;
    if (auto existing = store.knownIdentities.find(profile, stored)) {
        rec = *existing;
    } else {
        rec.id = Uuid::generate();
        rec.profileId = profile;
        rec.fingerprint = stored;
        rec.firstSeenAt = nowMs();
    }
    rec.lastSeenAt = nowMs();
    rec.state = storage::IdentityState::Pinned;
    return store.knownIdentities.upsert(rec);
}

}  // namespace remotewm::core::persist
