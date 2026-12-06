// Typed repositories over remotewm::storage::Database (design §21.6 "typed repository layer").
#pragma once
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/storage/database.h"
#include "remotewm/storage/records.h"

namespace remotewm::storage {

// Generic CRUD. insert → AlreadyExists on duplicate key/unique column, InvalidArgument on
// FK/CHECK violation; update/get/remove → NotFound when the row is missing.
template <typename Record, typename Id>
class Repository {
public:
    explicit Repository(Database& db) : db_(&db) {}
    Status insert(const Record& record);
    Status update(const Record& record);
    Status upsert(const Record& record);  // insert or update in place (never delete+insert, so no cascades fire)
    Status remove(const Id& id);
    Result<Record> get(const Id& id) const;
    Result<std::vector<Record>> list() const;  // stable order (name/priority/ordinal where meaningful)
    Result<std::int64_t> count() const;

protected:
    Result<std::vector<Record>> where(std::string_view clause, std::initializer_list<Value> args) const;
    Result<Record> one(std::string_view clause, std::initializer_list<Value> args) const;  // NotFound if none
    Database* db_;
};

class EndpointRepository : public Repository<EndpointRecord, EndpointId> {
public:
    using Repository::Repository;
    // presentation_alias exact match first, then case-insensitive display name (must be unambiguous).
    Result<EndpointRecord> findByAlias(std::string_view alias) const;
    Result<EndpointRecord> findBySlot(std::int32_t directSlot) const;
};

class EndpointAddressRepository : public Repository<EndpointAddressRecord, Uuid> {
public:
    using Repository::Repository;
    Result<std::vector<EndpointAddressRecord>> listForEndpoint(const EndpointId&) const;  // by priority
};

class WakeProfileRepository : public Repository<WakeProfileRecord, Uuid> {
public:
    using Repository::Repository;
    Result<std::vector<WakeProfileRecord>> listForEndpoint(const EndpointId&) const;
};

class CredentialProfileRepository : public Repository<CredentialProfileRecord, CredentialId> {
public:
    using Repository::Repository;
    Result<CredentialProfileRecord> findByLabel(std::string_view label) const;
};

class ConnectionProfileRepository : public Repository<ConnectionProfileRecord, ConnectionProfileId> {
public:
    using Repository::Repository;
    Result<std::vector<ConnectionProfileRecord>> listForEndpoint(const EndpointId&) const;
    Result<ConnectionProfileRecord> findByName(const EndpointId&, std::string_view name) const;
};

class TopologyProfileRepository : public Repository<TopologyProfileRecord, TopologyProfileId> {
public:
    using Repository::Repository;
    Result<TopologyProfileRecord> findByName(std::string_view name) const;
};

class ZoneRepository : public Repository<ZoneRecord, ZoneId> {
public:
    using Repository::Repository;
    Result<std::vector<ZoneRecord>> listForWorkspace(const WorkspaceId&) const;
};

class TileRepository : public Repository<TileRecord, TileId> {
public:
    using Repository::Repository;
    Result<std::vector<TileRecord>> listForWorkspace(const WorkspaceId&) const;
    Result<std::vector<TileRecord>> listForEndpoint(const EndpointId&) const;
};

class WorkspaceRepository : public Repository<WorkspaceRecord, WorkspaceId> {
public:
    using Repository::Repository;
    Result<WorkspaceRecord> findByName(std::string_view name) const;  // case-insensitive
    Result<WorkspaceRecord> findBySlot(std::int32_t directSlot) const;
    // One transaction across workspace + zones + tiles: replaces the workspace's zones and
    // tiles with exactly the bundle's contents; any failure leaves the previous state intact.
    Status saveBundle(const WorkspaceBundle& bundle);
    Result<WorkspaceBundle> loadBundle(const WorkspaceId& id) const;
};

class RelayRepository : public Repository<RelayRecord, RelayId> {
public:
    using Repository::Repository;
    Result<RelayRecord> findByName(std::string_view name) const;
};

class CompanionRepository : public Repository<CompanionRecord, CompanionId> {
public:
    using Repository::Repository;
    Result<CompanionRecord> findByEndpoint(const EndpointId&) const;
};

class VirtualDesktopDescriptorRepository : public Repository<VirtualDesktopDescriptorRecord, VirtualDesktopId> {
public:
    using Repository::Repository;
    Result<std::vector<VirtualDesktopDescriptorRecord>> listForEndpoint(const EndpointId&) const;
    Result<VirtualDesktopDescriptorRecord> findByProviderId(const EndpointId&, std::string_view providerId) const;
};

class ProjectionRepository : public Repository<ProjectionRecord, ProjectionId> {
public:
    using Repository::Repository;
    Result<ProjectionRecord> findByAlias(std::string_view alias) const;
    Result<std::vector<ProjectionRecord>> listForEndpoint(const EndpointId&) const;
};

class KnownIdentityRepository : public Repository<KnownIdentityRecord, Uuid> {
public:
    using Repository::Repository;
    Result<std::vector<KnownIdentityRecord>> listForProfile(const ConnectionProfileId&) const;
    Result<std::vector<KnownIdentityRecord>> pinnedForProfile(const ConnectionProfileId&) const;
    Result<KnownIdentityRecord> find(const ConnectionProfileId&, std::string_view fingerprint) const;
};

struct AuditQuery {
    std::optional<std::int64_t> since;  // inclusive, ms
    std::optional<std::int64_t> until;  // exclusive, ms
    std::optional<AuditEventType> type;
    std::optional<EndpointId> endpointId;
    std::int64_t limit = 1000;  // newest first
};

class AuditRepository : public Repository<AuditEventRecord, Uuid> {
public:
    using Repository::Repository;
    Result<AuditEventRecord> append(AuditEventRecord event);  // fills id/timestamp; returns stored record
    Result<std::vector<AuditEventRecord>> query(const AuditQuery& q) const;
    Result<std::int64_t> pruneOlderThan(std::int64_t cutoffMs);  // returns rows deleted
    Result<std::int64_t> pruneToMaxRows(std::int64_t maxRows);   // keeps the newest maxRows
};

class SettingRepository : public Repository<SettingRecord, std::string> {
public:
    using Repository::Repository;
    Status set(std::string_view key, std::string_view valueJson);
    Result<std::optional<std::string>> value(std::string_view key) const;  // nullopt when unset
};

// Desktop-mode placement history (ADR 0010 §5). One row per natural key
// (endpoint, app key, title key, ordinal, topology); bounded per endpoint.
class WindowPlacementRepository : public Repository<WindowPlacementRecord, Uuid> {
public:
    using Repository::Repository;
    static constexpr std::int64_t kMaxPerEndpoint = 2000;
    // Insert, or replace the row holding the same natural key (its id is kept unless `record.id` names
    // another existing row, which is then re-keyed). Fills id / lastUsedAt, then prunes the endpoint's
    // history to `maxPerEndpoint` (oldest lastUsedAt first). Returns the stored record.
    Result<WindowPlacementRecord> put(WindowPlacementRecord record, std::int64_t maxPerEndpoint = kMaxPerEndpoint);
    Result<WindowPlacementRecord> find(const EndpointId&, std::string_view appKey, std::string_view titleKey,
                                       std::int32_t ordinal, std::string_view topology) const;
    // Newest first. Empty topology = every topology.
    Result<std::vector<WindowPlacementRecord>> listForTopology(std::string_view topology) const;
    Result<std::vector<WindowPlacementRecord>> listForEndpoint(const EndpointId&) const;
    Result<std::int64_t> pruneEndpoint(const EndpointId&, std::int64_t keep);  // rows deleted
    Result<std::int64_t> clear(const std::optional<EndpointId>& endpoint = {},
                               std::string_view topology = {});  // rows deleted
};

class DesktopStateRepository : public Repository<DesktopStateRecord, std::string> {
public:
    using Repository::Repository;
    Status set(std::string_view topology, std::string_view stateJson);          // InvalidArgument when not valid JSON
    Result<std::optional<std::string>> value(std::string_view topology) const;  // nullopt when unset
};

}  // namespace remotewm::storage
