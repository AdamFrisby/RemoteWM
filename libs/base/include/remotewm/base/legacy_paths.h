// One-time migration of files and directories that carried the product's former name (RWS) before the RemoteWM
// rename, e.g. ~/.local/share/rws -> ~/.local/share/remotewm or rws.sqlite -> remotewm.sqlite. Qt-free.
#pragma once
#include <filesystem>
#include <initializer_list>
#include <string>

namespace remotewm {

enum class LegacyMove {
    NothingToDo,  // `legacy` does not exist
    Moved,        // `legacy` was renamed to `current`
    KeptBoth,     // both exist: nothing is touched, `current` wins (the legacy copy is left for the user)
    Failed,       // the rename failed (`error` says why); `legacy` is unchanged
};

struct LegacyMoveResult {
    LegacyMove outcome = LegacyMove::NothingToDo;
    std::string error;
};

// Renames `legacy` to `current` if `legacy` exists and `current` does not (creating `current`'s parent directory).
// Never overwrites, never copies across filesystems (a failed rename is reported, not retried).
LegacyMoveResult migrateLegacyPath(const std::filesystem::path& legacy, const std::filesystem::path& current) noexcept;

// migrateLegacyPath for a SQLite database: the main file and its -wal / -shm / -journal companions move together, and
// only when the main file moves.
LegacyMoveResult migrateLegacyDatabase(const std::filesystem::path& legacy,
                                       const std::filesystem::path& current) noexcept;

}  // namespace remotewm
