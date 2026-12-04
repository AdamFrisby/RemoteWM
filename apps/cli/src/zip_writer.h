#pragma once
// Minimal stored (uncompressed) ZIP writer for the diagnostics bundle (design §34.3).
#include <string>
#include <utility>
#include <vector>

namespace rws::cli {
// entries: (file name, contents). Returns the complete archive bytes.
std::string buildStoredZip(const std::vector<std::pair<std::string, std::string>>& entries);
}  // namespace rws::cli
