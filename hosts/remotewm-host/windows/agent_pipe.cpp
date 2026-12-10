#include "agent_pipe.h"

#include <sddl.h>
#include <wtsapi32.h>

#include <memory>
#include <vector>

#include "remotewm/base/log.h"
#include "remotewm/host/net.h"

namespace remotewm::host::win {
namespace {

constexpr const char* kLog = "host.pipe";
constexpr const char* kHeader = "RWMAGENT1 ";

struct Handle {
    HANDLE h = nullptr;
    ~Handle() {
        if (h && h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    }
};

// Waits for an overlapped operation; false on failure / cancel.
bool finish(HANDLE pipe, OVERLAPPED& ov, BOOL started, DWORD& n) {
    if (!started && ::GetLastError() != ERROR_IO_PENDING) return false;
    return ::GetOverlappedResult(pipe, &ov, &n, TRUE) != FALSE;
}

bool readControllerHeader(HANDLE pipe, HANDLE quit, std::string& line) {
    Handle event{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event.h) return false;
    OVERLAPPED ov{};
    ov.hEvent = event.h;
    const ULONGLONG deadline = ::GetTickCount64() + 2000;
    while (line.size() < 128) {
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline || ::WaitForSingleObject(quit, 0) != WAIT_TIMEOUT) return false;
        char c = 0;
        DWORD n = 0;
        ::ResetEvent(event.h);
        if (!::ReadFile(pipe, &c, 1, nullptr, &ov)) {
            if (::GetLastError() != ERROR_IO_PENDING) return false;
            HANDLE waits[] = {event.h, quit};
            if (::WaitForMultipleObjects(2, waits, FALSE, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0) {
                ::CancelIoEx(pipe, &ov);
                ::GetOverlappedResult(pipe, &ov, &n, TRUE);
                return false;
            }
        }
        if (!::GetOverlappedResult(pipe, &ov, &n, FALSE) || n != 1) return false;
        if (c == '\n') return line.rfind(kHeader, 0) == 0;
        line.push_back(c);
    }
    return false;
}

bool pipeWriteAll(HANDLE pipe, const char* data, DWORD size) {
    OVERLAPPED ov{};
    ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool ok = true;
    while (ok && size > 0) {
        DWORD n = 0;
        ::ResetEvent(ov.hEvent);
        ok = finish(pipe, ov, ::WriteFile(pipe, data, size, nullptr, &ov), n) && n > 0;
        data += n;
        size -= n;
    }
    ::CloseHandle(ov.hEvent);
    return ok;
}

// The token user SID of a process / token, as a string ("" on failure).
std::wstring tokenUserSid(HANDLE token) {
    DWORD need = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &need);
    if (need == 0) return {};
    std::vector<BYTE> buf(need);
    if (!::GetTokenInformation(token, TokenUser, buf.data(), need, &need)) return {};
    LPWSTR text = nullptr;
    if (!::ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &text)) return {};
    std::wstring out = text;
    ::LocalFree(text);
    return out;
}
std::wstring processUserSid(DWORD pid) {
    Handle p{::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    if (!p.h) return {};
    Handle t;
    if (!::OpenProcessToken(p.h, TOKEN_QUERY, &t.h)) return {};
    return tokenUserSid(t.h);
}
std::wstring currentUserSid() {
    Handle t;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &t.h)) return {};
    return tokenUserSid(t.h);
}

}  // namespace

std::wstring agentPipeName(DWORD sessionId) { return L"\\\\.\\pipe\\RemoteWMHost.agent." + std::to_wstring(sessionId); }

void relaySocketAndPipe(SocketHandle s, HANDLE pipe) {
    struct State {
        SocketHandle s;
        HANDLE pipe;
        std::atomic<int> left{2};
        void done() {
            // The first direction to end stops the other: shut the socket down and cancel the pending pipe read.
            ::shutdown(static_cast<SOCKET>(s), SD_BOTH);
            ::CancelIoEx(pipe, nullptr);
            if (--left == 0) {
                net::closeSocket(s);
                ::CloseHandle(pipe);
            }
        }
    };
    auto st = std::make_shared<State>();
    st->s = s;
    st->pipe = pipe;
    std::thread([st] {  // pipe -> socket
        std::vector<char> buf(64 * 1024);
        OVERLAPPED ov{};
        ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        for (;;) {
            DWORD n = 0;
            ::ResetEvent(ov.hEvent);
            if (!finish(st->pipe, ov, ::ReadFile(st->pipe, buf.data(), static_cast<DWORD>(buf.size()), nullptr, &ov), n) || n == 0)
                break;
            const char* p = buf.data();
            bool ok = true;
            while (n > 0 && ok) {
                const int sent = ::send(static_cast<SOCKET>(st->s), p, static_cast<int>(n), 0);
                ok = sent > 0;
                if (ok) {
                    p += sent;
                    n -= static_cast<DWORD>(sent);
                }
            }
            if (!ok) break;
        }
        ::CloseHandle(ov.hEvent);
        st->done();
    }).detach();
    std::thread([st] {  // socket -> pipe
        std::vector<char> buf(64 * 1024);
        for (;;) {
            const int n = ::recv(static_cast<SOCKET>(st->s), buf.data(), static_cast<int>(buf.size()), 0);
            if (n <= 0 || !pipeWriteAll(st->pipe, buf.data(), static_cast<DWORD>(n))) break;
        }
        st->done();
    }).detach();
}

HANDLE connectAgentPipe(const std::string& controllerName, std::string& why) {
    const DWORD session = ::WTSGetActiveConsoleSessionId();
    if (session == 0xFFFFFFFF) {
        why = "no console session";
        return INVALID_HANDLE_VALUE;
    }
    const std::wstring name = agentPipeName(session);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 3 && pipe == INVALID_HANDLE_VALUE; ++i) {
        pipe = ::CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                             FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (pipe == INVALID_HANDLE_VALUE && ::GetLastError() == ERROR_PIPE_BUSY) ::WaitNamedPipeW(name.c_str(), 1000);
        else if (pipe == INVALID_HANDLE_VALUE) break;
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        why = "no signed-in user with remotewm-host running at the console (session " + std::to_string(session) + ")";
        return INVALID_HANDLE_VALUE;
    }
    // Who serves this pipe? Must be a process of the console session, running as that session's user.
    ULONG serverSession = 0, serverPid = 0;
    Handle userToken;
    const bool sameSession = ::GetNamedPipeServerSessionId(pipe, &serverSession) && serverSession == session;
    const bool havePid = ::GetNamedPipeServerProcessId(pipe, &serverPid) != FALSE;
    const bool haveUser = ::WTSQueryUserToken(session, &userToken.h) != FALSE;
    const std::wstring serverSid = havePid ? processUserSid(serverPid) : std::wstring();
    const std::wstring userSid = haveUser ? tokenUserSid(userToken.h) : std::wstring();
    if (!sameSession || serverSid.empty() || userSid.empty() || serverSid != userSid) {
        ::CloseHandle(pipe);
        why = "the agent pipe of the console session is not served by that session's user (refused)";
        log::warn(kLog, "pipe.verification_failed", {{"session", static_cast<std::int64_t>(session)}, {"same_session", sameSession},
                                                     {"same_user", !serverSid.empty() && serverSid == userSid}});
        return INVALID_HANDLE_VALUE;
    }
    std::string header = kHeader;
    for (char c : controllerName.substr(0, 64)) header.push_back(c >= 0x20 && c < 0x7f ? c : '?');
    header.push_back('\n');
    if (!pipeWriteAll(pipe, header.data(), static_cast<DWORD>(header.size()))) {
        ::CloseHandle(pipe);
        why = "the agent pipe closed";
        return INVALID_HANDLE_VALUE;
    }
    return pipe;
}

AgentPipeServer::AgentPipeServer(std::function<bool(SocketHandle, const std::string&)> onController)
    : onController_(std::move(onController)) {}
AgentPipeServer::~AgentPipeServer() { stop(); }

bool AgentPipeServer::start(std::string& why) {
    DWORD session = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &session);
    name_ = agentPipeName(session);
    quit_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!quit_ || currentUserSid().empty()) {
        why = "cannot initialise the attached agent pipe";
        return false;
    }
    stopping_ = false;
    thread_ = std::thread([this] { loop(); });
    return true;
}

void AgentPipeServer::stop() {
    stopping_ = true;
    if (quit_) ::SetEvent(quit_);
    if (thread_.joinable()) thread_.join();
    if (quit_) ::CloseHandle(quit_);
    quit_ = nullptr;
}

void AgentPipeServer::loop() {
    // SYSTEM (the service) and this user only: no other account, no remote clients.
    const std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;" + currentUserSid() + L")";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        log::error(kLog, "pipe.sd_failed");
        return;
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    bool first = true;
    while (!stopping_) {
        HANDLE pipe = ::CreateNamedPipeW(name_.c_str(),
                                         PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                         PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, &sa);
        if (pipe == INVALID_HANDLE_VALUE) {
            log::error(kLog, "pipe.create_failed", {{"error", static_cast<std::int64_t>(::GetLastError())}, {"first", first}});
            if (::WaitForSingleObject(quit_, 2000) == WAIT_OBJECT_0) break;
            continue;  // a squatter / stale instance: try again (first stays set: never join someone else's pipe)
        }
        if (first) log::info(kLog, "pipe.listening");
        first = false;
        OVERLAPPED ov{};
        ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool connected = ::ConnectNamedPipe(pipe, &ov) != FALSE || ::GetLastError() == ERROR_PIPE_CONNECTED;
        if (!connected && ::GetLastError() == ERROR_IO_PENDING) {
            HANDLE waits[2] = {ov.hEvent, quit_};
            if (::WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) {
                DWORD n = 0;
                connected = ::GetOverlappedResult(pipe, &ov, &n, FALSE) != FALSE;
            } else {
                ::CancelIoEx(pipe, &ov);
                DWORD n = 0;
                ::GetOverlappedResult(pipe, &ov, &n, TRUE);
            }
        }
        ::CloseHandle(ov.hEvent);
        if (!connected) {
            ::CloseHandle(pipe);
            continue;
        }
        // Keep the header and engine callback on this joinable thread. The relay owns its handles after handoff.
        std::string line;
        if (!readControllerHeader(pipe, quit_, line)) {
            ::CloseHandle(pipe);
            continue;
        }
        const std::string name = line.substr(std::char_traits<char>::length(kHeader));
        SocketHandle pair[2];
        if (!net::socketPair(pair)) {
            ::CloseHandle(pipe);
            continue;
        }
        if (!onController_(pair[1], name)) {
            net::closeSocket(pair[0]);
            net::closeSocket(pair[1]);
            ::CloseHandle(pipe);
            continue;
        }
        log::info(kLog, "pipe.controller_attached");
        relaySocketAndPipe(pair[0], pipe);
    }
    ::LocalFree(sd);
}

}  // namespace remotewm::host::win
