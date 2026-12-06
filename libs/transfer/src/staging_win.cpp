// Staging directories on Windows (ADR 0012 / ADR 0016). Same layout and contract as staging_posix.cpp; Windows has no
// openat(), so every step re-validates by path: each component is opened with FILE_FLAG_OPEN_REPARSE_POINT and refused
// when it is a reparse point (symlink / junction / mount point) or not of the expected kind, and components are checked
// with safeComponent() (which also refuses '\\', ':' and other Windows separators here). The root is restricted to the
// current user (platform::restrictToCurrentUser). Files are created with CREATE_NEW, flushed and moved into place with
// MoveFileEx without MOVEFILE_REPLACE_EXISTING (refuses to replace).
#include <windows.h>

#include <cstring>
#include <ctime>
#include <filesystem>
#include <vector>

#include "remotewm/base/platform.h"
#include "remotewm/transfer/staging.h"

namespace remotewm::transfer {

namespace {
namespace fs = std::filesystem;

std::wstring W(const std::string& utf8) {
    return platform::pathFromUtf8(utf8).wstring();
}

Error winError(const char* what, DWORD e = ::GetLastError()) {
    ErrorCode code = ErrorCode::IoError;
    if (e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS)
        code = ErrorCode::AlreadyExists;
    else if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
        code = ErrorCode::NotFound;
    else if (e == ERROR_ACCESS_DENIED || e == ERROR_CANT_ACCESS_FILE)
        code = ErrorCode::PermissionDenied;
    else if (e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL)
        code = ErrorCode::ResourceExhausted;
    return Error{code, std::string(what) + ": Windows error " + std::to_string(e)};
}

// Opens `path` without following a final reparse point. kind: 'd' directory, 'f' regular file, 0 either.
HANDLE openNoFollow(const std::string& path, DWORD access, DWORD disposition, char kind, DWORD* errOut = nullptr) {
    const DWORD flags =
        FILE_FLAG_OPEN_REPARSE_POINT | (kind == 'd' ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL);
    HANDLE h = ::CreateFileW(W(path).c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             disposition, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (errOut)
            *errOut = ::GetLastError();
        return INVALID_HANDLE_VALUE;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileInformationByHandle(h, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                    (kind != 'd' || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) &&
                    (kind != 'f' || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY));
    if (!ok) {
        ::CloseHandle(h);
        if (errOut)
            *errOut = ERROR_CANT_ACCESS_FILE;
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

int asFd(HANDLE h) {
    return h == INVALID_HANDLE_VALUE ? -1 : HandleToLong(h);
}

// A directory that is really a directory (not a reparse point) at `path`.
bool isRealDirectory(const std::string& path) {
    HANDLE h = openNoFollow(path, FILE_READ_ATTRIBUTES, OPEN_EXISTING, 'd');
    if (h == INVALID_HANDLE_VALUE)
        return false;
    ::CloseHandle(h);
    return true;
}

bool makeDir(const std::string& path) {
    return ::CreateDirectoryW(W(path).c_str(), nullptr) || ::GetLastError() == ERROR_ALREADY_EXISTS;
}

// Removes `path` recursively without following reparse points (a reparse point is removed as itself).
void removeTree(const std::string& path, int depth) {
    if (depth > 64)
        return;
    const DWORD attrs = ::GetFileAttributesW(W(path).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return;
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        if (attrs & FILE_ATTRIBUTE_DIRECTORY)
            ::RemoveDirectoryW(W(path).c_str());
        else
            ::DeleteFileW(W(path).c_str());
        return;
    }
    std::vector<std::string> names;
    WIN32_FIND_DATAW fd{};
    HANDLE f = ::FindFirstFileW((W(path) + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring n = fd.cFileName;
            if (n != L"." && n != L"..")
                names.push_back(platform::pathUtf8(fs::path(n)));
        } while (::FindNextFileW(f, &fd));
        ::FindClose(f);
    }
    for (const auto& n : names)
        removeTree(path + "/" + n, depth + 1);
    ::RemoveDirectoryW(W(path).c_str());
}

FILETIME toFileTime(std::int64_t unixNs) {
    // 100 ns intervals since 1601-01-01.
    const std::int64_t ticks = unixNs / 100 + 116444736000000000LL;
    FILETIME ft;
    ft.dwLowDateTime = static_cast<DWORD>(static_cast<std::uint64_t>(ticks) & 0xffffffffu);
    ft.dwHighDateTime = static_cast<DWORD>(static_cast<std::uint64_t>(ticks) >> 32);
    return ft;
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
        ::CloseHandle(LongToHandle(fd_));
    fd_ = fd;
}

bool safeComponent(std::string_view n) noexcept {
    if (n.empty() || n == "." || n == ".." || n.find_first_of(std::string_view("/\\:\0", 4)) != std::string_view::npos)
        return false;
    return n.back() != ' ' && n.back() != '.';  // Windows silently strips these: two names would collide
}

Result<UniqueFd> openSourceFile(const std::string& path, std::uint64_t expectedSize) {
    DWORD err = 0;
    HANDLE h = openNoFollow(path, GENERIC_READ, OPEN_EXISTING, 'f', &err);
    if (h == INVALID_HANDLE_VALUE)
        return fail(err == ERROR_TOO_MANY_OPEN_FILES ? ErrorCode::ResourceExhausted : ErrorCode::IoError,
                    "source_changed");
    UniqueFd fd(asFd(h));
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(h, &size) || static_cast<std::uint64_t>(size.QuadPart) != expectedSize)
        return fail(ErrorCode::IoError, "source_changed");
    return fd;
}

// ---- StagingRoot ----------------------------------------------------------------------------------------------
Result<std::shared_ptr<StagingRoot>> StagingRoot::open(const std::string& path) {
    const fs::path native = platform::pathFromUtf8(path);
    if (path.empty() || !native.is_absolute())
        return fail(ErrorCode::InvalidArgument, "staging root must be an absolute path");
    std::error_code ec;
    fs::create_directories(native, ec);
    if (ec)
        return fail(ErrorCode::IoError, "cannot create the staging root");
    DWORD err = 0;
    HANDLE h = openNoFollow(path, FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC, OPEN_EXISTING, 'd', &err);
    if (h == INVALID_HANDLE_VALUE)
        return std::unexpected(winError("cannot open the staging root", err));
    UniqueFd fd(asFd(h));
    if (!platform::restrictToCurrentUser(native))
        return fail(ErrorCode::PermissionDenied, "staging root cannot be restricted to the current user");
    std::string normal = path;
    for (char& c : normal)
        if (c == '\\')
            c = '/';
    while (normal.size() > 3 && normal.back() == '/')
        normal.pop_back();
    return std::shared_ptr<StagingRoot>(new StagingRoot(normal, std::move(fd)));
}

Result<std::unique_ptr<StagedTransfer>> StagingRoot::create(const TransferId& id) {
    const std::string dirPath = path_ + "/" + id.str();
    if (!::CreateDirectoryW(W(dirPath).c_str(), nullptr))
        return std::unexpected(winError("cannot create the transfer directory"));
    if (!::CreateDirectoryW(W(dirPath + "/files").c_str(), nullptr) ||
        !::CreateDirectoryW(W(dirPath + "/.partial").c_str(), nullptr))
        return std::unexpected(winError("cannot create the transfer layout"));
    return openExisting(id);
}

Result<std::unique_ptr<StagedTransfer>> StagingRoot::openExisting(const TransferId& id) {
    const std::string dirPath = path_ + "/" + id.str();
    DWORD err = 0;
    UniqueFd dir(asFd(openNoFollow(dirPath, FILE_READ_ATTRIBUTES, OPEN_EXISTING, 'd', &err)));
    if (!dir)
        return std::unexpected(winError("cannot open the transfer directory", err));
    UniqueFd files(asFd(openNoFollow(dirPath + "/files", FILE_READ_ATTRIBUTES, OPEN_EXISTING, 'd', &err)));
    if (!files)
        return std::unexpected(winError("cannot open the transfer layout", err));
    UniqueFd partial(asFd(openNoFollow(dirPath + "/.partial", FILE_READ_ATTRIBUTES, OPEN_EXISTING, 'd')));
    return std::unique_ptr<StagedTransfer>(
        new StagedTransfer(path_, id, std::move(dir), std::move(files), std::move(partial)));
}

bool StagingRoot::exists(const TransferId& id) const {
    return ::GetFileAttributesW(W(path_ + "/" + id.str()).c_str()) != INVALID_FILE_ATTRIBUTES;
}

Status StagingRoot::remove(const TransferId& id) {
    const std::string p = path_ + "/" + id.str();
    if (::GetFileAttributesW(W(p).c_str()) == INVALID_FILE_ATTRIBUTES)
        return {};
    removeTree(p, 0);
    if (::GetFileAttributesW(W(p).c_str()) != INVALID_FILE_ATTRIBUTES)
        return fail(ErrorCode::IoError, "cannot remove the transfer directory");
    return {};
}

std::size_t StagingRoot::cleanup(std::chrono::seconds maxAge, const std::set<TransferId>& keep) {
    std::vector<TransferId> old;
    WIN32_FIND_DATAW fd{};
    HANDLE f = ::FindFirstFileW((W(path_) + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    FILETIME nowFt;
    ::GetSystemTimeAsFileTime(&nowFt);
    const std::uint64_t now = (std::uint64_t{nowFt.dwHighDateTime} << 32) | nowFt.dwLowDateTime;
    do {
        auto id = TransferId::parse(platform::pathUtf8(fs::path(std::wstring(fd.cFileName))));
        if (!id || keep.contains(*id))
            continue;
        const std::uint64_t mtime =
            (std::uint64_t{fd.ftLastWriteTime.dwHighDateTime} << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (now > mtime && (now - mtime) / 10000000ull >= static_cast<std::uint64_t>(maxAge.count()))
            old.push_back(*id);
    } while (::FindNextFileW(f, &fd));
    ::FindClose(f);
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

// Windows has no directory-relative opens: `leaf` gets the last component and the returned descriptor is the
// parent directory (validated, held open). The parent's path is rebuilt by the callers from filesPath().
Result<UniqueFd> StagedTransfer::openParent(std::string_view rel, std::string& leaf, bool create) const {
    std::string cur = filesPath();
    UniqueFd held(asFd(openNoFollow(cur, FILE_READ_ATTRIBUTES, OPEN_EXISTING, 'd')));
    if (!held)
        return std::unexpected(winError("cannot open a staging directory"));
    std::size_t start = 0;
    for (;;) {
        const std::size_t slash = rel.find('/', start);
        const std::string comp(
            rel.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start));
        if (!safeComponent(comp))
            return fail(ErrorCode::PermissionDenied, "unsafe path component");
        if (slash == std::string_view::npos) {
            leaf = comp;
            return held;
        }
        cur += "/" + comp;
        if (create)
            makeDir(cur);
        DWORD err = 0;
        UniqueFd next(asFd(openNoFollow(cur, FILE_READ_ATTRIBUTES, OPEN_EXISTING, 'd', &err)));
        if (!next)
            return std::unexpected(winError("cannot open a staging directory", err));
        held = std::move(next);
        start = slash + 1;
    }
}

Status StagedTransfer::makeDirectory(std::string_view rel) {
    std::string leaf;
    auto parent = openParent(rel, leaf, true);
    if (!parent)
        return std::unexpected(parent.error());
    const std::string p = absolute(rel);
    if (!makeDir(p))
        return std::unexpected(winError("mkdir"));
    if (!isRealDirectory(p))
        return fail(ErrorCode::PermissionDenied, "staging directory is not a directory");
    return {};
}

Result<UniqueFd> StagedTransfer::openPartial(std::uint32_t entry, bool create) {
    DWORD err = 0;
    UniqueFd fd(asFd(openNoFollow(path() + "/.partial/" + std::to_string(entry), GENERIC_READ | GENERIC_WRITE,
                                  create ? CREATE_NEW : OPEN_EXISTING, 'f', &err)));
    if (!fd)
        return std::unexpected(winError("cannot open a partial file", err));
    return fd;
}

Result<UniqueFd> StagedTransfer::openPartialReadOnly(std::uint32_t entry) const {
    DWORD err = 0;
    UniqueFd fd(
        asFd(openNoFollow(path() + "/.partial/" + std::to_string(entry), GENERIC_READ, OPEN_EXISTING, 'f', &err)));
    if (!fd)
        return std::unexpected(winError("cannot open a partial file", err));
    return fd;
}

Status StagedTransfer::removePartial(std::uint32_t entry) {
    if (!::DeleteFileW(W(path() + "/.partial/" + std::to_string(entry)).c_str()) &&
        ::GetLastError() != ERROR_FILE_NOT_FOUND)
        return std::unexpected(winError("unlink"));
    return {};
}

Status StagedTransfer::finalize(std::uint32_t entry, std::string_view rel, std::int64_t mtimeNs) {
    std::string leaf;
    auto parent = openParent(rel, leaf, true);
    if (!parent)
        return std::unexpected(parent.error());
    const std::string partialPath = path() + "/.partial/" + std::to_string(entry);
    {
        DWORD err = 0;
        HANDLE h = openNoFollow(partialPath, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 'f', &err);
        if (h == INVALID_HANDLE_VALUE)
            return std::unexpected(winError("cannot open a partial file", err));
        const bool flushed = ::FlushFileBuffers(h);
        if (flushed && mtimeNs != 0) {
            const FILETIME ft = toFileTime(mtimeNs);
            ::SetFileTime(h, nullptr, nullptr, &ft);
        }
        ::CloseHandle(h);
        if (!flushed)
            return std::unexpected(winError("fsync"));
    }
    if (!::MoveFileExW(W(partialPath).c_str(), W(absolute(rel)).c_str(), MOVEFILE_WRITE_THROUGH))
        return std::unexpected(winError("cannot place a staged file"));  // refuses to replace an existing name
    return {};
}

Result<UniqueFd> StagedTransfer::openFinal(std::string_view rel) const {
    std::string leaf;
    auto parent = openParent(rel, leaf, false);
    if (!parent)
        return std::unexpected(parent.error());
    DWORD err = 0;
    UniqueFd fd(asFd(openNoFollow(absolute(rel), GENERIC_READ, OPEN_EXISTING, 'f', &err)));
    if (!fd)
        return std::unexpected(winError("cannot open a staged file", err));
    return fd;
}

Status StagedTransfer::setDirectoryTime(std::string_view rel, std::int64_t mtimeNs) {
    if (mtimeNs == 0)
        return {};
    std::string leaf;
    auto parent = openParent(rel, leaf, false);
    if (!parent)
        return std::unexpected(parent.error());
    DWORD err = 0;
    HANDLE h = openNoFollow(absolute(rel), FILE_WRITE_ATTRIBUTES, OPEN_EXISTING, 'd', &err);
    if (h == INVALID_HANDLE_VALUE)
        return std::unexpected(winError("cannot open a staged directory", err));
    const FILETIME ft = toFileTime(mtimeNs);
    ::SetFileTime(h, nullptr, nullptr, &ft);
    ::CloseHandle(h);
    return {};
}

Status StagedTransfer::markComplete() {
    DWORD err = 0;
    HANDLE h = openNoFollow(path() + "/.complete", GENERIC_WRITE, OPEN_ALWAYS, 'f', &err);
    if (h == INVALID_HANDLE_VALUE)
        return std::unexpected(winError("cannot mark the transfer complete", err));
    ::FlushFileBuffers(h);
    ::CloseHandle(h);
    return {};
}

bool StagedTransfer::complete() const {
    return ::GetFileAttributesW(W(path() + "/.complete").c_str()) != INVALID_FILE_ATTRIBUTES;
}

}  // namespace remotewm::transfer
