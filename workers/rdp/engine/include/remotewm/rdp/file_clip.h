// RDP clipboard files (MS-RDPECLIP file streams; ADR 0012 phase 2): the FileGroupDescriptorW list and the
// FileContentsRequest bookkeeping, FreeRDP-free so it can be tested without a server.
//
// Controller -> remote ("drop by paste"): the client announces "FileGroupDescriptorW" (+ "Preferred DropEffect" =
// copy), answers the server's format data request with the descriptor list, and serves FileContentsRequest
// SIZE / RANGE (lindex = position in the list) from content the host provides (descriptors opened by core),
// clamped to the DECLARED size: a file that grew is never read past it.
// Remote -> controller: the server's descriptor list is decoded (hostile input: bounded, validated names) and
// ranges are pulled with FileContentsRequest RANGE.
#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::rdp {

struct ClipFileEntry {
    std::string path;  // relative, UTF-8, '/'-separated ("dir/file.txt"); the wire uses '\\'
    bool directory = false;
    std::uint64_t size = 0;    // files only
    std::int64_t mtimeNs = 0;  // 0 = unknown
    bool operator==(const ClipFileEntry&) const = default;
};

// Content of files the controller put on the remote clipboard. Called on the engine thread.
class ClipFileSource {
public:
    virtual ~ClipFileSource() = default;
    // Reads exactly out.size() bytes of entry `index` at `offset` (callers clamp to the declared size first).
    virtual Status read(std::uint32_t index, std::uint64_t offset, std::span<std::uint8_t> out) = 0;
};

inline constexpr std::size_t kFileDescriptorBytes = 592;          // sizeof(FILEDESCRIPTORW)
inline constexpr std::uint32_t kMaxClipFiles = 10000;             // ADR 0012 limit
inline constexpr std::size_t kMaxClipPathUnits = 259;             // cFileName[260] incl. the terminator
inline constexpr std::uint32_t kMaxFileContentsChunk = 8u << 20;  // largest RANGE answer we produce
inline constexpr const char* kFmtNameFileGroupW = "FileGroupDescriptorW";
inline constexpr const char* kFmtNameDropEffect = "Preferred DropEffect";
inline constexpr std::uint32_t kDropEffectCopy = 1;

// FILEGROUPDESCRIPTORW: u32 count + count * FILEDESCRIPTORW (flags FD_ATTRIBUTES | FD_FILESIZE | FD_WRITESTIME |
// FD_SHOWPROGRESSUI | FD_UNICODE; FILE_ATTRIBUTE_DIRECTORY for directories, parents listed before children).
Result<std::vector<std::uint8_t>> encodeFileGroupDescriptor(std::span<const ClipFileEntry> entries);
// Strict decoder for the server's list: count bounded by `maxEntries` and by the data length, names must be
// NUL-terminated within cFileName, valid UTF-16, relative, without "." / ".." / empty components or control
// characters. Sizes are taken only when FD_FILESIZE is set.
Result<std::vector<ClipFileEntry>> decodeFileGroupDescriptor(std::span<const std::uint8_t> data,
                                                             std::uint32_t maxEntries = kMaxClipFiles);

// FILETIME (100 ns ticks since 1601) <-> Unix ns.
std::uint64_t unixNsToFileTime(std::int64_t ns) noexcept;
std::int64_t fileTimeToUnixNs(std::uint64_t fileTime) noexcept;

// A FileContentsRequest RANGE clamped to a file of `size` bytes: nullopt when offset > size; length may be 0 at EOF.
struct ClampedRange {
    std::uint64_t offset = 0;
    std::uint32_t length = 0;
};
std::optional<ClampedRange> clampFileRange(std::uint64_t size, std::uint64_t offset, std::uint32_t requested,
                                           std::uint32_t maxChunk = kMaxFileContentsChunk) noexcept;

// What the server read of an offered list: bytes, requests, and files read to their end ("touched").
class FileServeTracker {
public:
    explicit FileServeTracker(std::vector<std::uint64_t> sizes = {}, std::vector<bool> directories = {});
    // A SIZE request (empty files count as read once their size was asked) or a served RANGE. Returns true when
    // the entry became touched with this call.
    bool sized(std::uint32_t index);
    bool served(std::uint32_t index, std::uint64_t offset, std::uint32_t length);
    std::uint64_t bytes() const noexcept { return bytes_; }
    std::uint64_t reads() const noexcept { return reads_; }
    std::uint32_t touched() const noexcept { return touchedCount_; }  // directories count as touched
    bool allTouched() const noexcept { return touchedCount_ == sizes_.size(); }

private:
    std::vector<std::uint64_t> sizes_;
    std::vector<bool> touched_;
    std::uint64_t bytes_ = 0, reads_ = 0;
    std::uint32_t touchedCount_ = 0;
};

}  // namespace remotewm::rdp
