// Ordered forward migrations (design §29.3).
#pragma once
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/storage/database.h"

namespace remotewm::storage {

struct Migration {
    int version = 0;  // strictly increasing from 1
    std::string name;
    std::function<Status(Database&)> apply;  // runs inside the migration transaction
};

const std::vector<Migration>& builtinMigrations();
int latestSchemaVersion();  // highest builtin version

struct MigrateOptions {
    std::string appVersion = "dev";
    bool backup = true;  // snapshot "<db>.bak-v<from>" before upgrading a non-empty schema
};

struct MigrationReport {
    int fromVersion = 0;
    int toVersion = 0;
    std::optional<std::filesystem::path> backupPath;
};

// 0 when the schema_version table does not exist.
Result<int> currentSchemaVersion(Database& db);

// Applies all pending migrations in ONE transaction, then validates (foreign_key_check +
// integrity_check) before commit. On any failure everything is rolled back and the database
// stays at fromVersion. A database newer than the newest migration → ErrorCode::Unsupported.
Result<MigrationReport> migrate(Database& db, const std::vector<Migration>& migrations,
                                const MigrateOptions& options = {});

// Replaces the database file (and its -wal/-shm) with a backup. The database must be closed.
Status restoreBackup(const std::filesystem::path& dbPath, const std::filesystem::path& backupPath);

}  // namespace remotewm::storage
