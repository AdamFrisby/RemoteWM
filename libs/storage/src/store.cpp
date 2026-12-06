#include "remotewm/storage/store.h"

#include "remotewm/base/log.h"

namespace remotewm::storage {

Store::Store(std::unique_ptr<Database> db)
    : endpoints(*db),
      endpointAddresses(*db),
      wakeProfiles(*db),
      credentials(*db),
      connectionProfiles(*db),
      topologies(*db),
      workspaces(*db),
      zones(*db),
      tiles(*db),
      relays(*db),
      companions(*db),
      virtualDesktops(*db),
      projections(*db),
      knownIdentities(*db),
      audit(*db),
      settings(*db),
      windowPlacements(*db),
      desktopStates(*db),
      db_(std::move(db)) {}

Result<std::unique_ptr<Store>> Store::open(const std::filesystem::path& path, const StoreOptions& options) {
    OpenOptions oo;
    oo.busyTimeoutMs = options.busyTimeoutMs;
    oo.synchronousFull = options.synchronousFull;
    auto db = Database::open(path, oo);
    if (!db)
        return std::unexpected(db.error());

    const auto& migrations = options.migrations.empty() ? builtinMigrations() : options.migrations;
    auto before = currentSchemaVersion(**db);
    if (!before)
        return std::unexpected(before.error());
    MigrateOptions mo{options.appVersion, options.backupBeforeMigrate};
    auto report = migrate(**db, migrations, mo);
    if (!report) {
        // The migration transaction was rolled back. Confirm the file really is back at the
        // old version and intact; otherwise fall back to the pre-migration snapshot.
        auto after = currentSchemaVersion(**db);
        const bool intact = after && *after == *before && (*db)->integrityCheck(true).has_value();
        std::filesystem::path backup(path.string() + ".bak-v" + std::to_string(*before));
        std::error_code ec;
        bool restored = false;
        if (!intact && options.backupBeforeMigrate && *before > 0 && std::filesystem::exists(backup, ec)) {
            db->reset();  // close before replacing the file
            restored = restoreBackup(path, backup).has_value();
        }
        log::error("storage", "storage.migration_failed",
                   {{"from_version", *before},
                    {"rolled_back", intact},
                    {"restored_backup", restored},
                    {"code", toString(report.error().code)}});
        return std::unexpected(report.error());
    }
    if (report->fromVersion != report->toVersion)
        log::info("storage", "storage.migrated",
                  {{"from_version", report->fromVersion}, {"to_version", report->toVersion}});
    std::unique_ptr<Store> store(new Store(std::move(*db)));
    store->report_ = *report;
    return store;
}

}  // namespace remotewm::storage
