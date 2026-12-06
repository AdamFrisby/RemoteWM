#include "remotewm/storage/migrations.h"

#include <algorithm>
#include <exception>

namespace remotewm::storage {

namespace {

// v1: the §29.1 baseline. zones/tiles are first-class tables (rather than an opaque
// workspace_variants.definition_json) so cascades and transactional workspace saves are enforced by SQLite.
const char* kV1 = R"sql(
CREATE TABLE endpoints (
    endpoint_id BLOB PRIMARY KEY CHECK (length(endpoint_id) = 16),
    display_name TEXT NOT NULL CHECK (length(display_name) > 0),
    presentation_alias TEXT,
    os_family INTEGER NOT NULL,
    trust_zone TEXT,
    direct_slot INTEGER,
    notes TEXT,
    tags_json TEXT NOT NULL DEFAULT '[]' CHECK (json_valid(tags_json)),
    last_identity_fingerprint TEXT,
    last_status INTEGER NOT NULL DEFAULT 0,
    projection_capability_json TEXT NOT NULL DEFAULT '{}' CHECK (json_valid(projection_capability_json)),
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL
) WITHOUT ROWID;
CREATE UNIQUE INDEX endpoints_alias ON endpoints(presentation_alias) WHERE presentation_alias IS NOT NULL;
CREATE UNIQUE INDEX endpoints_slot ON endpoints(direct_slot) WHERE direct_slot IS NOT NULL;
CREATE INDEX endpoints_name ON endpoints(display_name COLLATE NOCASE);

CREATE TABLE endpoint_addresses (
    address_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    address TEXT NOT NULL,
    port_hint INTEGER,
    network_scope INTEGER NOT NULL,
    priority INTEGER NOT NULL,
    last_success_at INTEGER
) WITHOUT ROWID;
CREATE INDEX endpoint_addresses_endpoint ON endpoint_addresses(endpoint_id, priority);

CREATE TABLE credential_metadata (
    credential_ref BLOB PRIMARY KEY,
    label TEXT NOT NULL DEFAULT '',
    username TEXT,
    domain TEXT,
    auth_type INTEGER NOT NULL,
    sealed_secret_locator TEXT NOT NULL,
    policy_json TEXT NOT NULL CHECK (json_valid(policy_json)),
    allowed_endpoints_json TEXT NOT NULL DEFAULT '[]' CHECK (json_valid(allowed_endpoints_json)),
    last_validated_at INTEGER,
    expires_at INTEGER
) WITHOUT ROWID;

CREATE TABLE connection_profiles (
    profile_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    name TEXT NOT NULL,
    protocol INTEGER NOT NULL,
    session_mode INTEGER NOT NULL,
    port INTEGER,
    settings_json TEXT NOT NULL CHECK (json_valid(settings_json)),
    credential_ref BLOB REFERENCES credential_metadata(credential_ref) ON DELETE SET NULL,
    peer_identity_policy_json TEXT NOT NULL CHECK (json_valid(peer_identity_policy_json)),
    lifecycle_policy_json TEXT NOT NULL CHECK (json_valid(lifecycle_policy_json)),
    display_policy_json TEXT NOT NULL CHECK (json_valid(display_policy_json)),
    UNIQUE (endpoint_id, name)
) WITHOUT ROWID;
CREATE INDEX connection_profiles_credential ON connection_profiles(credential_ref);

CREATE TABLE topology_profiles (
    topology_id BLOB PRIMARY KEY,
    name TEXT NOT NULL,
    fingerprint_json TEXT NOT NULL CHECK (json_valid(fingerprint_json)),
    match_policy_json TEXT NOT NULL CHECK (json_valid(match_policy_json)),
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL
) WITHOUT ROWID;

CREATE TABLE workspaces (
    workspace_id BLOB PRIMARY KEY,
    name TEXT NOT NULL COLLATE NOCASE UNIQUE CHECK (length(name) > 0),
    direct_slot INTEGER,
    topology_id BLOB REFERENCES topology_profiles(topology_id) ON DELETE SET NULL,
    policy_json TEXT NOT NULL CHECK (json_valid(policy_json)),
    privacy_mode INTEGER NOT NULL DEFAULT 0,
    protected_layout INTEGER NOT NULL DEFAULT 0,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL
) WITHOUT ROWID;
CREATE UNIQUE INDEX workspaces_slot ON workspaces(direct_slot) WHERE direct_slot IS NOT NULL;
CREATE INDEX workspaces_topology ON workspaces(topology_id);

CREATE TABLE zones (
    zone_id BLOB PRIMARY KEY,
    workspace_id BLOB NOT NULL REFERENCES workspaces(workspace_id) ON DELETE CASCADE,
    topology_id BLOB REFERENCES topology_profiles(topology_id) ON DELETE SET NULL,
    name TEXT NOT NULL,
    display_ref TEXT NOT NULL DEFAULT '',
    x REAL NOT NULL, y REAL NOT NULL, width REAL NOT NULL, height REAL NOT NULL,
    ordinal INTEGER NOT NULL DEFAULT 0,
    CHECK (width > 0 AND height > 0)
) WITHOUT ROWID;
CREATE INDEX zones_workspace ON zones(workspace_id, ordinal);
CREATE INDEX zones_topology ON zones(topology_id);

CREATE TABLE wake_profiles (
    wake_profile_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    mac_address TEXT NOT NULL,
    relay_id BLOB,
    settings_json TEXT NOT NULL CHECK (json_valid(settings_json))
) WITHOUT ROWID;
CREATE INDEX wake_profiles_endpoint ON wake_profiles(endpoint_id);

CREATE TABLE peer_identities (
    identity_id BLOB PRIMARY KEY,
    profile_id BLOB NOT NULL REFERENCES connection_profiles(profile_id) ON DELETE CASCADE,
    identity_type INTEGER NOT NULL,
    fingerprint TEXT NOT NULL,
    first_seen_at INTEGER NOT NULL,
    last_seen_at INTEGER NOT NULL,
    state INTEGER NOT NULL,
    UNIQUE (profile_id, fingerprint)
) WITHOUT ROWID;

CREATE TABLE desktop_projections (
    projection_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    display_name TEXT NOT NULL,
    alias TEXT,
    provider_type INTEGER NOT NULL,
    provider_source_id TEXT,
    source_selector_json TEXT NOT NULL CHECK (json_valid(source_selector_json)),
    requested_mode INTEGER NOT NULL,
    negotiated_mode INTEGER,
    transport_profile_id BLOB REFERENCES connection_profiles(profile_id) ON DELETE SET NULL,
    display_policy_json TEXT NOT NULL CHECK (json_valid(display_policy_json)),
    lifecycle_policy_json TEXT NOT NULL CHECK (json_valid(lifecycle_policy_json)),
    permission_policy_json TEXT NOT NULL CHECK (json_valid(permission_policy_json)),
    last_bound_at INTEGER,
    state INTEGER NOT NULL
) WITHOUT ROWID;
CREATE UNIQUE INDEX desktop_projections_alias ON desktop_projections(alias) WHERE alias IS NOT NULL;
CREATE INDEX desktop_projections_endpoint ON desktop_projections(endpoint_id);
CREATE INDEX desktop_projections_transport ON desktop_projections(transport_profile_id);

CREATE TABLE tiles (
    tile_id BLOB PRIMARY KEY,
    workspace_id BLOB NOT NULL REFERENCES workspaces(workspace_id) ON DELETE CASCADE,
    zone_id BLOB REFERENCES zones(zone_id) ON DELETE SET NULL,
    endpoint_id BLOB REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    profile_id BLOB REFERENCES connection_profiles(profile_id) ON DELETE SET NULL,
    projection_id BLOB REFERENCES desktop_projections(projection_id) ON DELETE CASCADE,
    x REAL NOT NULL, y REAL NOT NULL, width REAL NOT NULL, height REAL NOT NULL,
    z_order INTEGER NOT NULL DEFAULT 0,
    fit_mode INTEGER NOT NULL DEFAULT 0,
    visibility_tier INTEGER NOT NULL DEFAULT 0,
    audio_pinned INTEGER NOT NULL DEFAULT 0,
    label_visible INTEGER NOT NULL DEFAULT 1,
    input_eligible INTEGER NOT NULL DEFAULT 1,
    layout_locked INTEGER NOT NULL DEFAULT 0,
    settings_json TEXT NOT NULL CHECK (json_valid(settings_json))
) WITHOUT ROWID;
CREATE INDEX tiles_workspace ON tiles(workspace_id, z_order);
CREATE INDEX tiles_zone ON tiles(zone_id);
CREATE INDEX tiles_endpoint ON tiles(endpoint_id);
CREATE INDEX tiles_profile ON tiles(profile_id);
CREATE INDEX tiles_projection ON tiles(projection_id);

CREATE TABLE audit_events (
    event_id BLOB PRIMARY KEY,
    timestamp INTEGER NOT NULL,
    event_type INTEGER NOT NULL,
    endpoint_id BLOB,
    session_id BLOB,
    metadata_json TEXT NOT NULL CHECK (json_valid(metadata_json))
) WITHOUT ROWID;
CREATE INDEX audit_events_time ON audit_events(timestamp);
CREATE INDEX audit_events_endpoint ON audit_events(endpoint_id, timestamp);

CREATE TABLE settings (
    key TEXT PRIMARY KEY,
    value_json TEXT NOT NULL CHECK (json_valid(value_json)),
    updated_at INTEGER NOT NULL
) WITHOUT ROWID;
)sql";

// v2: relays, companions, virtual desktop descriptors (§8.11–8.13); endpoint host colour and
// seamless-window preferences (ADR 0009).
const char* kV2 = R"sql(
ALTER TABLE endpoints ADD COLUMN host_color TEXT;
ALTER TABLE endpoints ADD COLUMN seamless_mode INTEGER NOT NULL DEFAULT 0;
ALTER TABLE endpoints ADD COLUMN seamless_prefs_json TEXT NOT NULL DEFAULT '{}' CHECK (json_valid(seamless_prefs_json));
ALTER TABLE endpoints ADD COLUMN companion_id BLOB;

CREATE TABLE relays (
    relay_id BLOB PRIMARY KEY,
    name TEXT NOT NULL COLLATE NOCASE UNIQUE,
    address TEXT NOT NULL,
    port INTEGER NOT NULL,
    identity_fingerprint TEXT,
    settings_json TEXT NOT NULL CHECK (json_valid(settings_json)),
    last_seen_at INTEGER
) WITHOUT ROWID;

CREATE TABLE companions (
    companion_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL UNIQUE REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    identity_fingerprint TEXT,
    address TEXT,
    port INTEGER,
    capabilities_json TEXT NOT NULL CHECK (json_valid(capabilities_json)),
    last_seen_at INTEGER
) WITHOUT ROWID;

CREATE TABLE virtual_desktop_descriptors (
    descriptor_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    provider_id TEXT,
    name TEXT NOT NULL,
    provider_type INTEGER NOT NULL,
    ordinal INTEGER NOT NULL,
    active INTEGER,
    capability_mode INTEGER NOT NULL,
    changes_physical_console INTEGER NOT NULL,
    multiple_projections INTEGER NOT NULL,
    permission_state INTEGER NOT NULL,
    identity_stability INTEGER NOT NULL,
    last_observed_at INTEGER NOT NULL
) WITHOUT ROWID;
CREATE INDEX vdd_endpoint ON virtual_desktop_descriptors(endpoint_id, ordinal);
CREATE UNIQUE INDEX vdd_provider ON virtual_desktop_descriptors(endpoint_id, provider_id) WHERE provider_id IS NOT NULL;
)sql";

// v3: desktop mode (ADR 0010). Placement history and per-topology desktop state are local to this controller.
const char* kV3 = R"sql(
CREATE TABLE window_placements (
    placement_id BLOB PRIMARY KEY CHECK (length(placement_id) = 16),
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    app_key TEXT NOT NULL,
    title_key TEXT NOT NULL DEFAULT '',
    ordinal INTEGER NOT NULL DEFAULT 0 CHECK (ordinal >= 0),
    topology TEXT NOT NULL,
    display_id TEXT NOT NULL DEFAULT '',
    x INTEGER NOT NULL,
    y INTEGER NOT NULL,
    width INTEGER NOT NULL CHECK (width >= 0),
    height INTEGER NOT NULL CHECK (height >= 0),
    desktop INTEGER NOT NULL DEFAULT 0,
    snap TEXT NOT NULL DEFAULT '',
    minimised INTEGER NOT NULL DEFAULT 0,
    maximised INTEGER NOT NULL DEFAULT 0,
    last_used_at INTEGER NOT NULL,
    UNIQUE (endpoint_id, app_key, title_key, ordinal, topology)
) WITHOUT ROWID;
CREATE INDEX window_placements_topology ON window_placements(topology, last_used_at);
CREATE INDEX window_placements_recent ON window_placements(endpoint_id, last_used_at);

CREATE TABLE desktop_state (
    topology TEXT PRIMARY KEY,
    state_json TEXT NOT NULL CHECK (json_valid(state_json)),
    updated_at INTEGER NOT NULL
) WITHOUT ROWID;
)sql";

std::filesystem::path backupPathFor(const std::filesystem::path& db, int version) {
    return std::filesystem::path(db.string() + ".bak-v" + std::to_string(version));
}

}  // namespace

const std::vector<Migration>& builtinMigrations() {
    static const std::vector<Migration> migrations = {
        {1, "baseline", [](Database& db) { return db.exec(kV1); }},
        {2, "relays_companions_seamless", [](Database& db) { return db.exec(kV2); }},
        {3, "desktop_mode_placements", [](Database& db) { return db.exec(kV3); }},
    };
    return migrations;
}

int latestSchemaVersion() {
    return builtinMigrations().back().version;
}

Result<int> currentSchemaVersion(Database& db) {
    auto has = db.scalar("SELECT count(*) FROM sqlite_master WHERE type='table' AND name='schema_version'");
    if (!has)
        return std::unexpected(has.error());
    if (std::get<std::int64_t>(*has) == 0)
        return 0;
    auto st = db.prepare("SELECT coalesce(max(version), 0) FROM schema_version");  // uncached: survives DDL churn
    if (!st)
        return std::unexpected(st.error());
    auto row = st->step();
    if (!row)
        return std::unexpected(row.error());
    return static_cast<int>(st->columnInt(0));
}

Result<MigrationReport> migrate(Database& db, const std::vector<Migration>& migrations, const MigrateOptions& options) {
    if (migrations.empty())
        return fail(ErrorCode::InvalidArgument, "no migrations supplied");
    int prev = 0;
    for (const auto& m : migrations) {
        if (m.version <= prev || !m.apply)
            return fail(ErrorCode::InvalidArgument, "migrations must be strictly increasing");
        prev = m.version;
    }
    auto current = currentSchemaVersion(db);
    if (!current)
        return std::unexpected(current.error());
    MigrationReport report{*current, *current, std::nullopt};
    const int latest = migrations.back().version;
    if (*current > latest)
        return fail(ErrorCode::Unsupported, "database schema version " + std::to_string(*current) +
                                                " is newer than this build supports (" + std::to_string(latest) + ")");
    if (*current == latest)
        return report;

    if (options.backup && *current > 0) {
        auto path = backupPathFor(db.path(), *current);
        if (auto s = db.backupTo(path); !s)
            return std::unexpected(Error{s.error().code, "pre-migration backup failed: " + s.error().message});
        report.backupPath = path;
    }

    // Statements prepared against the old schema must not survive a rollback of DDL.
    db.clearStatementCache();
    Status status;
    {
        auto tx = Transaction::begin(db);
        if (!tx)
            return std::unexpected(tx.error());
        status = db.exec(
            "CREATE TABLE IF NOT EXISTS schema_version ("
            "version INTEGER PRIMARY KEY, name TEXT NOT NULL, applied_at INTEGER NOT NULL, "
            "app_version TEXT NOT NULL)");
        for (const auto& m : migrations) {
            if (!status)
                break;
            if (m.version <= *current)
                continue;
            try {
                status = m.apply(db);
            } catch (const std::exception&) {
                status = fail(ErrorCode::Internal, "migration threw an exception");
            }
            if (!status) {
                status = fail(status.error().code, "migration " + std::to_string(m.version) + " (" + m.name +
                                                       ") failed: " + status.error().message);
                break;
            }
            status = db.run("INSERT INTO schema_version (version, name, applied_at, app_version) VALUES (?,?,?,?)",
                            {Value{static_cast<std::int64_t>(m.version)}, Value{m.name}, Value{nowMs()},
                             Value{options.appVersion}});
        }
        if (status) {
            status = db.integrityCheck(true);  // validate resulting schema before commit
            if (!status)
                status = fail(status.error().code, "post-migration validation failed: " + status.error().message);
        }
        if (status)
            status = tx->commit();
        // tx destructor rolls back if we did not commit
    }
    db.clearStatementCache();
    if (!status)
        return std::unexpected(status.error());
    report.toVersion = latest;
    return report;
}

Status restoreBackup(const std::filesystem::path& dbPath, const std::filesystem::path& backupPath) {
    std::error_code ec;
    if (!std::filesystem::exists(backupPath, ec))
        return fail(ErrorCode::NotFound, "backup file does not exist");
    std::filesystem::path tmp(dbPath.string() + ".restore-tmp");
    std::filesystem::copy_file(backupPath, tmp, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
        return fail(ErrorCode::IoError, "copy backup: " + ec.message());
    std::filesystem::remove(dbPath.string() + "-wal", ec);
    std::filesystem::remove(dbPath.string() + "-shm", ec);
    std::filesystem::rename(tmp, dbPath, ec);  // atomic replace
    if (ec)
        return fail(ErrorCode::IoError, "replace database: " + ec.message());
    return {};
}

}  // namespace remotewm::storage
