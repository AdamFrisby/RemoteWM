// Staging directories on the receiving machine (ADR 0012). POSIX implementation (Linux / macOS); Windows:
// staging_win.cpp.
//
// Layout under a per-user staging root (e.g. ~/.cache/remotewm-host/drops, $XDG_CACHE_HOME/remotewm/drops):
//   <root>/                      0700, owned by the effective user (refused otherwise)
//   <root>/<transfer id>/        0700, 32 lowercase hex digits
//   <root>/<transfer id>/files/  the dropped tree (sanitised names); this is what a drop hands to the target
//   <root>/<transfer id>/.partial/<entry id>   file content while it is being received (sparse, 0600)
//   <root>/<transfer id>/.complete              written when every file is staged and verified
//
// SAFETY. Everything below the root is reached through directory file descriptors with openat()/mkdirat()/
// renameat() and O_NOFOLLOW | O_DIRECTORY per component, never through a path string: a symlink planted
// anywhere inside the staging tree (even after the transfer started) cannot redirect a write outside the
// transfer directory. Path components are validated again here (no "", ".", "..", '/', NUL) whatever the
// caller passes. Files are created with O_EXCL, finalised with fsync + fchmod(0644: execute bits cleared) +
// renameat that refuses to replace an existing name.
#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>

#include "remotewm/base/result.h"
#include "remotewm/transfer/manifest.h"

namespace remotewm::transfer {

// Owning file descriptor.
class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(UniqueFd&& o) noexcept : fd_(o.release()) {}
    UniqueFd& operator=(UniqueFd&& o) noexcept;
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    ~UniqueFd();
    int get() const noexcept { return fd_; }
    int release() noexcept {
        int f = fd_;
        fd_ = -1;
        return f;
    }
    void reset(int fd = -1) noexcept;
    explicit operator bool() const noexcept { return fd_ >= 0; }

private:
    int fd_ = -1;
};

// True for a component that may be used below a staging directory.
bool safeComponent(std::string_view name) noexcept;

// Opens a local source file read-only for a transfer: no symlink / reparse point as the last component, a regular
// file, exactly `expectedSize` bytes. ResourceExhausted when out of descriptors, IoError "source_changed" otherwise.
Result<UniqueFd> openSourceFile(const std::string& path, std::uint64_t expectedSize);

class StagedTransfer;

class StagingRoot {
public:
    // Creates the root (and missing parents) with mode 0700 when absent. Refuses a root that is a symlink, not
    // a directory, not owned by the effective user, or writable by group/others (PermissionDenied).
    static Result<std::shared_ptr<StagingRoot>> open(const std::string& path);

    const std::string& path() const noexcept { return path_; }
    // A fresh transfer directory (AlreadyExists when one with this id is present).
    Result<std::unique_ptr<StagedTransfer>> create(const TransferId& id);
    // An existing transfer directory (NotFound otherwise).
    Result<std::unique_ptr<StagedTransfer>> openExisting(const TransferId& id);
    bool exists(const TransferId& id) const;
    // Removes a transfer directory recursively (never following symlinks). NotFound is not an error.
    Status remove(const TransferId& id);
    // Removes transfer directories whose mtime is older than `maxAge` (ADR default 24 h), except `keep`.
    // Entries that are not transfer directories are left alone. Returns how many were removed.
    std::size_t cleanup(std::chrono::seconds maxAge, const std::set<TransferId>& keep = {});
    int fd() const noexcept { return fd_.get(); }

private:
    StagingRoot(std::string path, UniqueFd fd) : path_(std::move(path)), fd_(std::move(fd)) {}
    std::string path_;
    UniqueFd fd_;
};

class StagedTransfer {
public:
    const TransferId& id() const noexcept { return id_; }
    std::string path() const;       // <root>/<id>
    std::string filesPath() const;  // <root>/<id>/files: absolute path of the dropped tree
    // Absolute path of a local relative path inside files/ (no checks: display / URI building only).
    std::string absolute(std::string_view relative) const;

    // Creates a directory (and missing parents) inside files/, mode 0755.
    Status makeDirectory(std::string_view relative);
    // .partial/<entry>: created (O_EXCL) when `create`, else opened; read-write.
    Result<UniqueFd> openPartial(std::uint32_t entry, bool create);
    Result<UniqueFd> openPartialReadOnly(std::uint32_t entry) const;
    Status removePartial(std::uint32_t entry);
    // fsync + fchmod 0644 + mtime, then moves .partial/<entry> to files/<relative> (refusing to replace).
    Status finalize(std::uint32_t entry, std::string_view relative, std::int64_t mtimeNs);
    // Opens a finalised file read-only (walks with O_NOFOLLOW).
    Result<UniqueFd> openFinal(std::string_view relative) const;
    Status setDirectoryTime(std::string_view relative, std::int64_t mtimeNs);
    Status markComplete();
    bool complete() const;
    int filesFd() const noexcept { return files_.get(); }

private:
    friend class StagingRoot;
    StagedTransfer(std::string rootPath, TransferId id, UniqueFd dir, UniqueFd files, UniqueFd partial)
        : rootPath_(std::move(rootPath)),
          id_(id),
          dir_(std::move(dir)),
          files_(std::move(files)),
          partial_(std::move(partial)) {}
    Result<UniqueFd> openParent(std::string_view relative, std::string& leaf, bool create) const;
    std::string rootPath_;
    TransferId id_;
    UniqueFd dir_, files_, partial_;
};

}  // namespace remotewm::transfer
