// Durable, private file IO for vault artefacts (design §15.2, §29.2).
#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::vault {

// Writes `bytes` to a 0600 temp file next to `path`, fsyncs, renames over
// `path`, fsyncs the directory. On any failure the temp file is removed and the
// previous `path` content is untouched.
Status writeFileAtomic(const std::filesystem::path& path, std::span<const std::uint8_t> bytes);

// Reads a regular file owned by the current user with no group/other
// permission bits; anything else is PermissionDenied. Size is capped.
Result<std::vector<std::uint8_t>> readPrivateFile(const std::filesystem::path& path,
                                                  std::size_t maxSize);

namespace testhooks {
// Fault injection: the next writeFileAtomic fails after this many payload bytes
// reached the temp file (simulated crash/ENOSPC mid-write). One-shot.
void failNextWriteAfter(std::optional<std::size_t> bytes);
// When set, the injected fault leaves the partial temp file behind (as a crash would).
void leavePartialTempOnFault(bool leave);
}  // namespace testhooks

}  // namespace remotewm::vault
