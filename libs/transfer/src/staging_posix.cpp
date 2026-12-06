#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

#include "remotewm/transfer/staging.h"

namespace remotewm::transfer {

namespace {
constexpr int kDirFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

Error sysError(const char* what) {
    const int e = errno;
    ErrorCode code = ErrorCode::IoError;
    if (e == EEXIST)
        code = ErrorCode::AlreadyExists;
    else if (e == ENOENT)
        code = ErrorCode::NotFound;
    else if (e == EACCES || e == EPERM || e == ELOOP || e == ENOTDIR)
        code = ErrorCode::PermissionDenied;
    else if (e == ENOSPC || e == EDQUOT)
        code = ErrorCode::ResourceExhausted;
    return Error{code, std::string(what) + ": " + std::strerror(e)};
}

// Removes everything below dirfd (never follows symlinks: unlinkat removes the link itself).
void removeContents(int dirfd, int depth) {
    if (depth > 64)
        return;
    const int dup = ::fcntl(dirfd, F_DUPFD_CLOEXEC, 0);
    if (dup < 0)
        return;
    DIR* d = ::fdopendir(dup);
    if (d)
        ::rewinddir(d);
    if (!d) {
        ::close(dup);
        return;
    }
    std::vector<std::string> names;
    while (dirent* de = ::readdir(d)) {
        const std::string n = de->d_name;
        if (n != "." && n != "..")
            names.push_back(n);
    }
    ::closedir(d);
    for (const auto& n : names) {
        if (::unlinkat(dirfd, n.c_str(), 0) == 0)
            continue;
        if (errno != EISDIR && errno != EPERM)
            continue;
        const int sub = ::openat(dirfd, n.c_str(), kDirFlags);
        if (sub >= 0) {
            removeContents(sub, depth + 1);
            ::close(sub);
        }
        ::unlinkat(dirfd, n.c_str(), AT_REMOVEDIR);
    }
}

timespec toTimespec(std::int64_t ns) {
    timespec t{};
    t.tv_sec = static_cast<time_t>(ns / 1000000000);
    t.tv_nsec = static_cast<long>(ns % 1000000000);
    if (t.tv_nsec < 0) {
        t.tv_nsec += 1000000000;
        --t.tv_sec;
    }
    return t;
}
}  // namespace

UniqueFd& UniqueFd::operator=(UniqueFd&& o) noexcept {
    if (this != &o)
        reset(o.release());
    return *this;
}
UniqueFd::~UniqueFd() {
    reset();
}
void UniqueFd::reset(int fd) noexcept {
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = fd;
}

bool safeComponent(std::string_view n) noexcept {
    return !n.empty() && n != "." && n != ".." && n.find('/') == std::string_view::npos &&
           n.find('\0') == std::string_view::npos;
}

Result<UniqueFd> openSourceFile(const std::string& path, std::uint64_t expectedSize) {
    UniqueFd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK));
    if (!fd)
        return fail(errno == EMFILE || errno == ENFILE ? ErrorCode::ResourceExhausted : ErrorCode::IoError,
                    "source_changed");
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || static_cast<std::uint64_t>(st.st_size) != expectedSize)
        return fail(ErrorCode::IoError, "source_changed");
    const int fl = ::fcntl(fd.get(), F_GETFL);
    if (fl >= 0)
        ::fcntl(fd.get(), F_SETFL, fl & ~O_NONBLOCK);
    return fd;
}

// ---- StagingRoot ----------------------------------------------------------------------------------------------
Result<std::shared_ptr<StagingRoot>> StagingRoot::open(const std::string& path) {
    if (path.empty() || path[0] != '/')
        return fail(ErrorCode::InvalidArgument, "staging root must be an absolute path");
    // mkdir -p with 0700 for what is missing.
    for (std::size_t pos = 1;; ++pos) {
        pos = path.find('/', pos);
        const std::string prefix = path.substr(0, pos);
        if (::mkdir(prefix.c_str(), 0700) != 0 && errno != EEXIST)
            return std::unexpected(sysError("cannot create the staging root"));
        if (pos == std::string::npos)
            break;
    }
    UniqueFd fd(::open(path.c_str(), kDirFlags));
    if (!fd)
        return std::unexpected(sysError("cannot open the staging root"));
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0)
        return std::unexpected(sysError("cannot stat the staging root"));
    if (st.st_uid != ::geteuid())
        return fail(ErrorCode::PermissionDenied, "staging root is owned by another user");
    if ((st.st_mode & 0077) != 0 && ::fchmod(fd.get(), 0700) != 0)
        return fail(ErrorCode::PermissionDenied, "staging root is accessible to other users");
    return std::shared_ptr<StagingRoot>(new StagingRoot(path, std::move(fd)));
}

Result<std::unique_ptr<StagedTransfer>> StagingRoot::create(const TransferId& id) {
    const std::string name = id.str();
    if (::mkdirat(fd_.get(), name.c_str(), 0700) != 0)
        return std::unexpected(sysError("cannot create the transfer directory"));
    UniqueFd dir(::openat(fd_.get(), name.c_str(), kDirFlags));
    if (!dir)
        return std::unexpected(sysError("cannot open the transfer directory"));
    if (::mkdirat(dir.get(), "files", 0755) != 0 || ::mkdirat(dir.get(), ".partial", 0700) != 0)
        return std::unexpected(sysError("cannot create the transfer layout"));
    UniqueFd files(::openat(dir.get(), "files", kDirFlags)), partial(::openat(dir.get(), ".partial", kDirFlags));
    if (!files || !partial)
        return std::unexpected(sysError("cannot open the transfer layout"));
    return std::unique_ptr<StagedTransfer>(
        new StagedTransfer(path_, id, std::move(dir), std::move(files), std::move(partial)));
}

Result<std::unique_ptr<StagedTransfer>> StagingRoot::openExisting(const TransferId& id) {
    const std::string name = id.str();
    UniqueFd dir(::openat(fd_.get(), name.c_str(), kDirFlags));
    if (!dir)
        return std::unexpected(sysError("cannot open the transfer directory"));
    UniqueFd files(::openat(dir.get(), "files", kDirFlags)), partial(::openat(dir.get(), ".partial", kDirFlags));
    if (!files)
        return std::unexpected(sysError("cannot open the transfer layout"));
    return std::unique_ptr<StagedTransfer>(
        new StagedTransfer(path_, id, std::move(dir), std::move(files), std::move(partial)));
}

bool StagingRoot::exists(const TransferId& id) const {
    struct stat st{};
    return ::fstatat(fd_.get(), id.str().c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
}

Status StagingRoot::remove(const TransferId& id) {
    const std::string name = id.str();
    UniqueFd dir(::openat(fd_.get(), name.c_str(), kDirFlags));
    if (!dir) {
        if (errno == ENOENT)
            return {};
        if (::unlinkat(fd_.get(), name.c_str(), 0) == 0)
            return {};  // not a directory (planted symlink): remove the link
        return std::unexpected(sysError("cannot open the transfer directory"));
    }
    removeContents(dir.get(), 0);
    if (::unlinkat(fd_.get(), name.c_str(), AT_REMOVEDIR) != 0 && errno != ENOENT)
        return std::unexpected(sysError("cannot remove the transfer directory"));
    return {};
}

std::size_t StagingRoot::cleanup(std::chrono::seconds maxAge, const std::set<TransferId>& keep) {
    const int dup = ::fcntl(fd_.get(), F_DUPFD_CLOEXEC, 0);
    if (dup < 0)
        return 0;
    DIR* d = ::fdopendir(dup);
    if (d)
        ::rewinddir(d);
    if (!d) {
        ::close(dup);
        return 0;
    }
    std::vector<TransferId> old;
    const std::time_t now = std::time(nullptr);
    while (dirent* de = ::readdir(d)) {
        auto id = TransferId::parse(de->d_name);
        if (!id || keep.contains(*id))
            continue;
        struct stat st{};
        if (::fstatat(fd_.get(), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;
        if (now - st.st_mtime >= maxAge.count())
            old.push_back(*id);
    }
    ::closedir(d);
    std::size_t removed = 0;
    for (const auto& id : old)
        if (remove(id))
            ++removed;
    return removed;
}

// ---- StagedTransfer -------------------------------------------------------------------------------------------
std::string StagedTransfer::path() const {
    return rootPath_ + "/" + id_.str();
}
std::string StagedTransfer::filesPath() const {
    return path() + "/files";
}
std::string StagedTransfer::absolute(std::string_view rel) const {
    return filesPath() + "/" + std::string(rel);
}

Result<UniqueFd> StagedTransfer::openParent(std::string_view rel, std::string& leaf, bool create) const {
    UniqueFd cur(::fcntl(files_.get(), F_DUPFD_CLOEXEC, 0));
    if (!cur)
        return std::unexpected(sysError("dup"));
    std::size_t start = 0;
    for (;;) {
        const std::size_t slash = rel.find('/', start);
        const std::string comp(
            rel.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start));
        if (!safeComponent(comp))
            return fail(ErrorCode::PermissionDenied, "unsafe path component");
        if (slash == std::string_view::npos) {
            leaf = comp;
            return cur;
        }
        int next = ::openat(cur.get(), comp.c_str(), kDirFlags);
        if (next < 0 && errno == ENOENT && create) {
            if (::mkdirat(cur.get(), comp.c_str(), 0755) != 0 && errno != EEXIST)
                return std::unexpected(sysError("mkdir"));
            next = ::openat(cur.get(), comp.c_str(), kDirFlags);
        }
        if (next < 0)
            return std::unexpected(sysError("cannot open a staging directory"));
        cur.reset(next);
        start = slash + 1;
    }
}

Status StagedTransfer::makeDirectory(std::string_view rel) {
    std::string leaf;
    auto parent = openParent(rel, leaf, true);
    if (!parent)
        return std::unexpected(parent.error());
    if (::mkdirat(parent->get(), leaf.c_str(), 0755) != 0 && errno != EEXIST)
        return std::unexpected(sysError("mkdir"));
    UniqueFd check(::openat(parent->get(), leaf.c_str(), kDirFlags));  // must be a real directory, not a link
    if (!check)
        return std::unexpected(sysError("staging directory is not a directory"));
    return {};
}

Result<UniqueFd> StagedTransfer::openPartial(std::uint32_t entry, bool create) {
    const std::string name = std::to_string(entry);
    const int flags = O_RDWR | O_NOFOLLOW | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0);
    UniqueFd fd(::openat(partial_.get(), name.c_str(), flags, 0600));
    if (!fd)
        return std::unexpected(sysError("cannot open a partial file"));
    return fd;
}

Result<UniqueFd> StagedTransfer::openPartialReadOnly(std::uint32_t entry) const {
    const std::string name = std::to_string(entry);
    UniqueFd fd(::openat(partial_.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd)
        return std::unexpected(sysError("cannot open a partial file"));
    return fd;
}

Status StagedTransfer::removePartial(std::uint32_t entry) {
    if (::unlinkat(partial_.get(), std::to_string(entry).c_str(), 0) != 0 && errno != ENOENT)
        return std::unexpected(sysError("unlink"));
    return {};
}

Status StagedTransfer::finalize(std::uint32_t entry, std::string_view rel, std::int64_t mtimeNs) {
    std::string leaf;
    auto parent = openParent(rel, leaf, true);
    if (!parent)
        return std::unexpected(parent.error());
    const std::string name = std::to_string(entry);
    UniqueFd fd(::openat(partial_.get(), name.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC));
    if (!fd)
        return std::unexpected(sysError("cannot open a partial file"));
    if (::fsync(fd.get()) != 0)
        return std::unexpected(sysError("fsync"));
    if (::fchmod(fd.get(), 0644) != 0)
        return std::unexpected(sysError("fchmod"));  // never executable
    if (mtimeNs != 0) {
        const timespec times[2] = {{0, UTIME_OMIT}, toTimespec(mtimeNs)};
        ::futimens(fd.get(), times);
    }
    // Refuse to replace: link + unlink is the portable "rename without replace" (renameat2 is Linux-only).
    if (::linkat(partial_.get(), name.c_str(), parent->get(), leaf.c_str(), 0) != 0)
        return std::unexpected(sysError("cannot place a staged file"));
    ::unlinkat(partial_.get(), name.c_str(), 0);
    ::fsync(parent->get());
    return {};
}

Result<UniqueFd> StagedTransfer::openFinal(std::string_view rel) const {
    std::string leaf;
    auto parent = openParent(rel, leaf, false);
    if (!parent)
        return std::unexpected(parent.error());
    UniqueFd fd(::openat(parent->get(), leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd)
        return std::unexpected(sysError("cannot open a staged file"));
    return fd;
}

Status StagedTransfer::setDirectoryTime(std::string_view rel, std::int64_t mtimeNs) {
    if (mtimeNs == 0)
        return {};
    std::string leaf;
    auto parent = openParent(rel, leaf, false);
    if (!parent)
        return std::unexpected(parent.error());
    UniqueFd dir(::openat(parent->get(), leaf.c_str(), kDirFlags));
    if (!dir)
        return std::unexpected(sysError("cannot open a staged directory"));
    const timespec times[2] = {{0, UTIME_OMIT}, toTimespec(mtimeNs)};
    ::futimens(dir.get(), times);
    return {};
}

Status StagedTransfer::markComplete() {
    UniqueFd fd(::openat(dir_.get(), ".complete", O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd)
        return std::unexpected(sysError("cannot mark the transfer complete"));
    ::fsync(fd.get());
    return {};
}

bool StagedTransfer::complete() const {
    struct stat st{};
    return ::fstatat(dir_.get(), ".complete", &st, AT_SYMLINK_NOFOLLOW) == 0;
}

}  // namespace remotewm::transfer
