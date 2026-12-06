#include <windows.h>
// after windows.h
#include <aclapi.h>
#include <psapi.h>
#include <sddl.h>

#include <cstdlib>
#include <memory>
#include <string_view>

#include "remotewm/base/platform.h"

namespace remotewm::platform {

namespace {
struct LocalFreeDeleter {
    void operator()(void* p) const noexcept { ::LocalFree(p); }
};
// The current process token's user SID (heap copy owned by the caller through the unique_ptr).
std::unique_ptr<std::byte[]> currentUserSid() {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return nullptr;
    DWORD len = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    auto buf = std::make_unique<std::byte[]>(len);
    const bool ok = len && ::GetTokenInformation(token, TokenUser, buf.get(), len, &len);
    ::CloseHandle(token);
    return ok ? std::move(buf) : nullptr;
}
}  // namespace

void secureZero(void* p, std::size_t n) noexcept {
    if (p && n)
        ::SecureZeroMemory(p, n);
}
std::uint32_t processId() noexcept {
    return static_cast<std::uint32_t>(::GetCurrentProcessId());
}
std::uint64_t residentSetBytes() noexcept {
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof pmc;
    return ::GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof pmc) ? pmc.WorkingSetSize : 0;
}
void closeDescriptor(int fd) noexcept {
    if (fd != -1)
        ::CloseHandle(LongToHandle(fd));
}
long readAt(int fd, void* buf, std::size_t len, std::uint64_t offset) noexcept {
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset & 0xffffffffu);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD got = 0;
    const DWORD want = len > 0x40000000 ? 0x40000000 : static_cast<DWORD>(len);
    if (!::ReadFile(LongToHandle(fd), buf, want, &got, &ov))
        return ::GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return static_cast<long>(got);
}
long writeAt(int fd, const void* buf, std::size_t len, std::uint64_t offset) noexcept {
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset & 0xffffffffu);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD wrote = 0;
    const DWORD want = len > 0x40000000 ? 0x40000000 : static_cast<DWORD>(len);
    if (!::WriteFile(LongToHandle(fd), buf, want, &wrote, &ov))
        return -1;
    return static_cast<long>(wrote);
}
std::string pathUtf8(const std::filesystem::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}
std::filesystem::path pathFromUtf8(const std::string& utf8) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}
Status lowerProcessIntegrity() {
    if (const char* v = std::getenv("REMOTEWM_WORKER_SANDBOX"); v && std::string_view(v) == "0")
        return fail(ErrorCode::Unsupported, "worker sandbox disabled by REMOTEWM_WORKER_SANDBOX=0");
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, &token))
        return fail(ErrorCode::PermissionDenied, "OpenProcessToken: " + std::to_string(::GetLastError()));
    PSID low = nullptr;
    BOOL ok = ::ConvertStringSidToSidW(L"S-1-16-4096", &low);  // SECURITY_MANDATORY_LOW_RID
    if (ok) {
        TOKEN_MANDATORY_LABEL tml{};
        tml.Label.Attributes = SE_GROUP_INTEGRITY;
        tml.Label.Sid = low;
        ok = ::SetTokenInformation(token, TokenIntegrityLevel, &tml, sizeof tml + ::GetLengthSid(low));
        ::LocalFree(low);
    }
    const DWORD err = ::GetLastError();
    ::CloseHandle(token);
    if (!ok)
        return fail(ErrorCode::PermissionDenied, "SetTokenInformation(TokenIntegrityLevel): " + std::to_string(err));
    return {};
}
std::string currentUserId() {
    auto user = currentUserSid();
    if (!user)
        return {};
    char* text = nullptr;
    if (!::ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER*>(user.get())->User.Sid, &text))
        return {};
    std::string out(text);
    ::LocalFree(text);
    return out;
}
bool restrictToCurrentUser(const std::filesystem::path& path) noexcept {
    auto user = currentUserSid();
    if (!user)
        return false;
    PSID sid = reinterpret_cast<TOKEN_USER*>(user.get())->User.Sid;
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = GENERIC_ALL;
    ea.grfAccessMode = SET_ACCESS;
    ea.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = static_cast<LPWSTR>(sid);
    PACL acl = nullptr;
    if (::SetEntriesInAclW(1, &ea, nullptr, &acl) != ERROR_SUCCESS)
        return false;
    std::unique_ptr<void, LocalFreeDeleter> aclOwner(acl);
    std::wstring native = path.wstring();
    return ::SetNamedSecurityInfoW(native.data(), SE_FILE_OBJECT,
                                   DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                   acl, nullptr) == ERROR_SUCCESS;
}

}  // namespace remotewm::platform
