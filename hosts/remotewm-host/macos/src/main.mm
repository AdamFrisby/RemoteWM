// remotewm-host for macOS - RemoteWM endpoint host (ADR 0011 tier 1): the companion server side + the seamless agent in one
// per-user app bundle. Same verbs as remotewm-host.exe on Windows (../../README.md):
//
//   remotewm-host                          run (what the login item starts; normally via "RemoteWM Host.app")
//   remotewm-host --install [--port N] [--no-start]
//   remotewm-host --uninstall [--purge]
//   remotewm-host --enrol [--scopes health,seamless] [--ttl 600]
//   remotewm-host --list-controllers | --revoke FINGERPRINT | --fingerprint | --status | --permissions | --version | --help
//   Every command accepts --out FILE.
//   internal: --register-login-item / --unregister-login-item (SMAppService acts on the CALLING app bundle, so
//   --install runs the installed copy with these).
//
// Files: ~/Applications/RemoteWM Host.app (installed copy), ~/Library/Application Support/RemoteWM Host/config.json,
// .../state/ (identity key, enrolled controllers, pending codes, audit.log; files 0600 in a 0700 directory),
// ~/Library/Logs/RemoteWM Host/remotewm-host.log. Logs and audit are metadata only.
#import <AppKit/AppKit.h>
#import <ServiceManagement/ServiceManagement.h>
#import "update_signature.h"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <mutex>

#include "host_model.h"
#include "mac_backend.h"
#include "mac_util.h"
#include "remotewm/base/log.h"
#include "remotewm/host/companion_host.h"
#include "remotewm/host/engine.h"
#include "remotewm/host/net.h"
#include "state.h"

extern char** environ;

using namespace remotewm;
using namespace remotewm::host;
using namespace remotewm::host::mac;
namespace fs = std::filesystem;

@interface RemoteWMAppDelegate : NSObject <NSApplicationDelegate>
- (void)setOnQuit:(std::function<void()>)onQuit onReopen:(std::function<void()>)onReopen;
@end
@implementation RemoteWMAppDelegate {
    std::function<void()> _onQuit, _onReopen;
}
- (void)setOnQuit:(std::function<void()>)onQuit onReopen:(std::function<void()>)onReopen {
    _onQuit = std::move(onQuit);
    _onReopen = std::move(onReopen);
}
// "Quit" Apple event (logout, NSRunningApplication -terminate, Activity Monitor): stop the engine loop instead of
// letting AppKit exit() under it; main() then shuts the server down cleanly.
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    (void)sender;
    if (_onQuit) _onQuit();
    return NSTerminateCancel;
}
// The user opened RemoteWM Host.app again while it runs: show the permissions window (the status item is the UI).
- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    (void)flag;
    if (_onReopen) _onReopen();
    return NO;
}
@end

namespace {

std::string gOutFile;

void out(const std::string& text) {
    if (!gOutFile.empty()) {
        std::ofstream f(gOutFile, std::ios::app | std::ios::binary);
        f << text;
        return;
    }
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fflush(stdout);
}

int fail(const std::string& what) {
    out("remotewm-host: " + what + "\n");
    return 1;
}

std::int64_t unixMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

fs::path stateDir() { return dataDir() / "state"; }
fs::path configPath() { return dataDir() / "config.json"; }
fs::path installedExe() { return installedApp() / "Contents" / "MacOS" / "remotewm-host"; }

void setupFileLog() {
    std::error_code ec;
    fs::create_directories(logDir(), ec);
    static std::mutex m;
    static fs::path file = logDir() / "remotewm-host.log";
    log::setProcessName("remotewm-host");
    log::setSink([](log::Level, std::string_view, std::string_view, const std::string& line) {
        std::lock_guard lock(m);
        std::error_code e;
        if (fs::exists(file, e) && fs::file_size(file, e) > (5u << 20)) fs::rename(file, logDir() / "remotewm-host.log.1", e);
        std::ofstream f(file, std::ios::app | std::ios::binary);
        f << line << '\n';
    });
}

// ---- single instance: an flock on a file in the data directory (released by the kernel on exit / exec) ----
int lockInstance(bool& alreadyRunning) {
    alreadyRunning = false;
    std::error_code ec;
    fs::create_directories(dataDir(), ec);
    const int fd = ::open((dataDir() / "remotewm-host.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        alreadyRunning = true;
        ::close(fd);
        return -1;
    }
    return fd;
}

bool instanceRunning() {
    bool running = false;
    const int fd = lockInstance(running);
    if (fd >= 0) ::close(fd);
    return running;
}

std::vector<pid_t> otherInstancePids() {
    std::vector<pid_t> pids;
    const pid_t me = ::getpid();
    for (NSString* bid in @[ toNs(bundleId()), NSBundle.mainBundle.bundleIdentifier ?: @"" ]) {
        if (bid.length == 0) continue;
        for (NSRunningApplication* app in [NSRunningApplication runningApplicationsWithBundleIdentifier:bid])
            if (app.processIdentifier != me && std::find(pids.begin(), pids.end(), app.processIdentifier) == pids.end())
                pids.push_back(app.processIdentifier);
    }
    return pids;
}

// Asks running instances to quit ("quit" Apple event, then SIGTERM), waits, then forces what is left.
void stopInstances() {
    auto alive = [](pid_t p) { return ::kill(p, 0) == 0; };
    std::vector<pid_t> pids = otherInstancePids();
    for (pid_t p : pids) [[NSRunningApplication runningApplicationWithProcessIdentifier:p] terminate];
    for (int i = 0; i < 30 && std::any_of(pids.begin(), pids.end(), alive); ++i) ::usleep(100000);
    for (pid_t p : pids)
        if (alive(p)) ::kill(p, SIGTERM);
    for (int i = 0; i < 30 && std::any_of(pids.begin(), pids.end(), alive); ++i) ::usleep(100000);
    for (pid_t p : pids)
        if (alive(p)) [[NSRunningApplication runningApplicationWithProcessIdentifier:p] forceTerminate];
    for (int i = 0; i < 20 && instanceRunning(); ++i) ::usleep(100000);
}

int runChild(const fs::path& exe, const std::vector<std::string>& args) {
    std::vector<std::string> all{exe.string()};
    all.insert(all.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (auto& a : all) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    if (::posix_spawn(&pid, exe.c_str(), nullptr, nullptr, argv.data(), environ) != 0) return -1;
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// ---- login item ----
std::string loginItemStatusText() {
    if (@available(macOS 13.0, *)) {
        switch (SMAppService.mainAppService.status) {
            case SMAppServiceStatusEnabled: return "enabled";
            case SMAppServiceStatusRequiresApproval: return "requires approval (System Settings > General > Login Items)";
            case SMAppServiceStatusNotRegistered: return "not registered";
            case SMAppServiceStatusNotFound: return "not found";
        }
    }
    return "unknown";
}

// https://developer.apple.com/documentation/servicemanagement/smappservice/mainappservice (macOS 13+): registers the
// CALLING app as a login item; the user can switch it off in System Settings > General > Login Items.
int cmdRegisterLoginItem(bool on) {
    if (@available(macOS 13.0, *)) {
        NSError* e = nil;
        const BOOL ok = on ? [SMAppService.mainAppService registerAndReturnError:&e] : [SMAppService.mainAppService unregisterAndReturnError:&e];
        out(std::string("login item: ") + loginItemStatusText() + (ok ? "" : " (error " + std::to_string(e.code) + ": " + toStd(e.localizedDescription) + ")") + "\n");
        if (on) return ok || SMAppService.mainAppService.status == SMAppServiceStatusRequiresApproval ? 0 : 1;
        return ok ? 0 : 1;
    }
    return 1;
}

// Fallback when SMAppService refuses (e.g. an ad-hoc signed build): a per-user LaunchAgent that starts the installed
// executable at login in the Aqua (GUI) session. No administrator rights; removed by --uninstall.
bool writeLaunchAgent(const fs::path& exe) {
    NSDictionary* plist = @{
        @"Label" : toNs(bundleId()),
        @"ProgramArguments" : @[ toNs(exe.string()) ],
        @"RunAtLoad" : @YES,
        @"LimitLoadToSessionType" : @"Aqua",
        @"ProcessType" : @"Interactive",
    };
    std::error_code ec;
    fs::create_directories(launchAgentPlist().parent_path(), ec);
    NSError* e = nil;
    return [plist writeToURL:[NSURL fileURLWithPath:toNs(launchAgentPlist().string())] error:&e];
}

bool openApp(const fs::path& app) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block bool ok = false;
    NSWorkspaceOpenConfiguration* cfg = [NSWorkspaceOpenConfiguration configuration];
    cfg.activates = NO;
    [NSWorkspace.sharedWorkspace openApplicationAtURL:[NSURL fileURLWithPath:toNs(app.string()) isDirectory:YES]
                                        configuration:cfg
                                    completionHandler:^(NSRunningApplication* a, NSError* e) {
                                      ok = a != nil && e == nil;
                                      dispatch_semaphore_signal(done);
                                    }];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));
    return ok;
}

// ---- commands ----
int cmdInstall(int port, bool start) {
    const fs::path src = selfBundle(), dst = installedApp();
    if (src.empty()) return fail("--install must run from inside the app bundle: remotewm-host.app/Contents/MacOS/remotewm-host --install");
    std::error_code ec;
    NSURL* previous = fs::exists(dst, ec) ? [NSURL fileURLWithPath:toNs(dst.string()) isDirectory:YES] : nil;
    if (ec || !compatibleUpdate(previous, [NSURL fileURLWithPath:toNs(src.string()) isDirectory:YES]))
        return fail("Cannot verify this update against the installed signature. Rebuild with the original signing identity.");
    fs::create_directories(dst.parent_path(), ec);
    stopInstances();
    NSFileManager* fm = NSFileManager.defaultManager;
    if (fs::path(src).lexically_normal() != fs::path(dst).lexically_normal()) {
        NSURL* to = [NSURL fileURLWithPath:toNs(dst.string()) isDirectory:YES];
        [fm removeItemAtURL:to error:nil];
        NSError* e = nil;
        if (![fm copyItemAtURL:[NSURL fileURLWithPath:toNs(src.string()) isDirectory:YES] toURL:to error:&e])
            return fail("cannot copy to " + dst.string() + ": " + toStd(e.localizedDescription));
    }
    fs::create_directories(stateDir(), ec);
    fs::permissions(dataDir(), fs::perms::owner_all, fs::perm_options::replace, ec);
    fs::create_directories(logDir(), ec);
    if (port > 0) {
        std::ofstream cfg(configPath(), std::ios::binary | std::ios::trunc);
        cfg << "{\n  \"port\": " << port << "\n}\n";
    }
    out("Installed RemoteWM Host to " + dst.string() + "\n");
    if (runChild(installedExe(), {"--register-login-item"}) == 0) {
        std::error_code e2;
        fs::remove(launchAgentPlist(), e2);  // a previous fallback is no longer needed
    } else if (writeLaunchAgent(installedExe())) {
        out("login item: SMAppService refused (unsigned build?); using " + launchAgentPlist().string() + " instead\n");
    } else {
        out("warning: no login item could be registered; start RemoteWM Host.app yourself after logging in\n");
    }
    out("Port: " + std::to_string(port > 0 ? port : kDefaultHostPort) +
        " (TCP, mutually authenticated TLS). If the macOS firewall is on, allow incoming connections for RemoteWM Host when asked.\n");
    out("Permissions: RemoteWM Host asks for Screen Recording and Accessibility on first start (System Settings > Privacy & Security).\n");
    if (start) out(openApp(dst) ? "Started.\n" : "Could not start it now; it starts at the next login.\n");
    out("Next: \"" + installedExe().string() + "\" --enrol   prints a one-time code for the controller\n"
        "      (remotewm companion enrol <host>:<port> --code-stdin).\n");
    return 0;
}

int cmdUninstall(bool purge) {
    stopInstances();
    std::error_code ec;
    if (fs::exists(installedExe(), ec)) runChild(installedExe(), {"--unregister-login-item"});
    fs::remove(launchAgentPlist(), ec);
    [NSFileManager.defaultManager removeItemAtURL:[NSURL fileURLWithPath:toNs(installedApp().string()) isDirectory:YES] error:nil];
    if (purge) {
        fs::remove_all(dataDir(), ec);
        fs::remove_all(logDir(), ec);
    }
    out("RemoteWM Host uninstalled (login item and " + installedApp().string() + " removed).\n");
    out(purge ? "Identity, enrolled controllers, configuration and logs were removed too.\n"
              : "Identity, enrolled controllers, configuration and logs were kept in " + dataDir().string() +
                    " (use --uninstall --purge to remove them).\n");
    out(std::string("Privacy permissions stay listed in System Settings; remove them there or with\n"
                    "  tccutil reset ScreenCapture ") + bundleId() + "\n  tccutil reset Accessibility " + bundleId() + "\n");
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

void permissionsNote() {
    out("permissions (as seen by THIS process; when started from Terminal macOS checks Terminal's grants, the app's own\n"
        "grants show in the status item's Permissions window): " + describe(currentPermissions()) + "\n");
}

int cmdRun(char** argv) {
    bool running = false;
    const int lockFd = lockInstance(running);
    if (running) return 0;  // one per user
    setupFileLog();
    ::signal(SIGPIPE, SIG_IGN);
    net::init();
    log::info("host", "starting", {{"version", kHostVersion}, {"bundle", selfBundle().string()}});

    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];  // no Dock icon (LSUIElement as well)
    RemoteWMAppDelegate* delegate = [RemoteWMAppDelegate new];
    NSApp.delegate = delegate;
    [NSApp finishLaunching];

    HostServerConfig cfg;
    cfg.name = hostName();
    if (auto c = loadHostConfig(configPath().string())) {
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
    MacBackend backend;
    std::string err;
    if (!backend.init(err)) {
        log::error("host", "backend.init_failed", {{"error", err}});
        return 1;
    }
    [delegate setOnQuit:[&backend] { backend.requestQuit(); } onReopen:[&backend] { backend.showPermissionsWindow(); }];
    // SIGTERM (launchctl, kill, our own --uninstall): stop the loop cleanly on the main queue.
    ::signal(SIGTERM, SIG_IGN);
    dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    MacBackend* bp = &backend;
    dispatch_source_set_event_handler(term, ^{ bp->requestQuit(); });
    dispatch_resume(term);

    backend.setEnrolHandler([&store] {
        auto text = createCode(store, "health,seamless", 600);
        return text ? *text + "\nOn the controller: remotewm companion enrol <this Mac>:<port> --code-stdin" : "Error: " + text.error().message;
    });
    AgentEngine engine(backend);
    HostCompanionServer server(cfg, store, [&engine](SocketHandle s, const std::string& name) {
        engine.addController(s, name);
        return true;
    });
    auto port = server.start();
    if (!port) {
        log::error("host", "server.start_failed", {{"error", port.error().message}});
        return 1;
    }
    log::info("host", "running", {{"port", *port}, {"fingerprint", store.fingerprint().substr(0, 16)}});
    engine.run();
    server.stop();
    dispatch_source_cancel(term);
    const bool restart = backend.restartRequested();
    log::info("host", "stopped", {{"restart", restart}});
    if (restart) {
        // Capabilities (and Screen Recording) are read at start: a fresh image picks up changed permissions.
        if (lockFd >= 0) ::close(lockFd);
        ::execv(selfExecutable().c_str(), argv);
        log::error("host", "restart.failed", {{"errno", errno}});
        return 1;
    }
    if (lockFd >= 0) ::close(lockFd);
    return 0;
}

int usage() {
    out("remotewm-host " + std::string(kHostVersion) + " - RemoteWM endpoint host (companion + seamless agent) for macOS\n"
        "  remotewm-host                              run (normally started at login by RemoteWM Host.app)\n"
        "  remotewm-host --install [--port N] [--no-start]\n"
        "                                        per-user install to ~/Applications/RemoteWM Host.app + login item\n"
        "  remotewm-host --uninstall [--purge]        remove it (--purge: also identity, controllers, config, logs)\n"
        "  remotewm-host --enrol [--scopes health,seamless] [--ttl 600]\n"
        "                                        print a one-time enrolment code for a controller\n"
        "  remotewm-host --list-controllers | --revoke FINGERPRINT | --fingerprint | --status | --permissions\n"
        "  --out FILE                            write command output to FILE\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        std::vector<std::string> args;
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        const CommandLine cl = parseCommandLine(args);
        gOutFile = cl.outFile;
        if (!cl.error.empty()) {
            out("remotewm-host: " + cl.error + "\n");
            return usage();
        }
        const std::string& cmd = cl.command;
        if (cmd.empty()) return cmdRun(argv);
        if (cmd == "--help") {
            usage();
            return 0;
        }
        if (cmd == "--version") {
            out(std::string("remotewm-host ") + kHostVersion + "\n");
            return 0;
        }
        net::init();
        if (cmd == "--install") return cmdInstall(cl.port, cl.start);
        if (cmd == "--uninstall") return cmdUninstall(cl.purge);
        if (cmd == "--register-login-item") return cmdRegisterLoginItem(true);
        if (cmd == "--unregister-login-item") return cmdRegisterLoginItem(false);
        if (cmd == "--enrol") return cmdEnrol(cl.scopes, cl.ttl);
        if (cmd == "--permissions") {
            permissionsNote();
            return 0;
        }
        companion::StateStore store(stateDir(), hostScopeImplemented);
        if (auto s = store.init(hostName()); !s) return fail(s.error().message);
        if (cmd == "--fingerprint") {
            out(store.fingerprint() + "\n");
            return 0;
        }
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
            if (auto s = store.revokeController(cl.positional); !s) return fail(s.error().message);
            out("revoked\n");
            return 0;
        }
        if (cmd == "--status") {
            out(std::string("running: ") + (instanceRunning() ? "yes" : "no") + "\n");
            std::error_code ec;
            out("installed: " + (fs::exists(installedExe(), ec) ? "yes, " + installedApp().string() : std::string("no")) + "\n");
            out("login item: " + loginItemStatusText() + (fs::exists(launchAgentPlist(), ec) ? " (LaunchAgent fallback present)" : "") + "\n");
            out("data: " + dataDir().string() + "\nlogs: " + logDir().string() + "\nfingerprint: " + store.fingerprint() + "\n");
            auto all = store.controllers();
            out("enrolled controllers: " + std::to_string(all ? all->size() : 0) + "\n");
            permissionsNote();
            return 0;
        }
        return usage();
    }
}
