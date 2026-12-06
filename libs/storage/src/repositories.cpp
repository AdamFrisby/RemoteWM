#include "remotewm/storage/repositories.h"

#include "table.h"

namespace remotewm::storage {

using detail::tableDef;
using detail::toValue;

namespace {
Value sv(std::string_view s) {
    return Value{std::string(s)};
}
Value iv(std::int64_t i) {
    return Value{i};
}
}  // namespace

template <typename R, typename Id>
Status Repository<R, Id>::insert(const R& r) {
    return detail::writeRow(*db_, tableDef<R>().insertSql, r);
}

template <typename R, typename Id>
Status Repository<R, Id>::upsert(const R& r) {
    return detail::writeRow(*db_, tableDef<R>().upsertSql, r);
}

template <typename R, typename Id>
Status Repository<R, Id>::update(const R& r) {
    const auto& def = tableDef<R>();
    auto st = db_->cached(def.updateSql);
    if (!st)
        return std::unexpected(st.error());
    int i = 1;
    for (std::size_t c = 1; c < def.cols.size(); ++c) {
        if (auto s = st->bind(i++, def.cols[c].get(r)); !s)
            return s;
    }
    if (auto s = st->bind(i, def.cols[0].get(r)); !s)
        return s;
    if (auto s = st->run(); !s)
        return s;
    if (db_->changes() == 0)
        return fail(ErrorCode::NotFound, def.table + ": no such row");
    return {};
}

template <typename R, typename Id>
Status Repository<R, Id>::remove(const Id& id) {
    const auto& def = tableDef<R>();
    if (auto s = db_->run(def.deleteSql, {toValue(id)}); !s)
        return s;
    if (db_->changes() == 0)
        return fail(ErrorCode::NotFound, def.table + ": no such row");
    return {};
}

template <typename R, typename Id>
Result<R> Repository<R, Id>::get(const Id& id) const {
    return one(tableDef<R>().cols[0].name + "=?", {toValue(id)});
}

template <typename R, typename Id>
Result<std::vector<R>> Repository<R, Id>::list() const {
    const auto& def = tableDef<R>();
    return detail::selectRows<R>(*db_, def.selectSql + def.orderBy, {});
}

template <typename R, typename Id>
Result<std::int64_t> Repository<R, Id>::count() const {
    auto v = db_->scalar(tableDef<R>().countSql);
    if (!v)
        return std::unexpected(v.error());
    return std::get<std::int64_t>(*v);
}

template <typename R, typename Id>
Result<std::vector<R>> Repository<R, Id>::where(std::string_view clause, std::initializer_list<Value> args) const {
    std::string sql = tableDef<R>().selectSql + " WHERE ";
    sql += clause;
    return detail::selectRows<R>(*db_, sql, std::span<const Value>(args.begin(), args.size()));
}

template <typename R, typename Id>
Result<R> Repository<R, Id>::one(std::string_view clause, std::initializer_list<Value> args) const {
    auto rows = where(clause, args);
    if (!rows)
        return std::unexpected(rows.error());
    if (rows->empty())
        return fail(ErrorCode::NotFound, tableDef<R>().table + ": not found");
    return std::move(rows->front());
}

template class Repository<EndpointRecord, EndpointId>;
template class Repository<EndpointAddressRecord, Uuid>;
template class Repository<WakeProfileRecord, Uuid>;
template class Repository<CredentialProfileRecord, CredentialId>;
template class Repository<ConnectionProfileRecord, ConnectionProfileId>;
template class Repository<TopologyProfileRecord, TopologyProfileId>;
template class Repository<WorkspaceRecord, WorkspaceId>;
template class Repository<ZoneRecord, ZoneId>;
template class Repository<TileRecord, TileId>;
template class Repository<RelayRecord, RelayId>;
template class Repository<CompanionRecord, CompanionId>;
template class Repository<VirtualDesktopDescriptorRecord, VirtualDesktopId>;
template class Repository<ProjectionRecord, ProjectionId>;
template class Repository<KnownIdentityRecord, Uuid>;
template class Repository<AuditEventRecord, Uuid>;
template class Repository<SettingRecord, std::string>;
template class Repository<WindowPlacementRecord, Uuid>;
template class Repository<DesktopStateRecord, std::string>;

// ---- endpoints ---------------------------------------------------------------
Result<EndpointRecord> EndpointRepository::findByAlias(std::string_view alias) const {
    auto exact = where("presentation_alias=?", {sv(alias)});
    if (!exact)
        return std::unexpected(exact.error());
    if (!exact->empty())
        return std::move(exact->front());
    auto byName = where("display_name=? COLLATE NOCASE LIMIT 2", {sv(alias)});
    if (!byName)
        return std::unexpected(byName.error());
    if (byName->empty())
        return fail(ErrorCode::NotFound, "endpoint alias not found");
    if (byName->size() > 1)
        return fail(ErrorCode::InvalidArgument, "endpoint name is ambiguous; use an alias or id");
    return std::move(byName->front());
}
Result<EndpointRecord> EndpointRepository::findBySlot(std::int32_t slot) const {
    return one("direct_slot=?", {iv(slot)});
}

Result<std::vector<EndpointAddressRecord>> EndpointAddressRepository::listForEndpoint(const EndpointId& id) const {
    return where("endpoint_id=? ORDER BY priority, address", {toValue(id)});
}
Result<std::vector<WakeProfileRecord>> WakeProfileRepository::listForEndpoint(const EndpointId& id) const {
    return where("endpoint_id=? ORDER BY wake_profile_id", {toValue(id)});
}
Result<CredentialProfileRecord> CredentialProfileRepository::findByLabel(std::string_view label) const {
    return one("label=? COLLATE NOCASE LIMIT 1", {sv(label)});
}
Result<std::vector<ConnectionProfileRecord>> ConnectionProfileRepository::listForEndpoint(const EndpointId& id) const {
    return where("endpoint_id=? ORDER BY name COLLATE NOCASE", {toValue(id)});
}
Result<ConnectionProfileRecord> ConnectionProfileRepository::findByName(const EndpointId& id,
                                                                        std::string_view name) const {
    return one("endpoint_id=? AND name=? COLLATE NOCASE LIMIT 1", {toValue(id), sv(name)});
}
Result<TopologyProfileRecord> TopologyProfileRepository::findByName(std::string_view name) const {
    return one("name=? COLLATE NOCASE LIMIT 1", {sv(name)});
}
Result<std::vector<ZoneRecord>> ZoneRepository::listForWorkspace(const WorkspaceId& id) const {
    return where("workspace_id=? ORDER BY ordinal, name, zone_id", {toValue(id)});
}
Result<std::vector<TileRecord>> TileRepository::listForWorkspace(const WorkspaceId& id) const {
    return where("workspace_id=? ORDER BY z_order, tile_id", {toValue(id)});
}
Result<std::vector<TileRecord>> TileRepository::listForEndpoint(const EndpointId& id) const {
    return where("endpoint_id=? ORDER BY workspace_id, z_order, tile_id", {toValue(id)});
}

// ---- workspaces --------------------------------------------------------------
Result<WorkspaceRecord> WorkspaceRepository::findByName(std::string_view name) const {
    return one("name=?", {sv(name)});
}
Result<WorkspaceRecord> WorkspaceRepository::findBySlot(std::int32_t slot) const {
    return one("direct_slot=?", {iv(slot)});
}

Status WorkspaceRepository::saveBundle(const WorkspaceBundle& b) {
    for (const auto& z : b.zones)
        if (z.workspaceId != b.workspace.id)
            return fail(ErrorCode::InvalidArgument, "zone belongs to another workspace");
    for (const auto& t : b.tiles)
        if (t.workspaceId != b.workspace.id)
            return fail(ErrorCode::InvalidArgument, "tile belongs to another workspace");
    auto tx = Transaction::begin(*db_);
    if (!tx)
        return std::unexpected(tx.error());
    if (auto s = upsert(b.workspace); !s)
        return s;
    const Value id = toValue(b.workspace.id);
    if (auto s = db_->run("DELETE FROM tiles WHERE workspace_id=?", {id}); !s)
        return s;
    if (auto s = db_->run("DELETE FROM zones WHERE workspace_id=?", {id}); !s)
        return s;
    for (const auto& z : b.zones)
        if (auto s = detail::writeRow(*db_, tableDef<ZoneRecord>().insertSql, z); !s)
            return s;
    for (const auto& t : b.tiles)
        if (auto s = detail::writeRow(*db_, tableDef<TileRecord>().insertSql, t); !s)
            return s;
    return tx->commit();
}

Result<WorkspaceBundle> WorkspaceRepository::loadBundle(const WorkspaceId& id) const {
    WorkspaceBundle b;
    auto tx = Transaction::begin(*db_);  // consistent snapshot of the three tables
    if (!tx)
        return std::unexpected(tx.error());
    auto ws = get(id);
    if (!ws)
        return std::unexpected(ws.error());
    b.workspace = std::move(*ws);
    auto zones = ZoneRepository(*db_).listForWorkspace(id);
    if (!zones)
        return std::unexpected(zones.error());
    b.zones = std::move(*zones);
    auto tiles = TileRepository(*db_).listForWorkspace(id);
    if (!tiles)
        return std::unexpected(tiles.error());
    b.tiles = std::move(*tiles);
    if (auto s = tx->commit(); !s)
        return std::unexpected(s.error());
    return b;
}

// ---- relays / companions / projections ----------------------------------------
Result<RelayRecord> RelayRepository::findByName(std::string_view name) const {
    return one("name=?", {sv(name)});
}
Result<CompanionRecord> CompanionRepository::findByEndpoint(const EndpointId& id) const {
    return one("endpoint_id=?", {toValue(id)});
}
Result<std::vector<VirtualDesktopDescriptorRecord>> VirtualDesktopDescriptorRepository::listForEndpoint(
    const EndpointId& id) const {
    return where("endpoint_id=? ORDER BY ordinal, descriptor_id", {toValue(id)});
}
Result<VirtualDesktopDescriptorRecord> VirtualDesktopDescriptorRepository::findByProviderId(
    const EndpointId& id, std::string_view providerId) const {
    return one("endpoint_id=? AND provider_id=?", {toValue(id), sv(providerId)});
}
Result<ProjectionRecord> ProjectionRepository::findByAlias(std::string_view alias) const {
    return one("alias=?", {sv(alias)});
}
Result<std::vector<ProjectionRecord>> ProjectionRepository::listForEndpoint(const EndpointId& id) const {
    return where("endpoint_id=? ORDER BY display_name COLLATE NOCASE", {toValue(id)});
}

// ---- identities ----------------------------------------------------------------
Result<std::vector<KnownIdentityRecord>> KnownIdentityRepository::listForProfile(const ConnectionProfileId& id) const {
    return where("profile_id=? ORDER BY first_seen_at, identity_id", {toValue(id)});
}
Result<std::vector<KnownIdentityRecord>> KnownIdentityRepository::pinnedForProfile(
    const ConnectionProfileId& id) const {
    return where("profile_id=? AND state=? ORDER BY first_seen_at, identity_id",
                 {toValue(id), toValue(IdentityState::Pinned)});
}
Result<KnownIdentityRecord> KnownIdentityRepository::find(const ConnectionProfileId& id,
                                                          std::string_view fingerprint) const {
    return one("profile_id=? AND fingerprint=?", {toValue(id), sv(fingerprint)});
}

// ---- audit -----------------------------------------------------------------------
Result<AuditEventRecord> AuditRepository::append(AuditEventRecord e) {
    if (e.id.isNil())
        e.id = Uuid::generate();
    if (e.timestamp == 0)
        e.timestamp = nowMs();
    if (auto s = insert(e); !s)
        return std::unexpected(s.error());
    return e;
}

Result<std::vector<AuditEventRecord>> AuditRepository::query(const AuditQuery& q) const {
    // Fixed statement text (cache friendly); absent filters are bound as NULL.
    static const std::string sql = tableDef<AuditEventRecord>().selectSql +
                                   " WHERE (?1 IS NULL OR timestamp >= ?1) AND (?2 IS NULL OR timestamp < ?2)"
                                   " AND (?3 IS NULL OR event_type = ?3) AND (?4 IS NULL OR endpoint_id = ?4)"
                                   " ORDER BY timestamp DESC, event_id LIMIT ?5";
    const Value args[] = {toValue(q.since), toValue(q.until), toValue(q.type), toValue(q.endpointId),
                          iv(q.limit < 0 ? 0 : q.limit)};
    return detail::selectRows<AuditEventRecord>(*db_, sql, args);
}

Result<std::int64_t> AuditRepository::pruneOlderThan(std::int64_t cutoffMs) {
    if (auto s = db_->run("DELETE FROM audit_events WHERE timestamp < ?", {iv(cutoffMs)}); !s)
        return std::unexpected(s.error());
    return db_->changes();
}

Result<std::int64_t> AuditRepository::pruneToMaxRows(std::int64_t maxRows) {
    if (maxRows < 0)
        return fail(ErrorCode::InvalidArgument, "maxRows must be >= 0");
    if (auto s = db_->run("DELETE FROM audit_events WHERE event_id IN ("
                          "SELECT event_id FROM audit_events ORDER BY timestamp DESC, event_id LIMIT -1 OFFSET ?)",
                          {iv(maxRows)});
        !s)
        return std::unexpected(s.error());
    return db_->changes();
}

// ---- settings ----------------------------------------------------------------------
Status SettingRepository::set(std::string_view key, std::string_view valueJson) {
    return upsert(SettingRecord{std::string(key), std::string(valueJson), nowMs()});
}
Result<std::optional<std::string>> SettingRepository::value(std::string_view key) const {
    auto rows = where("key=?", {sv(key)});
    if (!rows)
        return std::unexpected(rows.error());
    if (rows->empty())
        return std::optional<std::string>{};
    return std::optional<std::string>{rows->front().valueJson};
}

// ---- desktop mode: placements --------------------------------------------------------
Result<WindowPlacementRecord> WindowPlacementRepository::find(const EndpointId& endpoint, std::string_view appKey,
                                                              std::string_view titleKey, std::int32_t ordinal,
                                                              std::string_view topology) const {
    return one("endpoint_id=? AND app_key=? AND title_key=? AND ordinal=? AND topology=?",
               {toValue(endpoint), sv(appKey), sv(titleKey), iv(ordinal), sv(topology)});
}

Result<WindowPlacementRecord> WindowPlacementRepository::put(WindowPlacementRecord r, std::int64_t maxPerEndpoint) {
    if (r.appKey.empty() || r.topology.empty())
        return fail(ErrorCode::InvalidArgument, "placement needs an app key and a topology");
    if (r.appKey.size() > 256 || r.titleKey.size() > 256 || r.topology.size() > 256 || r.displayId.size() > 256 ||
        r.snap.size() > 64)
        return fail(ErrorCode::InvalidArgument, "placement key too long");
    if (maxPerEndpoint < 1)
        return fail(ErrorCode::InvalidArgument, "maxPerEndpoint must be >= 1");
    auto tx = Transaction::begin(*db_);
    if (!tx)
        return std::unexpected(tx.error());
    auto existing = find(r.endpointId, r.appKey, r.titleKey, r.ordinal, r.topology);
    if (!existing && existing.error().code != ErrorCode::NotFound)
        return std::unexpected(existing.error());
    if (r.id.isNil())
        r.id = existing ? existing->id : Uuid::generate();
    else if (existing && existing->id != r.id) {
        // The caller re-keyed one of its rows onto a natural key another row holds: that row is replaced.
        if (auto s = remove(existing->id); !s)
            return std::unexpected(s.error());
    }
    if (r.lastUsedAt == 0)
        r.lastUsedAt = nowMs();
    if (auto s = upsert(r); !s)
        return std::unexpected(s.error());
    if (auto p = pruneEndpoint(r.endpointId, maxPerEndpoint); !p)
        return std::unexpected(p.error());
    if (auto s = tx->commit(); !s)
        return std::unexpected(s.error());
    return r;
}

Result<std::vector<WindowPlacementRecord>> WindowPlacementRepository::listForTopology(std::string_view topology) const {
    if (topology.empty())
        return list();
    return where("topology=? ORDER BY last_used_at DESC, placement_id", {sv(topology)});
}
Result<std::vector<WindowPlacementRecord>> WindowPlacementRepository::listForEndpoint(const EndpointId& id) const {
    return where("endpoint_id=? ORDER BY last_used_at DESC, placement_id", {toValue(id)});
}

Result<std::int64_t> WindowPlacementRepository::pruneEndpoint(const EndpointId& id, std::int64_t keep) {
    if (keep < 0)
        return fail(ErrorCode::InvalidArgument, "keep must be >= 0");
    if (auto s = db_->run("DELETE FROM window_placements WHERE placement_id IN ("
                          "SELECT placement_id FROM window_placements WHERE endpoint_id=?1 "
                          "ORDER BY last_used_at DESC, placement_id LIMIT -1 OFFSET ?2)",
                          {toValue(id), iv(keep)});
        !s)
        return std::unexpected(s.error());
    return db_->changes();
}

Result<std::int64_t> WindowPlacementRepository::clear(const std::optional<EndpointId>& endpoint,
                                                      std::string_view topology) {
    if (auto s = db_->run(
            "DELETE FROM window_placements WHERE (?1 IS NULL OR endpoint_id=?1) AND (?2 IS NULL OR topology=?2)",
            {toValue(endpoint), topology.empty() ? Value{} : sv(topology)});
        !s)
        return std::unexpected(s.error());
    return db_->changes();
}

// ---- desktop mode: per-topology state -----------------------------------------------
Status DesktopStateRepository::set(std::string_view topology, std::string_view stateJson) {
    if (topology.empty() || topology.size() > 256)
        return fail(ErrorCode::InvalidArgument, "desktop state needs a topology fingerprint");
    return upsert(DesktopStateRecord{std::string(topology), std::string(stateJson), nowMs()});
}
Result<std::optional<std::string>> DesktopStateRepository::value(std::string_view topology) const {
    auto rows = where("topology=?", {sv(topology)});
    if (!rows)
        return std::unexpected(rows.error());
    if (rows->empty())
        return std::optional<std::string>{};
    return std::optional<std::string>{rows->front().stateJson};
}

}  // namespace remotewm::storage
