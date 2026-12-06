// CompanionStore: controller identity + enrolled companions on disk (design §31.2 steps 4-5).
#include <google/protobuf/util/json_util.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <sstream>

#include "companion_state.pb.h"
#include "remotewm/base/platform.h"
#include "remotewm/companion_client/client.h"

namespace remotewm::companion_client {
namespace st = remotewm::companion::state::v1;
namespace fs = std::filesystem;

namespace {

constexpr const char* kKeyFile = "controller_key.pem";
constexpr const char* kCertFile = "controller_cert.pem";
constexpr const char* kNameFile = "controller_name";
constexpr const char* kCompanionsFile = "companions.json";

#ifdef _WIN32
// Windows (ADR 0016): the store directory gets a DACL for the current user only (platform::restrictToCurrentUser);
// files inherit it. Reads refuse reparse points; writes go through a temp file and MoveFileEx.
struct FileLock {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit FileLock(const fs::path& dir) {
        h = ::CreateFileW((dir / "lock").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            ::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &ov);
        }
    }
    ~FileLock() {
        if (h != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            ::UnlockFileEx(h, 0, 1, 0, &ov);
            ::CloseHandle(h);
        }
    }
};

Result<std::string> readPrivate(const fs::path& p) {
    HANDLE h = ::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        return fail(
            err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? ErrorCode::NotFound : ErrorCode::IoError,
            "cannot read " + p.filename().string());
    }
    BY_HANDLE_FILE_INFORMATION info{};
    std::string out;
    bool ok = ::GetFileInformationByHandle(h, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
              info.nFileSizeHigh == 0 && info.nFileSizeLow <= 4 * 1024 * 1024;
    if (ok) {
        out.resize(info.nFileSizeLow);
        DWORD got = 0;
        ok = out.empty() ||
             (::ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size());
    }
    ::CloseHandle(h);
    if (!ok)
        return fail(ErrorCode::IoError, "cannot read " + p.filename().string());
    return out;
}

Status writePrivate(const fs::path& p, std::string_view data) {
    fs::path tmp = p;
    tmp += ".tmp";
    ::DeleteFileW(tmp.c_str());
    HANDLE h = ::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return fail(ErrorCode::IoError, "cannot write " + p.filename().string());
    DWORD wrote = 0;
    bool ok = data.empty() ||
              (::WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &wrote, nullptr) && wrote == data.size());
    ok = ok && ::FlushFileBuffers(h);
    ::CloseHandle(h);
    if (!ok || !::MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileW(tmp.c_str());
        return fail(ErrorCode::IoError, "cannot write " + p.filename().string());
    }
    return {};
}
#else
struct FileLock {
    int fd = -1;
    explicit FileLock(const fs::path& dir) {
        fd = ::open((dir / "lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0)
            ::flock(fd, LOCK_EX);
    }
    ~FileLock() {
        if (fd >= 0) {
            ::flock(fd, LOCK_UN);
            ::close(fd);
        }
    }
};

// Reads a private file. Refuses symlinks and anything readable by group/others: a key that
// other users could have read (or planted) is not trusted.
Result<std::string> readPrivate(const fs::path& p) {
    const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return fail(errno == ENOENT ? ErrorCode::NotFound : ErrorCode::IoError, "cannot read " + p.filename().string());
    struct stat sb{};
    std::string out;
    bool ok = ::fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_size <= 4 * 1024 * 1024;
    const bool loose = ok && (sb.st_mode & 0077) != 0;
    if (ok && !loose) {
        out.resize(static_cast<std::size_t>(sb.st_size));
        std::size_t off = 0;
        while (off < out.size()) {
            const ssize_t n = ::read(fd, out.data() + off, out.size() - off);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            off += static_cast<std::size_t>(n);
        }
        ok = off == out.size();
    }
    ::close(fd);
    if (loose)
        return fail(ErrorCode::PermissionDenied,
                    p.filename().string() + " must not be accessible by group or others (expected mode 0600)");
    if (!ok)
        return fail(ErrorCode::IoError, "cannot read " + p.filename().string());
    return out;
}

Status writePrivate(const fs::path& p, std::string_view data) {
    const fs::path tmp = p.string() + ".tmp";
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return fail(ErrorCode::IoError, "cannot write " + p.filename().string());
    std::size_t off = 0;
    bool ok = ::fchmod(fd, 0600) == 0;
    while (ok && off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            ok = false;
        else
            off += static_cast<std::size_t>(n);
    }
    ok = ok && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok || ::rename(tmp.c_str(), p.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return fail(ErrorCode::IoError, "cannot write " + p.filename().string());
    }
    return {};
}
#endif

Result<st::EnrolledCompanionsFile> loadCompanions(const fs::path& dir) {
    st::EnrolledCompanionsFile file;
    auto text = readPrivate(dir / kCompanionsFile);
    if (!text) {
        if (text.error().code == ErrorCode::NotFound)
            return file;  // nothing enrolled yet
        return std::unexpected(text.error());
    }
    // A corrupt file is an error: pins are never silently forgotten.
    if (!google::protobuf::util::JsonStringToMessage(*text, &file).ok())
        return fail(ErrorCode::Internal, std::string(kCompanionsFile) + " is corrupt");
    return file;
}

Status saveCompanions(const fs::path& dir, const st::EnrolledCompanionsFile& file) {
    google::protobuf::util::JsonPrintOptions opts;
    opts.add_whitespace = true;
    opts.preserve_proto_field_names = true;
    std::string out;
    if (!google::protobuf::util::MessageToJsonString(file, &out, opts).ok())
        return fail(ErrorCode::Internal, "store encoding failed");
    return writePrivate(dir / kCompanionsFile, out);
}

CompanionRecord recordFrom(const st::EnrolledCompanion& m) {
    CompanionRecord r;
    r.companionId = m.companion_id();
    r.name = m.name();
    r.address.host = m.host();
    r.address.port = static_cast<std::uint16_t>(std::min<std::uint32_t>(m.port(), 65535));
    r.fingerprint = m.fingerprint();
    for (const auto& s : m.scopes())
        if (auto scope = scopeFromString(s))
            r.grantedScopes.push_back(*scope);
    r.enrolledAtUnixMs = m.enrolled_at_unix_ms();
    return r;
}

}  // namespace

bool CompanionRecord::has(Scope s) const noexcept {
    return std::ranges::find(grantedScopes, s) != grantedScopes.end();
}

CompanionStore::CompanionStore(fs::path dir) : dir_(std::move(dir)) {}

Status CompanionStore::open(std::string_view controllerName) {
    if (dir_.empty())
        return fail(ErrorCode::InvalidArgument, "store directory is not set");
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (ec)
        return fail(ErrorCode::IoError, "cannot create " + dir_.string());
    if (!platform::restrictToCurrentUser(dir_))
        return fail(ErrorCode::IoError, "cannot restrict " + dir_.string());
    FileLock lock(dir_);
    auto key = readPrivate(dir_ / kKeyFile);
    auto cert = readPrivate(dir_ / kCertFile);
    const bool keyMissing = !key && key.error().code == ErrorCode::NotFound;
    const bool certMissing = !cert && cert.error().code == ErrorCode::NotFound;
    if (keyMissing && certMissing) {
        auto id = generateIdentity(controllerName);
        if (!id)
            return std::unexpected(id.error());
        if (auto s = writePrivate(dir_ / kKeyFile, id->privateKeyPem); !s)
            return s;
        if (auto s = writePrivate(dir_ / kCertFile, id->certificatePem); !s)
            return s;
        if (auto s = writePrivate(dir_ / kNameFile, controllerName); !s)
            return s;
        identity_ = std::move(*id);
    } else {
        // Half an identity, an unreadable or over-permissive key: fail closed. Regenerating
        // would silently orphan every enrolment made with the old key.
        if (!key)
            return std::unexpected(
                keyMissing ? Error{ErrorCode::Internal, "controller key is missing but a certificate exists"}
                           : key.error());
        if (!cert)
            return std::unexpected(
                certMissing ? Error{ErrorCode::Internal, "controller certificate is missing but a key exists"}
                            : cert.error());
        identity_ = Identity{std::move(*cert), std::move(*key)};
    }
    auto fp = certificateFingerprint(identity_.certificatePem);
    if (!fp)
        return fail(ErrorCode::Internal, "stored controller certificate is unreadable");
    fingerprint_ = std::move(*fp);
    auto name = readPrivate(dir_ / kNameFile);
    name_ = name && !name->empty() && name->size() <= 64 ? *name : std::string(controllerName);
    return {};
}

Result<std::vector<CompanionRecord>> CompanionStore::companions() const {
    FileLock lock(dir_);
    auto file = loadCompanions(dir_);
    if (!file)
        return std::unexpected(file.error());
    std::vector<CompanionRecord> out;
    for (const auto& m : file->companions())
        out.push_back(recordFrom(m));
    return out;
}

Result<CompanionRecord> CompanionStore::find(std::string_view key) const {
    auto all = companions();
    if (!all)
        return std::unexpected(all.error());
    for (const auto& r : *all)
        if (r.companionId == key)
            return r;
    std::vector<CompanionRecord> matches;
    for (const auto& r : *all)
        if (r.name == key || r.address.host == key || r.address.host + ":" + std::to_string(r.address.port) == key)
            matches.push_back(r);
    if (matches.size() == 1)
        return matches.front();
    return fail(ErrorCode::NotFound, matches.empty() ? "no enrolled companion matches"
                                                     : "several enrolled companions match; use the companion id");
}

Result<CompanionRecord> CompanionStore::enrolAndStore(std::string_view code, const CompanionAddress& address) {
    if (identity_.privateKeyPem.empty())
        return fail(ErrorCode::InvalidArgument, "store is not open");
    Client client(address, identity_);
    auto enrolled = client.enrol(code, name_);
    if (!enrolled)
        return std::unexpected(enrolled.error());
    if (enrolled->companionId.empty())
        return fail(ErrorCode::ProtocolError, "companion did not identify itself");

    st::EnrolledCompanion rec;
    rec.set_companion_id(enrolled->companionId);
    rec.set_name(enrolled->companionName);
    rec.set_host(address.host);
    rec.set_port(address.port);
    rec.set_fingerprint(enrolled->companionFingerprint);
    for (Scope s : enrolled->grantedScopes)
        rec.add_scopes(toString(s));
    rec.set_enrolled_at_unix_ms(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());

    FileLock lock(dir_);
    auto file = loadCompanions(dir_);
    if (!file)
        return std::unexpected(file.error());
    st::EnrolledCompanionsFile next;
    for (const auto& m : file->companions())
        if (m.companion_id() != rec.companion_id())
            *next.add_companions() = m;
    if (next.companions_size() >= 256)
        return fail(ErrorCode::ResourceExhausted, "too many enrolled companions");
    *next.add_companions() = rec;
    if (auto s = saveCompanions(dir_, next); !s)
        return std::unexpected(s.error());
    CompanionRecord out = recordFrom(rec);
    out.address.timeout = address.timeout;
    return out;
}

Status CompanionStore::remove(std::string_view companionId) {
    FileLock lock(dir_);
    auto file = loadCompanions(dir_);
    if (!file)
        return std::unexpected(file.error());
    st::EnrolledCompanionsFile next;
    for (const auto& m : file->companions())
        if (m.companion_id() != companionId)
            *next.add_companions() = m;
    if (next.companions_size() == file->companions_size())
        return fail(ErrorCode::NotFound, "no enrolled companion has that id");
    return saveCompanions(dir_, next);
}

Result<Client> CompanionStore::clientFor(std::string_view key) const {
    if (identity_.privateKeyPem.empty())
        return fail(ErrorCode::InvalidArgument, "store is not open");
    auto rec = find(key);
    if (!rec)
        return std::unexpected(rec.error());
    return Client(rec->address, identity_, rec->fingerprint);
}

}  // namespace remotewm::companion_client
