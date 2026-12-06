// Small OS helpers with one name on every platform (ADR 0016). Anything bigger gets its own abstraction.
#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include "remotewm/base/result.h"

namespace remotewm::platform {

// Zeroes memory in a way the optimiser may not remove (explicit_bzero / SecureZeroMemory).
void secureZero(void* p, std::size_t n) noexcept;

std::uint32_t processId() noexcept;

// The process's resident set (Linux /proc/self/statm, Windows working set); 0 when unknown.
std::uint64_t residentSetBytes() noexcept;

// Closes a descriptor (POSIX) or a kernel handle carried as an int (Windows, HandleToLong). Ignores -1.
void closeDescriptor(int fd) noexcept;

// Positional file I/O on a descriptor (POSIX) or a file HANDLE carried as an int (Windows): pread / pwrite. Returns the
// byte count, 0 at end of file, -1 on error (EINTR is retried internally).
long readAt(int fd, void* buf, std::size_t len, std::uint64_t offset) noexcept;
long writeAt(int fd, const void* buf, std::size_t len, std::uint64_t offset) noexcept;

// A path as UTF-8 (SQLite, logs, protocol fields). std::filesystem::path::string() is the ANSI code page on Windows.
std::string pathUtf8(const std::filesystem::path& p);
std::filesystem::path pathFromUtf8(const std::string& utf8);

// The calling user's identity as text: the uid on POSIX, the user SID string on Windows (for names of per-user
// objects and for comparisons; never a secret).
std::string currentUserId();

// Worker self-sandboxing step (ADR 0016): on Windows the calling process drops its token to Low integrity (it can no
// longer write to the user's files, registry or medium-integrity processes; handles it already holds keep working).
// Call after the IPC handshake, before touching network data. Unsupported elsewhere (Linux workers are sandboxed
// differently, AUTH-014). Skipped when REMOTEWM_WORKER_SANDBOX=0 (diagnostics only).
Status lowerProcessIntegrity();

// Restricts `path` (a file or directory this process just created) to the calling user: chmod 0600 / 0700 on POSIX,
// a protected DACL granting only the current user (and nobody else, not even Administrators inheritance) on Windows.
bool restrictToCurrentUser(const std::filesystem::path& path) noexcept;

}  // namespace remotewm::platform
