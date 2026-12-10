// RemoteWM Host Service (ADR 0014): service control manager entry, the helper-based stream service, install and
// uninstall. See service_win.h and hosts/remotewm-host/README.md ("Host service").
#include "service_win.h"

#include <aclapi.h>
#include <sddl.h>
#include <wtsapi32.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "agent_pipe.h"
#include "remotewm/base/log.h"
#include "remotewm/host/companion_host.h"
#include "remotewm/host/net.h"
#include "state.h"
#include "stream_service.h"

namespace remotewm::host::win {
namespace fs = std::filesystem;

namespace {

constexpr const char* kLog = "host.service";
constexpr const wchar_t* kDisplayName = L"RemoteWM Host Service";
constexpr const wchar_t* kFirewallRule = L"RemoteWM Host Service";
constexpr const wchar_t* kPolicyKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
constexpr const wchar_t* kOwnKey = L"SOFTWARE\\RemoteWM\\Host";
constexpr int kScopeStream = 13, kScopeUnlock = 14;

std::int64_t unixMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
std::string hostName() { return ("remotewm-host " + computerName()).substr(0, 64); }
std::string json(std::string_view s) { return '"' + log::jsonEscape(s) + '"'; }

// ---------------------------------------------------------------- SendSAS
// sas.dll!SendSAS(FALSE) from a service: the console's Winlogon gets a Ctrl+Alt+Del. Needs policy
// SoftwareSASGeneration with bit 1 (services), which --install-service sets.
bool sendSas() {
    using Fn = VOID(WINAPI*)(BOOL);
    static HMODULE m = ::LoadLibraryExW(L"sas.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto fn = m ? reinterpret_cast<Fn>(reinterpret_cast<void*>(::GetProcAddress(m, "SendSAS"))) : nullptr;
    if (!fn) return false;
    fn(FALSE);
    return true;
}

// ---------------------------------------------------------------- the stream helper in the console session

// Service -> helper record (binary, on the helper's ctl-in pipe):
//   "RWMH1\n" | secret[32] | u16 udp port | u32 max fps | u8 unlock | u8 n + codec | u8 n + controller name
// Helper -> service lines (ctl-out): "READY <port> <w> <h> <codec> <capture>", "FAIL <reason>", "SAS",
//   "CONSOLE <state>", "END <reason>". Closing ctl-in asks the helper to stop.
constexpr char kHelperMagic[] = "RWMH1\n";

struct Helper {
    std::string owner;
    bool unlock = false;
    HANDLE process = nullptr, inW = nullptr, outR = nullptr;
    std::thread reader;
    std::promise<std::string> ready;
    std::atomic<bool> readySet{false}, done{false};
    std::mutex stopMutex;
};

bool writeAll(HANDLE h, const void* data, DWORD size) {
    const char* p = static_cast<const char*>(data);
    while (size > 0) {
        DWORD n = 0;
        if (!::WriteFile(h, p, size, &n, nullptr) || n == 0) return false;
        p += n;
        size -= n;
    }
    return true;
}

struct LaunchResult {
    HANDLE process = nullptr, inW = nullptr, outR = nullptr;
};

// The helper runs as SYSTEM in `session` (the active console session), starting on winsta0\winlogon; it inherits only
// its two pipe ends and is put into `job` (kill on close: it never outlives the service).
Result<LaunchResult> launchHelper(DWORD session, HANDLE job) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr;
    if (!::CreatePipe(&inR, &inW, &sa, 0)) return fail(ErrorCode::IoError, "CreatePipe failed");
    if (!::CreatePipe(&outR, &outW, &sa, 0)) {
        ::CloseHandle(inR);
        ::CloseHandle(inW);
        return fail(ErrorCode::IoError, "CreatePipe failed");
    }
    auto closeAll = [&] {
        for (HANDLE h : {inR, inW, outR, outW})
            if (h) ::CloseHandle(h);
    };
    if (!::SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0) ||
        !::SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0)) {
        closeAll();
        return fail(ErrorCode::PermissionDenied, "cannot restrict helper pipe inheritance");
    }
    HANDLE self = nullptr, primary = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_ALL_ACCESS, &self) ||
        !::DuplicateTokenEx(self, TOKEN_ALL_ACCESS, nullptr, SecurityIdentification, TokenPrimary, &primary) ||
        !::SetTokenInformation(primary, TokenSessionId, &session, sizeof session)) {
        const DWORD e = ::GetLastError();
        if (self) ::CloseHandle(self);
        if (primary) ::CloseHandle(primary);
        closeAll();
        return fail(ErrorCode::PermissionDenied, "cannot prepare a SYSTEM token for the console session (error " + std::to_string(e) + ")");
    }
    ::CloseHandle(self);
    SIZE_T size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> attrBuf(size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    HANDLE inherit[2] = {inR, outW};
    if (!::InitializeProcThreadAttributeList(attrs, 1, 0, &size)) {
        ::CloseHandle(primary);
        closeAll();
        return fail(ErrorCode::IoError, "cannot initialise helper launch attributes");
    }
    if (!::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr,
                                     nullptr)) {
        ::DeleteProcThreadAttributeList(attrs);
        ::CloseHandle(primary);
        closeAll();
        return fail(ErrorCode::PermissionDenied, "cannot restrict helper handle inheritance");
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = attrs;
    wchar_t desktop[] = L"winsta0\\winlogon";
    si.StartupInfo.lpDesktop = desktop;
    const fs::path exe = selfPath();
    std::wstring cmd = L"\"" + exe.wstring() + L"\" --stream-helper --ctl-in " +
                       std::to_wstring(reinterpret_cast<std::uintptr_t>(inR)) + L" --ctl-out " +
                       std::to_wstring(reinterpret_cast<std::uintptr_t>(outW));
    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessAsUserW(primary, exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                           EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                                           nullptr, exe.parent_path().c_str(), &si.StartupInfo, &pi);
    const DWORD err = ::GetLastError();
    ::DeleteProcThreadAttributeList(attrs);
    ::CloseHandle(primary);
    ::CloseHandle(inR);
    ::CloseHandle(outW);
    inR = outW = nullptr;
    if (!ok) {
        closeAll();
        return fail(ErrorCode::Unavailable, "cannot start the stream helper in session " + std::to_string(session) + " (error " +
                                                std::to_string(err) + ")");
    }
    if (!::AssignProcessToJobObject(job, pi.hProcess) || ::ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        closeAll();
        return fail(ErrorCode::Unavailable, "cannot start the stream helper inside its containment job");
    }
    ::CloseHandle(pi.hThread);
    return LaunchResult{pi.hProcess, inW, outR};
}

class HelperStreamService final : public companion::IStreamService {
public:
    HelperStreamService(companion::StreamConfig cfg, companion::StateStore& store) : cfg_(std::move(cfg)), store_(store) {
        job_ = ::CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (job_ && !::SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof li)) {
            ::CloseHandle(job_);
            job_ = nullptr;
        }
        monitor_ = std::thread([this] { monitorLoop(); });
    }
    ~HelperStreamService() override {
        stopAll();
        {
            std::lock_guard lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        if (monitor_.joinable()) monitor_.join();
        if (job_) ::CloseHandle(job_);
    }

    bool available(std::string* why) const override {
        if (!cfg_.enabled) {
            if (why) *why = "the RemoteWM stream is disabled on this endpoint (config: stream.enabled)";
            return false;
        }
        if (!job_) {
            if (why) *why = "the secure-desktop helper containment job is unavailable";
            return false;
        }
        return true;
    }

    Result<companion::StreamSessionInfo> start(companion::StreamSessionArgs& a) override {
        struct Wipe {
            companion::tls::Bytes32& s;
            ~Wipe() { ::SecureZeroMemory(s.data(), s.size()); }
        } wipe{a.secret};
        std::string why;
        if (!available(&why)) return fail(ErrorCode::Unavailable, why);
        const std::lock_guard startLock(startMutex_);
        auto c = store_.findController(a.owner);
        if (!c || !c->has(kScopeStream))
            return fail(ErrorCode::PermissionDenied, "controller no longer has stream permission");
        const bool unlock = c->has(kScopeUnlock);
        if (cfg_.udpPort != 0) stopAll();  // a fixed port serves one session at a time: the new request replaces it
        {
            std::lock_guard lk(m_);
            reapLocked();
            if (static_cast<int>(helpers_.size()) >= cfg_.maxSessions)
                return fail(ErrorCode::ResourceExhausted, "too many stream sessions on this endpoint");
        }
        const DWORD session = ::WTSGetActiveConsoleSessionId();
        if (session == 0xFFFFFFFF) return fail(ErrorCode::Unavailable, "no console session");
        auto launched = launchHelper(session, job_);
        if (!launched) return std::unexpected(launched.error());
        auto h = std::make_shared<Helper>();
        h->owner = a.owner;
        h->unlock = unlock;
        h->process = launched->process;
        h->inW = launched->inW;
        h->outR = launched->outR;
        auto readyFuture = h->ready.get_future();
        h->reader = std::thread([this, h] { readLoop(h); });

        // The record: the secret goes into the pipe and is wiped here (Wipe above); it never touches argv / files.
        std::string rec(kHelperMagic, sizeof kHelperMagic - 1);
        rec.append(reinterpret_cast<const char*>(a.secret.data()), a.secret.size());
        const std::uint16_t port = cfg_.udpPort;
        const std::uint32_t fps = a.maxFps ? std::min(a.maxFps, cfg_.maxFps) : cfg_.maxFps;
        rec.append(reinterpret_cast<const char*>(&port), 2);
        rec.append(reinterpret_cast<const char*>(&fps), 4);
        rec.push_back(unlock ? 1 : 0);
        const std::string codec = (a.codec.empty() ? cfg_.codec : a.codec).substr(0, 32);
        rec.push_back(static_cast<char>(codec.size()));
        rec += codec;
        const std::string name = c ? c->name.substr(0, 64) : std::string("a controller");
        rec.push_back(static_cast<char>(name.size()));
        rec += name;
        const bool sent = writeAll(h->inW, rec.data(), static_cast<DWORD>(rec.size()));
        ::SecureZeroMemory(rec.data(), rec.size());
        if (!sent) {
            stopHelper(*h);
            return fail(ErrorCode::Unavailable, "the stream helper did not take its configuration");
        }
        if (readyFuture.wait_for(std::chrono::seconds(15)) != std::future_status::ready) {
            stopHelper(*h);
            return fail(ErrorCode::Unavailable, "the stream helper did not start within 15 s");
        }
        const std::string line = readyFuture.get();
        companion::StreamSessionInfo info;
        char codecBuf[33] = {}, capBuf[65] = {};
        unsigned p = 0, w = 0, hh = 0;
        if (line.rfind("READY ", 0) != 0 || std::sscanf(line.c_str() + 6, "%u %u %u %32s %64s", &p, &w, &hh, codecBuf, capBuf) != 5) {
            stopHelper(*h);
            return fail(ErrorCode::Unavailable, "stream helper: " + (line.rfind("FAIL ", 0) == 0 ? line.substr(5) : std::string("no answer")));
        }
        info.udpPort = static_cast<std::uint16_t>(p);
        info.width = w;
        info.height = hh;
        info.codec = codecBuf;
        info.capture = capBuf;
        bool authorised = false;
        {
            std::lock_guard lk(m_);
            const auto current = store_.findController(a.owner);
            authorised = current && current->has(kScopeStream) && (!unlock || current->has(kScopeUnlock));
            if (authorised) helpers_.push_back(h);
        }
        if (!authorised) {
            stopHelper(*h);
            return fail(ErrorCode::PermissionDenied, "controller permissions changed during stream startup");
        }
        audit("stream.helper_started", a.owner, {{"session", std::to_string(session)}, {"unlock", unlock ? "yes" : "no"}});
        log::info(kLog, "helper.started", {{"session", static_cast<std::int64_t>(session)}, {"unlock", unlock}, {"port", p}});
        return info;
    }

    void revokeOwner(const std::string& owner) override {
        std::vector<std::shared_ptr<Helper>> hit;
        {
            std::lock_guard lk(m_);
            for (auto& h : helpers_)
                if (h->owner == owner) hit.push_back(h);
        }
        for (auto& h : hit) stopHelper(*h);
    }
    void stopAll() override {
        std::list<std::shared_ptr<Helper>> all;
        {
            std::lock_guard lk(m_);
            all.swap(helpers_);
        }
        for (auto& h : all) stopHelper(*h);
    }
    int activeSessions() const override {
        std::lock_guard lk(m_);
        int n = 0;
        for (const auto& h : helpers_) n += h->done ? 0 : 1;
        return n;
    }

private:
    void readLoop(const std::shared_ptr<Helper>& h) {
        std::string line;
        char c = 0;
        DWORD n = 0;
        while (::ReadFile(h->outR, &c, 1, &n, nullptr) && n == 1) {
            if (c != '\n') {
                if (line.size() < 512) line.push_back(c);
                continue;
            }
            handleLine(*h, line);
            line.clear();
        }
        h->done = true;
        if (!h->readySet.exchange(true)) h->ready.set_value("FAIL the helper exited");
    }
    void handleLine(Helper& h, const std::string& line) {
        if (line.rfind("READY ", 0) == 0 || line.rfind("FAIL ", 0) == 0) {
            if (!h.readySet.exchange(true)) h.ready.set_value(line);
            if (line.rfind("FAIL ", 0) == 0) log::warn(kLog, "helper.failed", {{"reason", line.substr(5, 200)}});
        } else if (line == "SAS") {
            // Ctrl+Alt+Del: only for a controller that (still) holds `unlock`.
            auto c = store_.findController(h.owner);
            const bool allowed = h.unlock && c && c->has(kScopeUnlock);
            const bool sent = allowed && sendSas();
            audit("sas", h.owner, {{"result", !allowed ? "refused" : sent ? "sent" : "unavailable"}});
            log::info(kLog, "sas", {{"allowed", allowed}, {"sent", sent}});
        } else if (line.rfind("CONSOLE ", 0) == 0) {
            audit("console", h.owner, {{"state", line.substr(8, 24)}});
        } else if (line.rfind("END ", 0) == 0) {
            log::info(kLog, "helper.ended", {{"reason", line.substr(4, 64)}});
        }
    }
    void stopHelper(Helper& h) {
        const std::lock_guard stopLock(h.stopMutex);
        if (h.inW) {  // EOF on ctl-in: the helper stops its sender and exits
            ::CloseHandle(h.inW);
            h.inW = nullptr;
        }
        if (h.process && ::WaitForSingleObject(h.process, 3000) != WAIT_OBJECT_0) ::TerminateProcess(h.process, 1);
        if (h.reader.joinable() && h.reader.get_id() != std::this_thread::get_id()) h.reader.join();
        for (HANDLE* p : {&h.process, &h.outR})
            if (*p) {
                ::CloseHandle(*p);
                *p = nullptr;
            }
    }
    void reapLocked() {
        for (auto it = helpers_.begin(); it != helpers_.end();) {
            if ((*it)->done) {
                stopHelper(**it);
                it = helpers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    void monitorLoop() {
        std::unique_lock lk(m_);
        std::uint64_t tick = 0;
        while (!quit_) {
            cv_.wait_for(lk, std::chrono::milliseconds(500));
            reapLocked();
            if (++tick % 4 != 0) continue;
            // Revocation of the controller or of `stream` / `unlock` ends its sessions within ~2 s.
            std::vector<std::shared_ptr<Helper>> revoked;
            for (auto& h : helpers_) {
                auto c = store_.findController(h->owner);
                if (!c || !c->has(kScopeStream) || (h->unlock && !c->has(kScopeUnlock))) revoked.push_back(h);
            }
            if (revoked.empty()) continue;
            lk.unlock();
            for (auto& h : revoked) {
                log::info(kLog, "stream.revoked");
                stopHelper(*h);
                h->done = true;
            }
            lk.lock();
        }
    }
    void audit(const char* op, const std::string& owner, std::initializer_list<std::pair<const char*, std::string>> extra) {
        std::string line = "{\"ts_unix_ms\":" + std::to_string(unixMs()) + ",\"op\":" + json(op) + ",\"controller_fp\":" + json(owner.substr(0, 16));
        for (const auto& [k, v] : extra) line += "," + json(k) + ":" + json(v);
        store_.audit(line + "}");
    }

    companion::StreamConfig cfg_;
    companion::StateStore& store_;
    HANDLE job_ = nullptr;
    std::mutex startMutex_;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::list<std::shared_ptr<Helper>> helpers_;
    bool quit_ = false;
    std::thread monitor_;
};

// ---------------------------------------------------------------- the service itself

SERVICE_STATUS_HANDLE gStatusHandle = nullptr;
SERVICE_STATUS gStatus{};
HANDLE gStop = nullptr;

void setState(DWORD state, DWORD exitCode = NO_ERROR) {
    gStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    gStatus.dwCurrentState = state;
    gStatus.dwWin32ExitCode = exitCode;
    gStatus.dwControlsAccepted = state == SERVICE_RUNNING ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    gStatus.dwWaitHint = state == SERVICE_RUNNING || state == SERVICE_STOPPED ? 0 : 10000;
    if (gStatusHandle) ::SetServiceStatus(gStatusHandle, &gStatus);
}

DWORD WINAPI controlHandler(DWORD control, DWORD, LPVOID, LPVOID) {
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        setState(SERVICE_STOP_PENDING);
        ::SetEvent(gStop);
        return NO_ERROR;
    }
    return control == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

int serviceBody() {
    setupFileLog(machineDataDir() / L"logs", L"remotewm-host-service.log", "remotewm-host-service");
    net::init();
    log::info(kLog, "starting", {{"version", kHostVersion}});
    HostServerConfig cfg;
    cfg.name = hostName();
    if (auto c = loadHostConfig(toUtf8((machineDataDir() / L"config.json").wstring()))) {
        cfg = *c;
        if (cfg.name == "remotewm-host") cfg.name = hostName();
    } else if (c.error().code != ErrorCode::NotFound) {
        log::error(kLog, "config.invalid", {{"error", c.error().message}});
        return 1;
    }
    companion::StateStore store(machineDataDir() / L"state", hostScopeImplemented);
    if (auto s = store.init(cfg.name); !s) {
        log::error(kLog, "state.init_failed", {{"error", s.error().message}});
        return 1;
    }
    // Seamless windows come from the console user's own remotewm-host (attached mode) through its verified pipe.
    HostCompanionServer server(cfg, store, [](SocketHandle s, const std::string& name) {
        std::string why;
        HANDLE pipe = connectAgentPipe(name, why);
        if (pipe == INVALID_HANDLE_VALUE) {
            log::info(kLog, "seamless.unavailable", {{"reason", why}});
            return false;
        }
        relaySocketAndPipe(s, pipe);
        return true;
    });
    if (cfg.stream.enabled) server.setStreamService(std::make_shared<HelperStreamService>(cfg.stream, store));
    // A per-user remotewm-host may still hold the port for a few seconds (it re-execs into attached mode once it sees
    // the service running): keep trying.
    bool listening = false;
    for (int attempt = 0; !listening; ++attempt) {
        auto port = server.start();
        if (port) {
            listening = true;
            log::info(kLog, "running", {{"port", *port}, {"fingerprint", store.fingerprint().substr(0, 16)}});
            break;
        }
        if (attempt % 15 == 0) log::warn(kLog, "server.start_failed", {{"error", port.error().message}});
        if (::WaitForSingleObject(gStop, 2000) == WAIT_OBJECT_0) break;
    }
    if (listening) ::WaitForSingleObject(gStop, INFINITE);
    server.stop();
    log::info(kLog, "stopped");
    return 0;
}

void WINAPI serviceMain(DWORD, LPWSTR*) {
    gStatusHandle = ::RegisterServiceCtrlHandlerExW(kServiceName, controlHandler, nullptr);
    if (!gStatusHandle) return;
    gStop = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    setState(SERVICE_RUNNING);
    const int rc = serviceBody();
    setState(SERVICE_STOPPED, rc == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR);
}

// ---------------------------------------------------------------- install / uninstall helpers

struct ScHandle {
    SC_HANDLE h = nullptr;
    ~ScHandle() {
        if (h) ::CloseServiceHandle(h);
    }
};

bool waitForState(SC_HANDLE svc, DWORD state, int ms) {
    SERVICE_STATUS st{};
    for (int i = 0; i < ms / 200; ++i) {
        if (!::QueryServiceStatus(svc, &st)) return false;
        if (st.dwCurrentState == state) return true;
        ::Sleep(200);
    }
    return false;
}

bool stopService(SC_HANDLE svc) {
    SERVICE_STATUS st{};
    if (::QueryServiceStatus(svc, &st) && st.dwCurrentState == SERVICE_STOPPED) return true;
    ::ControlService(svc, SERVICE_CONTROL_STOP, &st);
    return waitForState(svc, SERVICE_STOPPED, 30000);
}

int runQuiet(const std::wstring& args) {
    wchar_t sys[MAX_PATH];
    ::GetSystemDirectoryW(sys, MAX_PATH);
    const fs::path exe = fs::path(sys) / L"netsh.exe";
    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si, &pi)) return -1;
    ::WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 1;
    ::GetExitCodeProcess(pi.hProcess, &code);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

// %ProgramData%\RemoteWM Host: SYSTEM and Administrators only (the identity key lives there).
DWORD restrictToSystemAndAdmins(const fs::path& dir) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &sd, nullptr))
        return ::GetLastError();
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    const HANDLE handle = ::CreateFileW(dir.c_str(), FILE_GENERIC_READ | WRITE_DAC,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    DWORD error = handle == INVALID_HANDLE_VALUE ? ::GetLastError() : ERROR_INVALID_DATA;
    if (handle != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!::GetFileInformationByHandle(handle, &info)) {
            error = ::GetLastError();
        } else if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                   !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                   ::GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present && dacl) {
            error = ::SetSecurityInfo(handle, SE_FILE_OBJECT,
                                      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, dacl, nullptr);
        }
        ::CloseHandle(handle);
    }
    ::LocalFree(sd);
    return error;
}

DWORD regGetDword(HKEY root, const wchar_t* key, const wchar_t* name, bool& present) {
    DWORD v = 0, size = sizeof v, type = 0;
    present = ::RegGetValueW(root, key, name, RRF_RT_REG_DWORD, &type, &v, &size) == ERROR_SUCCESS;
    return v;
}
bool regSetDwordAt(HKEY root, const wchar_t* key, const wchar_t* name, DWORD v) {
    HKEY k = nullptr;
    if (::RegCreateKeyExW(root, key, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    const bool ok = ::RegSetValueExW(k, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof v) == ERROR_SUCCESS;
    ::RegCloseKey(k);
    return ok;
}
void regDelete(HKEY root, const wchar_t* key, const wchar_t* name) {
    HKEY k = nullptr;
    if (::RegOpenKeyExW(root, key, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return;
    ::RegDeleteValueW(k, name);
    ::RegCloseKey(k);
}

}  // namespace

bool hostServiceRunning() {
    ScHandle scm{::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    if (!scm.h) return false;
    ScHandle svc{::OpenServiceW(scm.h, kServiceName, SERVICE_QUERY_STATUS)};
    SERVICE_STATUS st{};
    if (!svc.h || !::QueryServiceStatus(svc.h, &st)) return false;
    return st.dwCurrentState == SERVICE_RUNNING || st.dwCurrentState == SERVICE_START_PENDING;
}

int runServiceDispatcher() {
    wchar_t name[] = L"RemoteWMHostService";
    SERVICE_TABLE_ENTRYW table[] = {{name, serviceMain}, {nullptr, nullptr}};
    return ::StartServiceCtrlDispatcherW(table) ? 0 : 1;
}

int installService(const ServiceInstallOptions& o, const OutFn& out) {
    ScHandle scm{::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT)};
    if (!scm.h) {
        out("remotewm-host: --install-service needs an administrator (elevated) prompt\n");
        return 1;
    }
    const fs::path dir = machineInstallDir(), exe = dir / L"remotewm-host.exe", data = machineDataDir();
    std::error_code ec;
    ScHandle existing{::OpenServiceW(scm.h, kServiceName, SERVICE_ALL_ACCESS)};
    if (existing.h && !stopService(existing.h)) {
        out("remotewm-host: the running service did not stop within 30 s; update cancelled\n");
        return 1;
    }
    fs::create_directories(dir, ec);
    if (fs::path(selfPath()).lexically_normal() != exe.lexically_normal() && !::CopyFileW(selfPath().c_str(), exe.c_str(), FALSE)) {
        out("remotewm-host: cannot copy to " + toUtf8(exe.wstring()) + " (error " + std::to_string(::GetLastError()) + ")\n");
        return 1;
    }
    for (const auto& path : {data, data / L"state", data / L"logs"}) {
        fs::create_directories(path, ec);
        const DWORD error = ec ? static_cast<DWORD>(ec.value()) : restrictToSystemAndAdmins(path);
        if (error != ERROR_SUCCESS) {
            out("remotewm-host: cannot protect " + toUtf8(path.wstring()) + " for SYSTEM and Administrators (error " +
                std::to_string(error) + ")\n");
            return 1;
        }
    }
    // Identity and enrolments of a per-user install move over: the controller keeps its pin and scopes.
    if (!o.importDir.empty()) {
        const fs::path from = o.importDir;
        if (!fs::exists(from / L"state", ec)) {
            out("remotewm-host: " + toUtf8(from.wstring()) + " has no state\\ directory (expected a per-user data directory)\n");
            return 1;
        }
        fs::copy(from / L"state", data / L"state", fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (ec) {
            out("remotewm-host: cannot import the identity and enrolments: " + ec.message() + "\n");
            return 1;
        }
        fs::remove(data / L"state" / L"audit.log", ec);  // the per-user audit trail stays with the user
        if (fs::exists(from / L"config.json", ec)) fs::copy_file(from / L"config.json", data / L"config.json", fs::copy_options::overwrite_existing, ec);
        out("Imported the identity and enrolled controllers from " + toUtf8(from.wstring()) + "\n");
    }
    if (o.port > 0) {
        std::ofstream cfg(data / L"config.json", std::ios::binary | std::ios::trunc);
        cfg << "{\n  \"port\": " << o.port << "\n}\n";
    }
    const std::wstring bin = L"\"" + exe.wstring() + L"\" --service";
    if (existing.h) {
        ::ChangeServiceConfigW(existing.h, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin.c_str(), nullptr,
                               nullptr, nullptr, nullptr, nullptr, kDisplayName);
    } else {
        existing.h = ::CreateServiceW(scm.h, kServiceName, kDisplayName, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                                      SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
        if (!existing.h) {
            out("remotewm-host: CreateService failed (error " + std::to_string(::GetLastError()) + ")\n");
            return 1;
        }
    }
    wchar_t desc[] = L"RemoteWM: reachable before sign-in; shows the lock / sign-in screen and UAC prompts to enrolled controllers "
                     L"that were granted scope unlock (ADR 0014).";
    SERVICE_DESCRIPTIONW d{desc};
    ::ChangeServiceConfig2W(existing.h, SERVICE_CONFIG_DESCRIPTION, &d);
    SC_ACTION actions[3] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 30000}};
    SERVICE_FAILURE_ACTIONSW fa{};
    fa.dwResetPeriod = 3600;
    fa.cActions = 3;
    fa.lpsaActions = actions;
    ::ChangeServiceConfig2W(existing.h, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);
    // Ctrl+Alt+Del from a service (SendSAS) needs SoftwareSASGeneration bit 1; the previous value is kept for uninstall.
    bool present = false;
    const DWORD prev = regGetDword(HKEY_LOCAL_MACHINE, kPolicyKey, L"SoftwareSASGeneration", present);
    bool savedPresent = false;
    regGetDword(HKEY_LOCAL_MACHINE, kOwnKey, L"SavedSoftwareSASGeneration", savedPresent);
    if (!savedPresent) regSetDwordAt(HKEY_LOCAL_MACHINE, kOwnKey, L"SavedSoftwareSASGeneration", present ? prev : 0xFFFFFFFF);
    if (!present || !(prev & 1)) {
        if (regSetDwordAt(HKEY_LOCAL_MACHINE, kPolicyKey, L"SoftwareSASGeneration", (present ? prev : 0) | 1))
            out("Policy: SoftwareSASGeneration = " + std::to_string((present ? prev : 0) | 1) +
                " (services may send Ctrl+Alt+Del; restored by --uninstall-service)\n");
        else
            out("warning: cannot set the SoftwareSASGeneration policy: Ctrl+Alt+Del will not work\n");
    }
    runQuiet(L"advfirewall firewall delete rule name=\"" + std::wstring(kFirewallRule) + L"\"");
    if (runQuiet(L"advfirewall firewall add rule name=\"" + std::wstring(kFirewallRule) + L"\" dir=in action=allow program=\"" +
                 exe.wstring() + L"\" enable=yes profile=any") != 0)
        out("warning: cannot add the Windows Firewall rule \"RemoteWM Host Service\"\n");
    out("Installed the RemoteWM Host Service (" + toUtf8(exe.wstring()) + ", LocalSystem, automatic start).\n");
    out("State: " + toUtf8(data.wstring()) + " (SYSTEM and Administrators only). Enrol controllers with an elevated\n"
        "  remotewm-host.exe --enrol --machine --scopes health,seamless,stream,unlock\n");
    if (o.start) {
        if (::StartServiceW(existing.h, 0, nullptr) || ::GetLastError() == ERROR_SERVICE_ALREADY_RUNNING) {
            waitForState(existing.h, SERVICE_RUNNING, 15000);
            out("Started. Per-user remotewm-host instances switch to attached mode within a few seconds.\n");
        } else {
            out("warning: the service did not start (error " + std::to_string(::GetLastError()) + ")\n");
        }
    }
    return 0;
}

int uninstallService(bool purge, const OutFn& out) {
    ScHandle scm{::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    if (!scm.h) {
        out("remotewm-host: --uninstall-service needs an administrator (elevated) prompt\n");
        return 1;
    }
    ScHandle svc{::OpenServiceW(scm.h, kServiceName, SERVICE_ALL_ACCESS)};
    if (svc.h) {
        if (!stopService(svc.h)) out("warning: the service did not stop within 30 s\n");
        if (!::DeleteService(svc.h)) out("warning: DeleteService failed (error " + std::to_string(::GetLastError()) + ")\n");
    } else if (::GetLastError() == ERROR_ACCESS_DENIED) {
        out("remotewm-host: --uninstall-service needs an administrator (elevated) prompt\n");
        return 1;
    }
    runQuiet(L"advfirewall firewall delete rule name=\"" + std::wstring(kFirewallRule) + L"\"");
    bool savedPresent = false;
    const DWORD saved = regGetDword(HKEY_LOCAL_MACHINE, kOwnKey, L"SavedSoftwareSASGeneration", savedPresent);
    if (savedPresent) {
        if (saved == 0xFFFFFFFF) regDelete(HKEY_LOCAL_MACHINE, kPolicyKey, L"SoftwareSASGeneration");
        else regSetDwordAt(HKEY_LOCAL_MACHINE, kPolicyKey, L"SoftwareSASGeneration", saved);
        regDelete(HKEY_LOCAL_MACHINE, kOwnKey, L"SavedSoftwareSASGeneration");
        out("Policy: SoftwareSASGeneration restored\n");
    }
    std::error_code ec;
    const fs::path dir = machineInstallDir();
    if (selfPath().parent_path().lexically_normal() != dir.lexically_normal()) fs::remove_all(dir, ec);
    if (purge) fs::remove_all(machineDataDir(), ec);
    out("RemoteWM Host Service removed" + std::string(purge ? " (identity, enrolments, config and logs purged)" : "") + ".\n");
    return 0;
}

}  // namespace remotewm::host::win
