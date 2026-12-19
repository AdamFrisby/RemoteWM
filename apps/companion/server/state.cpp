#include <algorithm>
#include <fstream>
#include <optional>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <google/protobuf/util/json_util.h>

#ifdef interface
#undef interface  // <windows.h> (objbase.h) defines it; companion_state.proto has a field of that name
#endif
#include "companion_state.pb.h"
#include "remotewm/base/ids.h"
#include "state.h"

namespace remotewm::companion {
namespace st = remotewm::companion::state::v1;
namespace fs = std::filesystem;

namespace {

// Cross-process lock of the state directory (state is re-read per request, so `enrol-code` / `revoke` in
// another process take effect on the running server immediately).
#ifdef _WIN32
// Windows: the files live in the user's profile (%LOCALAPPDATA%), whose ACL already restricts them to the user,
// SYSTEM and administrators; POSIX modes do not apply.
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

std::string readAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

Status writeAtomic(const fs::path& p, const std::string& data) {
    const fs::path tmp = p.wstring() + L".tmp";
    HANDLE h = ::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return fail(ErrorCode::IoError, "cannot write " + p.filename().string());
    DWORD written = 0;
    bool ok = ::WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
              written == data.size() && ::FlushFileBuffers(h);
    ::CloseHandle(h);
    if (!ok || !::MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return fail(ErrorCode::IoError, "cannot write " + p.filename().string());
    return {};
}
#else
struct FileLock {
    int fd = -1;
    explicit FileLock(const fs::path& dir) {
        fd = ::open((dir / "lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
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

std::string readAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

Status writeAtomic(const fs::path& p, const std::string& data) {
    const fs::path tmp = p.string() + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return fail(ErrorCode::IoError, "cannot write " + p.filename().string());
    bool ok = ::write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()) && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok || ::rename(tmp.c_str(), p.c_str()) != 0)
        return fail(ErrorCode::IoError, "cannot write " + p.filename().string());
    return {};
}
#endif

// A missing file is an empty document. A corrupt file is an error (fail closed: never
// silently forget pins or resurrect consumed codes).
template <typename Msg>
Result<Msg> loadJson(const fs::path& p) {
    Msg m;
    if (!fs::exists(p))
        return m;
    const std::string text = readAll(p);
    if (text.size() > 4 * 1024 * 1024)
        return fail(ErrorCode::ResourceExhausted, p.filename().string() + " is too large");
    if (!google::protobuf::util::JsonStringToMessage(text, &m).ok())
        return fail(ErrorCode::Internal, p.filename().string() + " is corrupt");
    return m;
}

template <typename Msg>
Status saveJson(const fs::path& p, const Msg& m) {
    google::protobuf::util::JsonPrintOptions opts;
    opts.add_whitespace = true;
    opts.preserve_proto_field_names = true;
    std::string out;
    if (!google::protobuf::util::MessageToJsonString(m, &out, opts).ok())
        return fail(ErrorCode::Internal, "state encoding failed");
    return writeAtomic(p, out);
}

Controller controllerFrom(const st::ControllerRecord& r) {
    Controller c;
    c.fingerprint = r.fingerprint();
    c.name = r.name();
    c.enrolledAtUnixMs = r.enrolled_at_unix_ms();
    for (const auto& s : r.scopes())
        if (int v = scopeFromName(s))
            c.scopes.push_back(v);
    return c;
}

}  // namespace

bool Controller::has(int scope) const {
    return std::ranges::find(scopes, scope) != scopes.end();
}

StateStore::StateStore(fs::path dir, ScopePredicate implemented)
    : dir_(std::move(dir)), implemented_(implemented ? implemented : scopeImplemented) {}

Status StateStore::init(const std::string& companionName) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (ec)
        return fail(ErrorCode::IoError, "cannot create state directory " + dir_.string());
#ifndef _WIN32
    ::chmod(dir_.c_str(), 0700);
#endif
    FileLock lock(dir_);
    if (!fs::exists(dir_ / "cert.pem") || !fs::exists(dir_ / "key.pem")) {
        auto id = tls::generateIdentity(companionName);
        if (!id)
            return std::unexpected(id.error());
        if (auto s = writeAtomic(dir_ / "key.pem", id->privateKeyPem); !s)
            return s;
        if (auto s = writeAtomic(dir_ / "cert.pem", id->certificatePem); !s)
            return s;
    }
    identity_ = tls::Identity{readAll(dir_ / "cert.pem"), readAll(dir_ / "key.pem")};
    auto fp = tls::fingerprintOfPem(identity_.certificatePem);
    if (!fp)
        return fail(ErrorCode::Internal, "stored companion certificate is unreadable");
    fingerprint_ = *fp;
    companionId_ = readAll(dir_ / "companion_id");
    if (!Uuid::parse(companionId_)) {
        companionId_ = Uuid::generate().toString();
        if (auto s = writeAtomic(dir_ / "companion_id", companionId_); !s)
            return s;
    }
    return {};
}

Result<std::vector<Controller>> StateStore::controllers() const {
    FileLock lock(dir_);
    auto file = loadJson<st::ControllersFile>(dir_ / "controllers.json");
    if (!file)
        return std::unexpected(file.error());
    std::vector<Controller> out;
    for (const auto& r : file->controllers())
        out.push_back(controllerFrom(r));
    return out;
}

Result<Controller> StateStore::findController(const std::string& fingerprint) const {
    auto all = controllers();
    if (!all)
        return std::unexpected(all.error());
    for (auto& c : *all)
        if (c.fingerprint.size() == 64 && c.fingerprint == fingerprint)
            return c;
    return fail(ErrorCode::NotFound, "controller not enrolled");
}

Status StateStore::revokeController(const std::string& prefix) {
    if (prefix.size() < 8)
        return fail(ErrorCode::InvalidArgument, "fingerprint prefix must be at least 8 hex chars");
    FileLock lock(dir_);
    auto file = loadJson<st::ControllersFile>(dir_ / "controllers.json");
    if (!file)
        return std::unexpected(file.error());
    st::ControllersFile kept;
    for (const auto& r : file->controllers())
        if (!r.fingerprint().starts_with(prefix))
            *kept.add_controllers() = r;
    if (kept.controllers_size() == file->controllers_size())
        return fail(ErrorCode::NotFound, "no enrolled controller matches");
    return saveJson(dir_ / "controllers.json", kept);
}

Result<std::string> StateStore::createEnrolmentCode(const std::vector<int>& scopes, std::chrono::seconds ttl,
                                                    std::int64_t nowMs) {
    if (scopes.empty())
        return fail(ErrorCode::InvalidArgument, "at least one scope is required");
    for (int s : scopes)
        if (!implemented_(s))
            return fail(ErrorCode::Unsupported,
                        std::string("scope is not implemented by this companion: ") + scopeName(s));
    if (ttl.count() < 30 || ttl.count() > 3600)
        return fail(ErrorCode::InvalidArgument, "ttl must be 30..3600 seconds");
    std::uint8_t raw[16];
    if (auto s = tls::randomBytes(raw); !s)
        return std::unexpected(s.error());
    const std::string hex = tls::toHex(raw);
    std::string code;
    for (std::size_t i = 0; i < hex.size(); i += 4) {
        if (i)
            code.push_back('-');
        code.append(hex, i, 4);
    }
    const auto key = tls::enrolKeyFromCode(code);
    FileLock lock(dir_);
    auto file = loadJson<st::PendingFile>(dir_ / "pending_enrolments.json");
    if (!file)
        return std::unexpected(file.error());
    st::PendingFile pending;
    for (const auto& p : file->pending())
        if (p.expires_at_unix_ms() > nowMs)
            *pending.add_pending() = p;
    if (pending.pending_size() >= 8)
        return fail(ErrorCode::ResourceExhausted, "too many pending enrolment codes");
    auto* p = pending.add_pending();
    p->set_key(tls::toHex(key));
    p->set_expires_at_unix_ms(nowMs + ttl.count() * 1000);
    for (int s : scopes)
        p->add_scopes(scopeName(s));
    if (auto s = saveJson(dir_ / "pending_enrolments.json", pending); !s)
        return std::unexpected(s.error());
    return code;
}

Result<Controller> StateStore::completeEnrolment(const tls::Bytes32& exporter, std::string_view clientProof,
                                                 const std::string& controllerFingerprint,
                                                 const std::string& controllerName, std::int64_t nowMs,
                                                 std::string_view peerAddress, tls::Bytes32& serverProofOut) {
    constexpr std::int64_t failureWindowMs = 30'000;
    constexpr std::size_t maxTrackedPeers = 1024;
    constexpr unsigned maxFailures = 5;
    const std::lock_guard enrolLock(enrolMutex_);
    std::erase_if(enrolFailures_, [nowMs](const auto& entry) { return entry.second.expiresAtMs <= nowMs; });
    const std::string peer(peerAddress);
    auto failures = enrolFailures_.find(peer);
    if (failures != enrolFailures_.end() && failures->second.count >= maxFailures)
        return fail(ErrorCode::ResourceExhausted, "too many failed enrolment attempts from this peer");
    FileLock lock(dir_);
    auto file = loadJson<st::PendingFile>(dir_ / "pending_enrolments.json");
    if (!file)
        return std::unexpected(file.error());
    st::PendingFile remaining;
    std::optional<st::ControllerRecord> enrolled;
    for (const auto& p : file->pending()) {
        if (p.expires_at_unix_ms() <= nowMs)
            continue;  // expired: drop
        auto keyBytes = tls::fromHex(p.key());
        tls::Bytes32 key{};
        bool match = false;
        if (!enrolled && keyBytes && keyBytes->size() == key.size()) {
            std::copy(keyBytes->begin(), keyBytes->end(), key.begin());
            const auto want = tls::enrolProof(key, "client", exporter);
            match = tls::constantTimeEqual(
                want, {reinterpret_cast<const std::uint8_t*>(clientProof.data()), clientProof.size()});
        }
        if (match) {
            st::ControllerRecord r;
            r.set_fingerprint(controllerFingerprint);
            r.set_name(controllerName);
            *r.mutable_scopes() = p.scopes();
            r.set_enrolled_at_unix_ms(nowMs);
            serverProofOut = tls::enrolProof(key, "server", exporter);
            enrolled = std::move(r);
            continue;  // one-time: consumed
        }
        *remaining.add_pending() = p;
    }
    if (!enrolled) {
        if (failures != enrolFailures_.end()) {
            ++failures->second.count;
        } else {
            if (enrolFailures_.size() >= maxTrackedPeers) {
                const auto oldest = std::min_element(
                    enrolFailures_.begin(), enrolFailures_.end(),
                    [](const auto& a, const auto& b) { return a.second.expiresAtMs < b.second.expiresAtMs; });
                enrolFailures_.erase(oldest);
            }
            enrolFailures_.emplace(peer, EnrolFailures{nowMs + failureWindowMs, 1});
        }
        return fail(ErrorCode::Unauthenticated, "no pending enrolment matches");
    }
    if (auto s = saveJson(dir_ / "pending_enrolments.json", remaining); !s)
        return std::unexpected(s.error());
    auto existing = loadJson<st::ControllersFile>(dir_ / "controllers.json");
    if (!existing)
        return std::unexpected(existing.error());
    st::ControllersFile all;
    for (const auto& r : existing->controllers())
        if (r.fingerprint() != controllerFingerprint)
            *all.add_controllers() = r;
    if (all.controllers_size() >= 64)
        return fail(ErrorCode::ResourceExhausted, "too many enrolled controllers");
    *all.add_controllers() = *enrolled;
    if (auto s = saveJson(dir_ / "controllers.json", all); !s)
        return std::unexpected(s.error());
    return controllerFrom(*enrolled);
}

void StateStore::audit(const std::string& line) const {
    std::string out = line + "\n";
#ifdef _WIN32
    HANDLE h = ::CreateFileW((dir_ / "audit.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    (void)::WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
    ::CloseHandle(h);
#else
    int fd = ::open((dir_ / "audit.log").c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    (void)!::write(fd, out.data(), out.size());
    ::close(fd);
#endif
}

}  // namespace remotewm::companion
