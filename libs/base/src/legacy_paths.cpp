#include "remotewm/base/legacy_paths.h"

#include "remotewm/base/log.h"

namespace remotewm {

namespace fs = std::filesystem;

LegacyMoveResult migrateLegacyPath(const fs::path& legacy, const fs::path& current) noexcept {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(legacy, ec)))
        return {};
    if (fs::exists(fs::symlink_status(current, ec)))
        return {LegacyMove::KeptBoth, {}};
    if (current.has_parent_path())
        fs::create_directories(current.parent_path(), ec);
    ec.clear();
    fs::rename(legacy, current, ec);
    if (ec) {
        log::warn("base", "legacy_path.migrate_failed",
                  {{"from", legacy.string()}, {"to", current.string()}, {"error", ec.message()}});
        return {LegacyMove::Failed, ec.message()};
    }
    log::info("base", "legacy_path.migrated", {{"from", legacy.string()}, {"to", current.string()}});
    return {LegacyMove::Moved, {}};
}

LegacyMoveResult migrateLegacyDatabase(const fs::path& legacy, const fs::path& current) noexcept {
    auto main = migrateLegacyPath(legacy, current);
    if (main.outcome != LegacyMove::Moved)
        return main;
    for (const char* suffix : {"-wal", "-shm", "-journal"}) {
        fs::path from = legacy, to = current;
        from += suffix;
        to += suffix;
        std::error_code ec;
        if (fs::exists(fs::symlink_status(to, ec)))
            fs::remove(to, ec);  // a stale companion of a db that did not exist
        (void)migrateLegacyPath(from, to);
    }
    return main;
}

}  // namespace remotewm
