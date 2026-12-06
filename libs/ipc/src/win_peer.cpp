#include "win_peer.h"

#include <sddl.h>

#include <memory>
#include <string>

#include "remotewm/base/platform.h"

namespace remotewm::ipc::win {

namespace {
std::uint32_t fnv1a(const std::string& s) {
    std::uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}
// The user SID string of process `pid`; empty when it cannot be read.
std::string processUserSid(DWORD pid) {
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc)
        return {};
    HANDLE token = nullptr;
    const bool opened = ::OpenProcessToken(proc, TOKEN_QUERY, &token);
    ::CloseHandle(proc);
    if (!opened)
        return {};
    DWORD len = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    auto buf = std::make_unique<std::byte[]>(len ? len : 1);
    std::string out;
    if (len && ::GetTokenInformation(token, TokenUser, buf.get(), len, &len)) {
        char* text = nullptr;
        if (::ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER*>(buf.get())->User.Sid, &text)) {
            out = text;
            ::LocalFree(text);
        }
    }
    ::CloseHandle(token);
    return out;
}
}  // namespace

std::uint32_t currentUserHash() {
    static const std::uint32_t h = fnv1a(platform::currentUserId());
    return h;
}

Result<PipePeer> pipePeer(HANDLE pipe) {
    if (!pipe || pipe == INVALID_HANDLE_VALUE)
        return fail(ErrorCode::Unavailable, "pipe not connected");
    DWORD flags = 0;
    if (!::GetNamedPipeInfo(pipe, &flags, nullptr, nullptr, nullptr))
        return fail(ErrorCode::IoError, "GetNamedPipeInfo failed");
    PipePeer peer;
    ULONG pid = 0;
    if (flags & PIPE_SERVER_END) {
        if (!::GetNamedPipeClientProcessId(pipe, &pid))
            return fail(ErrorCode::IoError, "GetNamedPipeClientProcessId failed");
        // Succeeds only for a client on another machine (ERROR_PIPE_LOCAL otherwise). Resolved at run time: Wine (the
        // unit tests' runner) does not export it, and has no remote pipe clients either.
        using Fn = BOOL(WINAPI*)(HANDLE, LPWSTR, ULONG);
        static const Fn computerName = [] {
            void* p = reinterpret_cast<void*>(
                ::GetProcAddress(::GetModuleHandleW(L"kernel32.dll"), "GetNamedPipeClientComputerNameW"));
            return reinterpret_cast<Fn>(p);
        }();
        wchar_t computer[MAX_COMPUTERNAME_LENGTH + 2];
        peer.remote = computerName && computerName(pipe, computer, sizeof computer) != 0;
    } else {
        if (!::GetNamedPipeServerProcessId(pipe, &pid))
            return fail(ErrorCode::IoError, "GetNamedPipeServerProcessId failed");
    }
    peer.pid = pid;
    const std::string sid = peer.remote ? std::string() : processUserSid(pid);
    peer.userHash = sid.empty() ? 0xffffffffu : fnv1a(sid);
    peer.sameUser = !sid.empty() && sid == platform::currentUserId();
    return peer;
}

}  // namespace remotewm::ipc::win
