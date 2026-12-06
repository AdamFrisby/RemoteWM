// File transfer manifests (ADR 0012): what a drag carries. Pure C++23, no Qt.
//
// A manifest is an ordered list of entries. Every entry has a stable id (unique, non-zero, assigned by the
// side that built the manifest and used by every later message), a RELATIVE path in wire form, a kind, a size
// (files) and a modification time. Wire-form paths:
//   - UTF-8, components separated by '/', no leading or trailing '/', no empty component;
//   - no component is "." or "..", none contains NUL; at most Limits::maxDepth components;
//   - each component is at most Limits::maxNameUnits UTF-16 code units, the path at most maxPathBytes bytes;
//   - a path's parent ("a/b" for "a/b/c") is a Directory entry that appears EARLIER in the manifest;
//   - no two entries have the same path (byte-exact; case-only and normalisation-only twins are resolved by the
//     receiver's name sanitisation, see sanitize.h).
// The manifest describes names as the SOURCE knows them; a receiver never uses them as local paths directly
// (sanitize.h maps them to safe local names for its OS).
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::transfer {

// Configurable bounds (ADR 0012 defaults). Every count and size coming from the other side is checked
// against these before anything is allocated.
struct Limits {
    std::uint64_t maxEntries = 10000;              // files + directories
    std::uint64_t maxTotalBytes = 20ull << 30;     // sum of file sizes (20 GiB)
    std::uint32_t maxDepth = 32;                   // path components
    std::uint32_t maxNameUnits = 255;              // UTF-16 code units per component
    std::uint32_t maxPathBytes = 4096;             // UTF-8 bytes of one relative path
    std::uint32_t maxManifestBytes = 8u << 20;     // encoded Offer message
    std::uint32_t maxReadBytes = 256u << 10;       // one ReadRequest / Data payload
    std::uint32_t maxReasonBytes = 64;             // error tokens
};

// 128-bit random transfer id; text form is 32 lowercase hex digits (also the staging directory name).
struct TransferId {
    std::array<std::uint8_t, 16> bytes{};
    static TransferId random();
    static std::optional<TransferId> parse(std::string_view hex);  // exactly 32 [0-9a-f]
    std::string str() const;
    bool isNull() const noexcept;
    auto operator<=>(const TransferId&) const = default;
};

enum class EntryKind : std::uint8_t { File = 0, Directory = 1 };

struct Entry {
    std::uint32_t id = 0;        // stable, unique, non-zero
    std::string path;            // wire form, see above
    EntryKind kind = EntryKind::File;
    std::uint64_t size = 0;      // files only (0 for directories)
    std::int64_t mtimeNs = 0;    // modification time, ns since the Unix epoch (0 = unknown)
    bool operator==(const Entry&) const = default;
};

struct Manifest {
    std::vector<Entry> entries;
    std::uint64_t totalBytes() const noexcept;
    std::size_t fileCount() const noexcept;
    const Entry* find(std::uint32_t id) const noexcept;  // linear; Index (below) for repeated lookups
    bool operator==(const Manifest&) const = default;
};

// Number of UTF-16 code units of a UTF-8 string; nullopt when it is not valid UTF-8.
std::optional<std::size_t> utf16Units(std::string_view utf8) noexcept;
bool validUtf8(std::string_view s) noexcept;

// Structure + limits. ProtocolError for malformed manifests (traversal, duplicates, orphans, bad UTF-8),
// ResourceExhausted for violated limits.
Status validateManifest(const Manifest& manifest, const Limits& limits = {});

// Builds a manifest from local absolute paths (the files a user dragged). Directories are walked recursively.
// Symlinks are NEVER followed: a symlink (at the top level or inside a directory) is skipped with reason
// "symlink"; sockets, FIFOs and devices with "special_file"; names that are not valid UTF-8 or violate the
// name limits with "bad_name"; unreadable directories with "unreadable". Two top-level items with the same
// name get " (2)", " (3)" ... appended (before the extension). Exceeding maxEntries / maxTotalBytes /
// maxDepth fails the whole build with ResourceExhausted (never a silently truncated drop).
struct SkippedPath {
    std::string path;    // local path
    std::string reason;  // token, see above
};
struct LocalManifest {
    Manifest manifest;
    std::vector<std::string> localPaths;  // index-aligned with manifest.entries: absolute local path
    std::vector<SkippedPath> skipped;
};
Result<LocalManifest> buildManifest(std::span<const std::string> paths, const Limits& limits = {});

// SHA-256 (FIPS 180-4), incremental.
class Sha256 {
public:
    Sha256() noexcept;
    void update(std::span<const std::uint8_t> data) noexcept;
    void update(const void* data, std::size_t size) noexcept;
    std::array<std::uint8_t, 32> finish() noexcept;  // the object must be reset() before reuse
    void reset() noexcept;
    static std::array<std::uint8_t, 32> of(std::span<const std::uint8_t> data) noexcept;

private:
    void block(const std::uint8_t* p) noexcept;
    std::array<std::uint32_t, 8> h_{};
    std::array<std::uint8_t, 64> buf_{};
    std::size_t used_ = 0;
    std::uint64_t total_ = 0;
};
using Digest256 = std::array<std::uint8_t, 32>;
std::string toHex(std::span<const std::uint8_t> bytes);

}  // namespace remotewm::transfer
