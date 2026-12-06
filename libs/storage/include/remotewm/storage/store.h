// Store: opens the database, migrates it, and exposes every repository.
#pragma once
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/storage/database.h"
#include "remotewm/storage/migrations.h"
#include "remotewm/storage/repositories.h"

namespace remotewm::storage {

struct StoreOptions {
    std::string appVersion = "dev";
    bool backupBeforeMigrate = true;
    bool synchronousFull = false;
    int busyTimeoutMs = 5000;
    std::vector<Migration> migrations;  // empty = builtinMigrations() (tests inject their own)
};

struct ExportOptions {
    bool includeAudit = false;
    int indent = 2;  // -1 = compact
};

enum class ImportMode { Replace, Merge };  // Replace wipes non-audit state first; Merge upserts by id

struct ImportReport {
    std::int64_t rows = 0;
    int unresolvedReferences = 0;  // workspace import: tile/zone references nulled because the target is absent
};

class Store {
public:
    // Migration failure: rolled back; if the file is then not intact the pre-migration
    // backup is restored. The error is returned either way (never a half-migrated store).
    static Result<std::unique_ptr<Store>> open(const std::filesystem::path& path, const StoreOptions& options = {});

    Database& db() { return *db_; }
    const MigrationReport& migrationReport() const { return report_; }
    Result<int> schemaVersion() { return currentSchemaVersion(*db_); }
    Status integrityCheck(bool quick = false) { return db_->integrityCheck(quick); }

    EndpointRepository endpoints;
    EndpointAddressRepository endpointAddresses;
    WakeProfileRepository wakeProfiles;
    CredentialProfileRepository credentials;
    ConnectionProfileRepository connectionProfiles;
    TopologyProfileRepository topologies;
    WorkspaceRepository workspaces;
    ZoneRepository zones;
    TileRepository tiles;
    RelayRepository relays;
    CompanionRepository companions;
    VirtualDesktopDescriptorRepository virtualDesktops;
    ProjectionRepository projections;
    KnownIdentityRepository knownIdentities;
    AuditRepository audit;
    SettingRepository settings;
    WindowPlacementRepository windowPlacements;
    DesktopStateRepository desktopStates;

    // Versioned JSON of all non-secret state ({"format":"remotewm-export","format_version":1,...}).
    Result<std::string> exportJson(const ExportOptions& options = {});
    Result<ImportReport> importJson(std::string_view json, ImportMode mode = ImportMode::Replace);

    // `remotewm workspace export/import` ({"format":"remotewm-workspace",...}): workspace + zones + tiles.
    Result<std::string> exportWorkspaceJson(const WorkspaceId& id, int indent = 2);
    // newIds=true re-keys workspace/zones/tiles (import as a copy); name/slot conflicts → AlreadyExists.
    Result<ImportReport> importWorkspaceJson(std::string_view json, bool newIds = false);

private:
    explicit Store(std::unique_ptr<Database> db);
    std::unique_ptr<Database> db_;
    MigrationReport report_;
};

}  // namespace remotewm::storage
