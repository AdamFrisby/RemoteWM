// Guard helper proving plaintext secrets never land in the database (design §8.10, §29.2).
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::storage {

struct SecretHit {
    std::size_t needleIndex = 0;  // index into `needles` (the needle itself is never echoed)
    std::filesystem::path file;   // db, -wal, -journal or a .bak-v* backup
    std::uint64_t offset = 0;
    std::string encoding;  // "raw", "hex", "utf16le"
};

// Byte-scans the database file, its WAL/journal and sibling "<db>.bak-v*" backups for each
// needle (raw bytes, lowercase hex, UTF-16LE). Empty result = clean.
Result<std::vector<SecretHit>> scanForSecrets(const std::filesystem::path& dbPath,
                                              const std::vector<std::string>& needles);

}  // namespace remotewm::storage
