// Windows half of atomic_file.h (ADR 0016): the temp file is created with a DACL for the current user only, flushed,
// and moved over the target with MoveFileEx(REPLACE_EXISTING | WRITE_THROUGH). Reads require the file's owner to be
// the current user and its DACL to grant nobody else anything.
#include <windows.h>
// after windows.h
#include <aclapi.h>
#include <sddl.h>
#include <sodium.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "remotewm/base/platform.h"
#include "remotewm/vault/atomic_file.h"
#include "remotewm/vault/secure_buffer.h"

namespace remotewm::vault {
namespace {
std::mutex g_faultMutex;
std::optional<std::size_t> g_failAfter;
bool g_leavePartial = false;

std::string winText(const char* what, DWORD err = ::GetLastError()) {
    return std::string(what) + ": Windows error " + std::to_string(err);
}

struct LocalFreer {
    void operator()(void* p) const noexcept { ::LocalFree(p); }
};

// "Owner and SYSTEM-free private" security descriptor: protected DACL with one ACE for the current user.
std::unique_ptr<void, LocalFreer> privateDescriptor() {
    const std::string sid = platform::currentUserId();
    if (sid.empty())
        return nullptr;
    const std::string sddl = "O:" + sid + "D:P(A;;FA;;;" + sid + ")";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr))
        return nullptr;
    return std::unique_ptr<void, LocalFreer>(sd);
}

// True when `h` is owned by the current user and no ACE grants access to another (non-root-equivalent) principal.
bool ownedPrivately(HANDLE h) {
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (::GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
                          &dacl, nullptr, &sd) != ERROR_SUCCESS)
        return false;
    std::unique_ptr<void, LocalFreer> holder(sd);
    char* ownerText = nullptr;
    if (!owner || !::ConvertSidToStringSidA(owner, &ownerText))
        return false;
    const std::string me = platform::currentUserId();
    const bool mine = me == ownerText;
    ::LocalFree(ownerText);
    if (!mine || !dacl)
        return false;
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        void* ace = nullptr;
        if (!::GetAce(dacl, i, &ace))
            return false;
        auto* header = static_cast<ACE_HEADER*>(ace);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;
        PSID sid = &static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart;
        char* text = nullptr;
        if (!::ConvertSidToStringSidA(sid, &text))
            return false;
        // The user, and the root-equivalent principals that can read anything anyway (like root on POSIX):
        // SYSTEM and the Administrators group. Anyone else (Users, Everyone, another user) is refused.
        const std::string_view who(text);
        const bool ok = who == me || who == "S-1-5-18" || who == "S-1-5-32-544";
        ::LocalFree(text);
        if (!ok)
            return false;
    }
    return true;
}
}  // namespace

namespace testhooks {
void failNextWriteAfter(std::optional<std::size_t> bytes) {
    std::lock_guard lock(g_faultMutex);
    g_failAfter = bytes;
}
void leavePartialTempOnFault(bool leave) {
    std::lock_guard lock(g_faultMutex);
    g_leavePartial = leave;
}
}  // namespace testhooks

Status writeFileAtomic(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
    if (!ensureCryptoInit())
        return fail(ErrorCode::Internal, "libsodium init failed");
    std::optional<std::size_t> failAfter;
    bool leavePartial = false;
    {
        std::lock_guard lock(g_faultMutex);
        failAfter = std::exchange(g_failAfter, std::nullopt);
        leavePartial = g_leavePartial;
    }
    char suffix[17];
    std::uint8_t rnd[8];
    randombytes_buf(rnd, sizeof rnd);
    sodium_bin2hex(suffix, sizeof suffix, rnd, sizeof rnd);
    std::filesystem::path tmp = path;
    tmp += std::string(".tmp.") + suffix;

    auto sd = privateDescriptor();
    if (!sd)
        return fail(ErrorCode::IoError, "cannot build a private security descriptor");
    SECURITY_ATTRIBUTES sa{sizeof sa, sd.get(), FALSE};
    HANDLE h = ::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return fail(ErrorCode::IoError, winText("create temp file"));
    auto abortWrite = [&](Error e, bool keepTemp = false) -> Status {
        ::CloseHandle(h);
        if (!keepTemp)
            ::DeleteFileW(tmp.c_str());
        return std::unexpected(std::move(e));
    };
    std::size_t off = 0;
    while (off < bytes.size()) {
        std::size_t chunk = bytes.size() - off;
        if (failAfter) {
            if (off >= *failAfter)
                return abortWrite({ErrorCode::IoError, "injected write fault"}, leavePartial);
            chunk = std::min(chunk, *failAfter - off);
        }
        DWORD wrote = 0;
        if (!::WriteFile(h, bytes.data() + off, static_cast<DWORD>(std::min<std::size_t>(chunk, 1u << 30)), &wrote,
                         nullptr))
            return abortWrite({ErrorCode::IoError, winText("write")});
        off += wrote;
    }
    if (!::FlushFileBuffers(h))
        return abortWrite({ErrorCode::IoError, winText("flush")});
    ::CloseHandle(h);
    if (!::MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        Error e{ErrorCode::IoError, winText("rename")};
        ::DeleteFileW(tmp.c_str());
        return std::unexpected(std::move(e));
    }
    return {};
}

Result<std::vector<std::uint8_t>> readPrivateFile(const std::filesystem::path& path, std::size_t maxSize) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return fail(ErrorCode::NotFound, "file does not exist");
        return fail(ErrorCode::IoError, winText("open", err));
    }
    auto bail = [&](ErrorCode c, std::string m) -> Result<std::vector<std::uint8_t>> {
        ::CloseHandle(h);
        return fail(c, std::move(m));
    };
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(h, &info))
        return bail(ErrorCode::IoError, winText("stat"));
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))
        return bail(ErrorCode::PermissionDenied, "not a regular file");
    if (!ownedPrivately(h))
        return bail(ErrorCode::PermissionDenied, "file not owned by the current user or accessible to others");
    const std::uint64_t size = (std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow;
    if (size > maxSize)
        return bail(ErrorCode::ResourceExhausted, "file exceeds size limit");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(size));
    std::size_t off = 0;
    while (off < out.size()) {
        DWORD got = 0;
        if (!::ReadFile(h, out.data() + off, static_cast<DWORD>(out.size() - off), &got, nullptr))
            return bail(ErrorCode::IoError, winText("read"));
        if (got == 0)
            break;
        off += got;
    }
    ::CloseHandle(h);
    out.resize(off);
    return out;
}

}  // namespace remotewm::vault
