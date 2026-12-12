// remotewm-host.exe - RemoteWM endpoint host for Windows (ADR 0011 tier 1): the companion server side + the seamless agent
// in one per-user program. See hosts/remotewm-host/README.md.
//
//   remotewm-host.exe                     run (the default; what the logon autostart entry starts)
//   remotewm-host.exe --install [--port N] [--no-start]
//   remotewm-host.exe --uninstall [--purge]
//   remotewm-host.exe --enrol [--scopes health,seamless,stream] [--ttl 600]
//   remotewm-host.exe --list-controllers | --revoke FINGERPRINT | --fingerprint | --status | --version | --help
//   remotewm-host.exe --install-service [--port N] [--import DIR] [--no-start] | --uninstall-service [--purge]
//                                         (administrator; ADR 0014: the optional RemoteWM Host Service)
//   --machine                             enrol / list / revoke / fingerprint on the service's state (administrator)
//   Every command accepts --out FILE (write the output there instead of the console).
//
// Files: %LOCALAPPDATA%\Programs\RemoteWM Host\remotewm-host.exe (installed copy), %LOCALAPPDATA%\RemoteWM Host\config.json,
// ...\state\ (identity key, enrolled controllers, pending codes, audit.log), ...\logs\remotewm-host.log.
// Logs and audit are metadata only: never codes, keys, window titles or keystrokes.
#include "win_util.h"

#include <objbase.h>
#include <ole2.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <thread>

#include "remotewm/base/legacy_paths.h"
#include "remotewm/base/log.h"
#include "remotewm/host/companion_host.h"
#include "remotewm/host/engine.h"
#include "remotewm/host/net.h"
#include "agent_pipe.h"
#include "service_win.h"
#include "state.h"
#include "win_backend.h"
#ifdef REMOTEWM_HOST_STREAM
#include "stream_win.h"
#endif

using namespace remotewm;
using namespace remotewm::host;
using namespace remotewm::host::win;
namespace fs = std::filesystem;

namespace {

const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kRunValue = L"RemoteWM Host";
const wchar_t* kUninstallKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\RemoteWMHost";
// Before the RemoteWM rename the host was "RWS Host" (rws-host.exe). Its data directory moves over once and its
// autostart entry, Apps entry and program folder are removed by --install (see migrateLegacyInstall()).
const wchar_t* kLegacyRunValue = L"RWS Host";
const wchar_t* kLegacyUninstallKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\RWSHost";
const wchar_t* kLegacyExe = L"rws-host.exe";
const wchar_t* kLegacyTrayClass = L"RWSHostTrayWindow";

// ---- output for CLI commands (a GUI-subsystem program has no console of its own) ----
std::wstring gOutFile;
bool gConsoleTried = false;

void out(const std::string& text) {
    if (!gOutFile.empty()) {
        std::ofstream f(fs::path(gOutFile), std::ios::app | std::ios::binary);
        f << text;
        return;
    }
    HANDLE h = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if ((h == nullptr || h == INVALID_HANDLE_VALUE) && !gConsoleTried) {
        gConsoleTried = true;
        if (::AttachConsole(ATTACH_PARENT_PROCESS)) h = ::GetStdHandle(STD_OUTPUT_HANDLE);
        if (h == nullptr || h == INVALID_HANDLE_VALUE)
            h = ::CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) ::SetStdHandle(STD_OUTPUT_HANDLE, h);
    }
    if (h == nullptr || h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0, written = 0;
    if (::GetConsoleMode(h, &mode)) {
        const std::wstring w = toWide(text);
        ::WriteConsoleW(h, w.data(), static_cast<DWORD>(w.size()), &written, nullptr);
    } else {
        ::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    }
}

int fail(const std::string& what) {
    out("remotewm-host: " + what + "\n");
    return 1;
}

std::int64_t unixMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

bool gMachine = false;  // --machine: the RemoteWM Host Service's state in %ProgramData% (ADR 0014)
fs::path stateDir() { return (gMachine ? machineDataDir() : dataDir()) / L"state"; }
fs::path logDir() { return dataDir() / L"logs"; }
fs::path configPath() { return dataDir() / L"config.json"; }

// ---- logging: JSON lines to %LOCALAPPDATA%\RemoteWM Host\logs\remotewm-host.log, rotated at 5 MiB ----
void setupFileLog() { win::setupFileLog(logDir(), L"remotewm-host.log", "remotewm-host"); }

// ---- running instances ----
std::vector<DWORD> otherInstances(const wchar_t* exeName = L"remotewm-host.exe") {
    std::vector<DWORD> pids;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    const DWORD me = ::GetCurrentProcessId();
    for (BOOL ok = ::Process32FirstW(snap, &pe); ok; ok = ::Process32NextW(snap, &pe))
        if (pe.th32ProcessID != me && _wcsicmp(pe.szExeFile, exeName) == 0) pids.push_back(pe.th32ProcessID);
    ::CloseHandle(snap);
    return pids;
}

// Asks running instances of this user to quit (tray window WM_CLOSE in this session), then terminates what is
// left of them (other sessions of the same user; a process of another user cannot be opened).
void stopInstances(const wchar_t* exeName = L"remotewm-host.exe", const wchar_t* trayClass = L"RemoteWMHostTrayWindow") {
    HWND w = nullptr;
    while ((w = ::FindWindowExW(nullptr, w, trayClass, nullptr)) != nullptr) ::PostMessageW(w, WM_CLOSE, 0, 0);
    for (int i = 0; i < 30 && !otherInstances(exeName).empty(); ++i) ::Sleep(100);
    for (DWORD pid : otherInstances(exeName)) {
        HANDLE p = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!p) continue;
        ::TerminateProcess(p, 0);
        ::WaitForSingleObject(p, 3000);
        ::CloseHandle(p);
    }
}

bool interactiveSession() {
    HWINSTA ws = ::GetProcessWindowStation();
    wchar_t name[256] = {};
    DWORD n = 0;
    return ws && ::GetUserObjectInformationW(ws, UOI_NAME, name, sizeof name, &n) && _wcsicmp(name, L"WinSta0") == 0;
}

bool regSetString(HKEY key, const wchar_t* name, const std::wstring& value) {
    return ::RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) ==
           ERROR_SUCCESS;
}
bool regSetDword(HKEY key, const wchar_t* name, DWORD value) {
    return ::RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof value) == ERROR_SUCCESS;
}

bool startDetached(const fs::path& exe) {
    std::wstring cmd = L"\"" + exe.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr,
                          exe.parent_path().c_str(), &si, &pi))
        return false;
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return true;
}

// ---- migration from "RWS Host" (before the RemoteWM rename) ----
// Moves %LOCALAPPDATA%\\RWS Host (identity key, enrolled controllers, config, logs) to dataDir() once, so existing
// enrolments survive. A running rws-host.exe keeps its log open, so it is stopped first.
void migrateLegacyData() {
    std::error_code ec;
    if (!fs::exists(legacyDataDir(), ec) || fs::exists(dataDir(), ec)) return;
    stopInstances(kLegacyExe, kLegacyTrayClass);
    const auto r = migrateLegacyPath(legacyDataDir(), dataDir());
    if (r.outcome == LegacyMove::Failed) out("warning: cannot move " + toUtf8(legacyDataDir().wstring()) + ": " + r.error + "\n");
}

// Removes the old installation's autostart entry, Apps entry and program folder (its data was moved above).
void migrateLegacyInstall() {
    stopInstances(kLegacyExe, kLegacyTrayClass);
    HKEY run = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &run) == ERROR_SUCCESS) {
        ::RegDeleteValueW(run, kLegacyRunValue);
        ::RegCloseKey(run);
    }
    ::RegDeleteTreeW(HKEY_CURRENT_USER, kLegacyUninstallKey);
    std::error_code ec;
    if (fs::exists(legacyInstallDir(), ec)) {
        fs::remove_all(legacyInstallDir(), ec);
        out(ec ? "warning: cannot remove the old program folder " + toUtf8(legacyInstallDir().wstring()) + "\n"
               : "Removed the previous installation (RWS Host) from " + toUtf8(legacyInstallDir().wstring()) + "\n");
    }
}

// ---- commands ----
int cmdInstall(int port, bool start) {
    const fs::path src = selfPath(), dir = installDir(), dst = dir / L"remotewm-host.exe";
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return fail("cannot create " + toUtf8(dir.wstring()));
    stopInstances();  // an older copy may be running from the install location
    migrateLegacyInstall();
    if (fs::path(src).lexically_normal() != fs::path(dst).lexically_normal()) {
        if (!::CopyFileW(src.c_str(), dst.c_str(), FALSE)) return fail("cannot copy to " + toUtf8(dst.wstring()) + " (error " + std::to_string(::GetLastError()) + ")");
    }
    fs::create_directories(stateDir(), ec);
    fs::create_directories(logDir(), ec);
    if (port > 0) {
        std::ofstream cfg(configPath(), std::ios::binary | std::ios::trunc);
        cfg << "{\n  \"port\": " << port << "\n}\n";
    }
    HKEY run = nullptr;
    if (::RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &run, nullptr) != ERROR_SUCCESS ||
        !regSetString(run, kRunValue, L"\"" + dst.wstring() + L"\"")) {
        if (run) ::RegCloseKey(run);
        return fail("cannot register the logon autostart entry");
    }
    ::RegCloseKey(run);
    HKEY un = nullptr;
    if (::RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &un, nullptr) == ERROR_SUCCESS) {
        regSetString(un, L"DisplayName", L"RemoteWM Host");
        regSetString(un, L"DisplayVersion", toWide(kHostVersion));
        regSetString(un, L"Publisher", L"RemoteWM");
        regSetString(un, L"InstallLocation", dir.wstring());
        regSetString(un, L"DisplayIcon", dst.wstring());
        regSetString(un, L"UninstallString", L"\"" + dst.wstring() + L"\" --uninstall");
        regSetString(un, L"QuietUninstallString", L"\"" + dst.wstring() + L"\" --uninstall");
        SYSTEMTIME st;
        ::GetLocalTime(&st);
        wchar_t date[16];
        swprintf(date, 16, L"%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
        regSetString(un, L"InstallDate", date);
        regSetDword(un, L"NoModify", 1);
        regSetDword(un, L"NoRepair", 1);
        regSetDword(un, L"EstimatedSize", static_cast<DWORD>(fs::file_size(dst, ec) / 1024));
        ::RegCloseKey(un);
    }
    out("Installed RemoteWM Host to " + toUtf8(dst.wstring()) + "\n");
    out("Autostart: HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run\\RemoteWM Host (starts at logon in your desktop session)\n");
    out("Uninstall: Settings > Apps, or \"" + toUtf8(dst.wstring()) + "\" --uninstall\n");
    out("Port: " + std::to_string(port > 0 ? port : kDefaultHostPort) +
        " (TCP, mutually authenticated TLS). Windows Firewall must allow inbound connections to this program;\n"
        "an administrator can run once:\n  New-NetFirewallRule -DisplayName \"RemoteWM Host\" -Direction Inbound -Action Allow -Program \"" +
        toUtf8(dst.wstring()) + "\"\n");
    if (start) {
        if (interactiveSession()) out(startDetached(dst) ? "Started.\n" : "Could not start it now; it starts at the next logon.\n");
        else out("Not started: this is not an interactive desktop session. It starts at the next logon of this user.\n");
    }
    out("Next: remotewm-host.exe --enrol   prints a one-time code for the controller (remotewm companion enrol <host>:<port> --code-stdin).\n");
    return 0;
}

int cmdUninstall(bool purge) {
    stopInstances();
    HKEY run = nullptr;
    LSTATUS rc = ::RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &run);
    if (rc == ERROR_SUCCESS) {
        rc = ::RegDeleteValueW(run, kRunValue);
        ::RegCloseKey(run);
    }
    if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) out("warning: cannot remove the autostart entry (error " + std::to_string(rc) + ")\n");
    rc = ::RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallKey);
    if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) out("warning: cannot remove the Apps entry (error " + std::to_string(rc) + ")\n");
    const fs::path dir = installDir();
    std::error_code ec;
    if (purge) fs::remove_all(dataDir(), ec);
    const bool runningFromInstall = selfPath().parent_path().lexically_normal() == dir.lexically_normal();
    if (runningFromInstall) {
        // A running program cannot delete itself: a hidden cmd.exe removes the folder once we have exited.
        wchar_t sys[MAX_PATH];
        ::GetSystemDirectoryW(sys, MAX_PATH);
        const fs::path cmdExe = fs::path(sys) / L"cmd.exe";
        std::wstring cmd = L"\"" + cmdExe.wstring() + L"\" /c ping -n 3 127.0.0.1 >nul & rmdir /s /q \"" + dir.wstring() + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (::CreateProcessW(cmdExe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si, &pi)) {
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
        }
    } else {
        fs::remove_all(dir, ec);
    }
    out("RemoteWM Host uninstalled (autostart and Apps entry removed, program folder " + toUtf8(dir.wstring()) + " removed).\n");
    out(purge ? "Identity, enrolled controllers, configuration and logs were removed too.\n"
              : "Identity, enrolled controllers, configuration and logs were kept in " + toUtf8(dataDir().wstring()) +
                    " (use --uninstall --purge to remove them).\n");
    return 0;
}

std::string hostName() { return ("remotewm-host " + computerName()).substr(0, 64); }

Result<std::string> createCode(companion::StateStore& store, const std::string& scopesArg, long ttl) {
    auto scopes = companion::parseScopeList(scopesArg);
    if (!scopes) return std::unexpected(scopes.error());
    auto code = store.createEnrolmentCode(*scopes, std::chrono::seconds(ttl), unixMs());
    if (!code) return std::unexpected(code.error());
    std::string granted;
    for (int s : *scopes) granted += (granted.empty() ? "" : ",") + std::string(companion::scopeName(s));
    return "Enrolment code (one-time, valid " + std::to_string(ttl) + " s): " + *code + "\nHost fingerprint: " + store.fingerprint() +
           "\nScopes: " + granted + "\n";
}

int cmdEnrol(const std::string& scopes, long ttl) {
    companion::StateStore store(stateDir(), hostScopeImplemented);
    if (auto s = store.init(hostName()); !s) return fail(s.error().message);
    auto text = createCode(store, scopes, ttl);
    if (!text) return fail(text.error().message);
    out(*text);
    return 0;
}

int cmdRun() {
    HANDLE single = ::CreateMutexW(nullptr, TRUE, L"Local\\RemoteWMHost.Instance");
    if (single && ::GetLastError() == ERROR_ALREADY_EXISTS) return 0;  // one per session
    setupFileLog();
    // Physical pixels everywhere (window rects, capture, SendInput).
    using SetCtx = BOOL(WINAPI*)(HANDLE);
    if (auto fn = reinterpret_cast<SetCtx>(reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))))
        fn(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-4)));  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    if (FAILED(::OleInitialize(nullptr))) {
        log::error("host", "ole.init_failed");
        return 1;
    }
    net::init();
    log::info("host", "starting", {{"version", kHostVersion}, {"interactive", interactiveSession()}});

    HostServerConfig cfg;
    cfg.name = hostName();
    if (auto c = loadHostConfig(toUtf8(configPath().wstring()))) {
        cfg = *c;
        if (cfg.name == "remotewm-host") cfg.name = hostName();
    } else if (c.error().code != ErrorCode::NotFound) {
        log::error("host", "config.invalid", {{"error", c.error().message}});
        return 1;
    }
    companion::StateStore store(stateDir(), hostScopeImplemented);
    if (auto s = store.init(cfg.name); !s) {
        log::error("host", "state.init_failed", {{"error", s.error().message}});
        return 1;
    }
    WinBackend backend;
    std::string err;
    if (!backend.init(err)) {
        log::error("host", "backend.init_failed", {{"error", err}});
        return 1;
    }
    // ADR 0014: with the RemoteWM Host Service running, this per-user host is "attached": the service owns the
    // network listener, identity and enrolments; this process serves only its seamless engine, on a named pipe that
    // the service verifies (agent_pipe.h). Enrolment then needs an administrator (--enrol --machine).
    const bool attached = hostServiceRunning();
    backend.setEnrolHandler([&store, attached] {
        if (attached)
            return std::string("This computer's RemoteWM Host Service owns enrolment.\nAn administrator runs: remotewm-host.exe --enrol --machine "
                               "[--scopes health,seamless,stream,unlock]");
        auto text = createCode(store, "health,seamless,stream", 600);
        return text ? *text + "\nOn the controller: remotewm companion enrol <this computer>:<port> --code-stdin" : "Error: " + text.error().message;
    });
    AgentEngine engine(backend);
    HostCompanionServer server(cfg, store, [&engine](SocketHandle s, const std::string& name) {
        engine.addController(s, name);
        return true;
    });
    AgentPipeServer pipe([&engine](SocketHandle s, const std::string& name) {
        engine.addController(s, name);
        return true;
    });
    if (attached) {
        std::string why;
        if (!pipe.start(why)) {
            log::error("host", "pipe.start_failed", {{"error", why}});
            return 1;
        }
        log::info("host", "running_attached", {{"note", "the RemoteWM Host Service owns the listener"}});
    } else {
#ifdef REMOTEWM_HOST_STREAM
        // RemoteWM native stream (ADR 0013): in-process DXGI sender; a controller that loses scope stream is cut off.
        if (cfg.stream.enabled)
            server.setStreamService(win::makeWinStreamService(cfg.stream, [&store](const std::string& fp) {
                auto c = store.findController(fp);
                return c && c->has(13);
            }));
#endif
        auto port = server.start();
        if (!port) {
            log::error("host", "server.start_failed", {{"error", port.error().message}});
            return 1;
        }
        if (cfg.listenAddress == "0.0.0.0") backend.setDiscoveryPort(*port);
        log::info("host", "running", {{"port", *port}, {"fingerprint", store.fingerprint().substr(0, 16)}});
    }
    // The service can be installed or removed while this runs: switch modes by starting afresh.
    std::atomic<bool> modeChanged{false}, quitWatch{false};
    std::thread watch([&] {
        for (int i = 0; !quitWatch; ++i) {
            ::Sleep(250);
            if (i % 20 == 19 && hostServiceRunning() != attached) {
                log::info("host", "mode_change", {{"attached", !attached}});
                modeChanged = true;
                backend.requestQuit();
                break;
            }
        }
    });
    engine.run();
    quitWatch = true;
    watch.join();
    if (attached) pipe.stop();
    else server.stop();
    log::info("host", "stopped");
    ::OleUninitialize();
    if (single) ::CloseHandle(single);
    if (modeChanged) startDetached(selfPath());
    return 0;
}

int usage() {
    out("remotewm-host " + std::string(kHostVersion) + " - RemoteWM endpoint host (companion + seamless agent) for Windows\n"
        "  remotewm-host.exe                          run (normally started at logon)\n"
        "  remotewm-host.exe --install [--port N] [--no-start]\n"
        "                                        per-user install to %LOCALAPPDATA%\\Programs\\RemoteWM Host + logon autostart\n"
        "  remotewm-host.exe --uninstall [--purge]    remove it (--purge: also identity, controllers, config, logs)\n"
        "  remotewm-host.exe --enrol [--scopes health,seamless,stream] [--ttl 600]\n"
        "                                        print a one-time enrolment code for a controller\n"
        "  remotewm-host.exe --list-controllers | --revoke FINGERPRINT | --fingerprint | --status\n"
        "  remotewm-host.exe --install-service [--port N] [--import DIR] [--no-start]\n"
        "                                        (administrator) the optional RemoteWM Host Service: reachable before\n"
        "                                        sign-in, lock / sign-in screen and UAC through the stream (scope unlock)\n"
        "  remotewm-host.exe --uninstall-service [--purge]\n"
        "  --machine                             enrol / list / revoke / fingerprint on the service's state\n"
        "  --out FILE                            write command output to FILE\n");
    return 2;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* wargv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(toUtf8(wargv[i]));
    ::LocalFree(wargv);
    std::string cmd, scopes = "health,seamless,stream", positional, importDir;
    long ttl = 600;
    int port = 0;
    bool start = true, purge = false;
    std::uintptr_t ctlIn = 0, ctlOut = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto next = [&]() -> std::string { return i + 1 < args.size() ? args[++i] : std::string(); };
        if (a == "--out") gOutFile = toWide(next());
        else if (a == "--scopes") scopes = next();
        else if (a == "--ttl") ttl = std::strtol(next().c_str(), nullptr, 10);
        else if (a == "--port") port = std::atoi(next().c_str());
        else if (a == "--no-start") start = false;
        else if (a == "--purge") purge = true;
        else if (a == "--machine") gMachine = true;
        else if (a == "--import") importDir = next();
        else if (a == "--ctl-in") ctlIn = std::strtoull(next().c_str(), nullptr, 10);
        else if (a == "--ctl-out") ctlOut = std::strtoull(next().c_str(), nullptr, 10);
        else if (a.starts_with("--") && cmd.empty()) cmd = a;
        else if (!a.starts_with("--") && positional.empty()) positional = a;
        else return usage();
    }
    if (port < 0 || port > 65535) return usage();
    if (cmd.empty() || cmd == "--run") {
        migrateLegacyData();
        return cmdRun();
    }
    // ADR 0014: the service control manager's entry, and the service's helper in the console session.
    if (cmd == "--service") return runServiceDispatcher();
#ifdef REMOTEWM_HOST_STREAM
    if (cmd == "--stream-helper") {
        if (!ctlIn || !ctlOut) return usage();
        return runStreamHelper(reinterpret_cast<HANDLE>(ctlIn), reinterpret_cast<HANDLE>(ctlOut));
    }
#endif
    if (cmd == "--install-service") {
        ServiceInstallOptions o;
        o.port = port;
        o.importDir = toWide(importDir);
        o.start = start;
        return installService(o, out);
    }
    if (cmd == "--uninstall-service") return uninstallService(purge, out);
    if (cmd == "--help" || cmd == "-h") { usage(); return 0; }
    if (cmd == "--version") { out(std::string("remotewm-host ") + kHostVersion + "\n"); return 0; }
    migrateLegacyData();
    net::init();
    if (cmd == "--install") return cmdInstall(port, start);
    if (cmd == "--uninstall") return cmdUninstall(purge);
    if (cmd == "--enrol") return cmdEnrol(scopes, ttl);
    companion::StateStore store(stateDir(), hostScopeImplemented);
    if (auto s = store.init(hostName()); !s) return fail(s.error().message);
    if (cmd == "--fingerprint") { out(store.fingerprint() + "\n"); return 0; }
    if (cmd == "--list-controllers") {
        auto all = store.controllers();
        if (!all) return fail(all.error().message);
        for (const auto& c : *all) {
            std::string sc;
            for (int s : c.scopes) sc += (sc.empty() ? "" : ",") + std::string(companion::scopeName(s));
            out(c.fingerprint + "  " + c.name + "  " + sc + "\n");
        }
        return 0;
    }
    if (cmd == "--revoke") {
        if (auto s = store.revokeController(positional); !s) return fail(s.error().message);
        out("revoked\n");
        return 0;
    }
    if (cmd == "--status") {
        const auto pids = otherInstances();
        out(std::string("running: ") + (pids.empty() ? "no" : "yes (pid " + std::to_string(pids.front()) + ")") + "\n");
        out("installed: " + std::string(fs::exists(installDir() / L"remotewm-host.exe") ? "yes, " + toUtf8(installDir().wstring()) : "no") + "\n");
        out("data: " + toUtf8(dataDir().wstring()) + "\nfingerprint: " + store.fingerprint() + "\n");
        auto all = store.controllers();
        out("enrolled controllers: " + std::to_string(all ? all->size() : 0) + "\n");
        return 0;
    }
    return usage();
}
