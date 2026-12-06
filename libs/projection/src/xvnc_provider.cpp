#include "remotewm/projection/xvnc_provider.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>

#include "remotewm/base/log.h"
#include "remotewm/base/posix.h"

namespace remotewm::projection {

namespace {
using SteadyClock = std::chrono::steady_clock;

bool randomBytes(void* out, std::size_t n) {
    return remotewm::posix::randomBytes(out, n);
}

// 8 characters is the VncAuth maximum; uniform over 64 symbols (48 bits). The service is
// loopback-only and the password is single-use, rotated on every attach/detach.
std::optional<std::string> randomVncPassword() {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    unsigned char raw[8];
    if (!randomBytes(raw, sizeof raw))
        return std::nullopt;
    std::string s(8, '\0');
    for (int i = 0; i < 8; ++i)
        s[i] = kAlphabet[raw[i] & 63];
    ::explicit_bzero(raw, sizeof raw);
    return s;
}

bool writeAll(int fd, const void* data, std::size_t n) {
    const char* p = static_cast<const char*>(data);
    while (n > 0) {
        const ssize_t w = ::write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        p += w;
        n -= static_cast<std::size_t>(w);
    }
    return true;
}

// Create-or-replace a 0600 file atomically (tmp + rename), never following symlinks.
Status writeSecretFile(const std::string& path, std::string_view bytes) {
    const std::string tmp = path + ".tmp";
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return fail(ErrorCode::IoError, "cannot create secret file");
    const bool ok = writeAll(fd, bytes.data(), bytes.size()) && ::fchmod(fd, 0600) == 0;
    ::close(fd);
    if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return fail(ErrorCode::IoError, "cannot write secret file");
    }
    return {};
}

std::vector<char*> toArgv(std::vector<std::string>& args) {
    std::vector<char*> v;
    for (auto& a : args)
        v.push_back(a.data());
    v.push_back(nullptr);
    return v;
}

// Environment for a child, built BEFORE fork(): the companion is multi-threaded, so nothing that
// allocates (setenv) may run between fork and exec.
struct ChildEnv {
    std::vector<std::string> storage;
    std::vector<char*> envp;
    ChildEnv(const std::vector<std::pair<std::string, std::string>>& set, const std::vector<std::string>& unset) {
        for (char** e = environ; e && *e; ++e) {
            const std::string_view entry(*e);
            const std::string_view key = entry.substr(0, entry.find('='));
            const bool replaced = std::ranges::any_of(set, [&](const auto& kv) { return kv.first == key; }) ||
                                  std::ranges::find(unset, key) != unset.end();
            if (!replaced)
                storage.emplace_back(entry);
        }
        for (const auto& [k, v] : set)
            storage.push_back(k + "=" + v);
        for (auto& e : storage)
            envp.push_back(e.data());
        envp.push_back(nullptr);
    }
};

// Children must not inherit the service's blocked signals (it blocks SIGINT/SIGTERM for sigwait):
// a session started with SIGTERM blocked could never be terminated politely.
void resetChildSignals() {
    sigset_t none;
    sigemptyset(&none);
    ::sigprocmask(SIG_SETMASK, &none, nullptr);
}

// Runs a short helper, feeding `input` on stdin and capturing up to 4 KiB of stdout.
Result<std::string> runHelper(std::vector<std::string> args, std::string_view input,
                              const std::vector<std::pair<std::string, std::string>>& env,
                              std::chrono::milliseconds timeout) {
    int in[2], out[2];
    if (remotewm::posix::pipe(in) != 0)
        return fail(ErrorCode::IoError, "pipe failed");
    if (remotewm::posix::pipe(out) != 0) {
        ::close(in[0]);
        ::close(in[1]);
        return fail(ErrorCode::IoError, "pipe failed");
    }
    auto argv = toArgv(args);
    ChildEnv childEnv(env, {});
    const pid_t pid = ::fork();
    if (pid < 0) {
        for (int fd : {in[0], in[1], out[0], out[1]})
            ::close(fd);
        return fail(ErrorCode::IoError, "fork failed");
    }
    if (pid == 0) {
        resetChildSignals();
        ::dup2(in[0], STDIN_FILENO);
        ::dup2(out[1], STDOUT_FILENO);
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0)
            ::dup2(devnull, STDERR_FILENO);
        ::execvpe(argv[0], argv.data(), childEnv.envp.data());
        ::_exit(127);
    }
    ::close(in[0]);
    ::close(out[1]);
    (void)writeAll(in[1], input.data(), input.size());
    ::close(in[1]);
    std::string captured;
    const auto deadline = SteadyClock::now() + timeout;
    bool timedOut = false;
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - SteadyClock::now()).count();
        if (left <= 0) {
            timedOut = true;
            break;
        }
        pollfd pfd{out[0], POLLIN, 0};
        const int pr = ::poll(&pfd, 1, static_cast<int>(left));
        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0) {
            timedOut = true;
            break;
        }
        char buf[512];
        const ssize_t n = ::read(out[0], buf, sizeof buf);
        if (n <= 0)
            break;
        if (captured.size() < 4096)
            captured.append(buf, static_cast<std::size_t>(n));
    }
    ::close(out[0]);
    if (timedOut)
        ::kill(pid, SIGKILL);
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    if (timedOut)
        return fail(ErrorCode::Timeout, "helper timed out");
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
        return fail(WIFEXITED(st) && WEXITSTATUS(st) == 127 ? ErrorCode::Unavailable : ErrorCode::IoError,
                    "helper '" + args[0] + "' failed");
    return captured;
}

Result<std::uint16_t> pickLoopbackPort() {
    const int fd = remotewm::posix::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return fail(ErrorCode::IoError, "socket failed");
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
        ::close(fd);
        return fail(ErrorCode::IoError, "cannot reserve a loopback port");
    }
    ::close(fd);
    return ntohs(a.sin_port);
}

// True when something speaking RFB answers on 127.0.0.1:port.
bool rfbAnswers(std::uint16_t port) {
    const int fd = remotewm::posix::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    bool ok = false;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
        pollfd pfd{fd, POLLIN, 0};
        char banner[4] = {};
        if (::poll(&pfd, 1, 1000) > 0 && ::recv(fd, banner, 4, MSG_WAITALL) == 4)
            ok = std::memcmp(banner, "RFB ", 4) == 0;
    }
    ::close(fd);
    return ok;
}

bool processAlive(pid_t pid) {
    if (pid <= 0)
        return false;
    int st = 0;
    const pid_t r = ::waitpid(pid, &st, WNOHANG);
    return r == 0;
}

void terminateGroup(pid_t pid, std::chrono::milliseconds grace) {
    if (pid <= 0)
        return;
    ::kill(-pid, SIGTERM);
    ::kill(pid, SIGTERM);
    const auto deadline = SteadyClock::now() + grace;
    int st = 0;
    for (;;) {
        const pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR))
            break;
        if (SteadyClock::now() >= deadline) {
            ::kill(-pid, SIGKILL);
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
            }
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ::kill(-pid, SIGKILL);  // stragglers in the group
}

void put16(std::string& s, std::size_t v) {
    s.push_back(static_cast<char>((v >> 8) & 0xFF));
    s.push_back(static_cast<char>(v & 0xFF));
}
}  // namespace

struct XvncVirtualOutputProvider::Output {
    XvncOutputSpec spec;
    VirtualDesktopId id = VirtualDesktopId::generate();
    std::size_t index = 0;
    pid_t xvnc = -1, session = -1;
    int displayNum = -1;
    std::uint16_t port = 0;
    std::string passwdFile, xauthFile, logFile;
    PixelSize size;
    std::optional<ProjectionId> attached;
    std::optional<ProjectionId> lastAttached;  // survives detach: lets its projection destroy the output later
};

XvncVirtualOutputProvider::XvncVirtualOutputProvider(XvncProviderConfig config) : config_(std::move(config)) {
    std::size_t i = 0;
    for (const auto& spec : config_.outputs) {
        if (outputs_.size() >= config_.maxOutputs)
            break;
        auto* o = new Output;
        o->spec = spec;
        o->index = i++;
        outputs_.push_back(o);
    }
}

XvncVirtualOutputProvider::~XvncVirtualOutputProvider() {
    for (Output* o : outputs_) {
        destroy(*o);
        delete o;
    }
    if (ownsDir_)
        ::rmdir(dir_.c_str());
}

Status XvncVirtualOutputProvider::ensureRuntimeDir() {
    if (!dir_.empty())
        return {};
    std::string base = config_.runtimeDir;
    if (base.empty()) {
        const char* x = std::getenv("XDG_RUNTIME_DIR");
        base = (x && *x && ::access(x, W_OK) == 0) ? x : "/tmp";
    }
    std::string tmpl = base + "/remotewm-xvnc-XXXXXX";
    if (!::mkdtemp(tmpl.data()))
        return fail(ErrorCode::IoError, "cannot create private runtime directory");
    dir_ = tmpl;  // mkdtemp creates it 0700
    ownsDir_ = true;
    return {};
}

XvncVirtualOutputProvider::Output* XvncVirtualOutputProvider::findBySource(VirtualDesktopId id) {
    for (Output* o : outputs_)
        if (o->id == id)
            return o;
    return nullptr;
}

Result<std::vector<VirtualDesktopDescriptor>> XvncVirtualOutputProvider::enumerate() {
    std::vector<VirtualDesktopDescriptor> v;
    for (Output* o : outputs_) {
        if (o->xvnc > 0 && !processAlive(o->xvnc)) {
            o->xvnc = -1;
            o->attached.reset();
        }
        VirtualDesktopDescriptor d;
        d.id = o->id;
        d.endpoint = config_.endpoint;
        d.companionMarker = "xvnc:" + o->spec.name;
        d.displayName = o->spec.name;
        d.provider = "xvnc-virtual-output";
        d.providerType = ProviderType::CompanionVirtualOutput;
        d.ordinalHint = static_cast<std::int32_t>(o->index);
        d.mode = DesktopProjectionMode::DedicatedVirtualOutput;
        d.active = std::nullopt;  // a virtual output is never the physical console
        d.changesPhysicalConsole = false;
        d.supportsMultipleProjections = false;  // one attachment per output
        d.permission = PermissionState::Granted;
        d.identityStability = IdentityStability::CompanionMarker;
        d.stableAcrossReboot = false;
        d.graphicalSession = "xvnc:" + o->spec.name;
        d.lastObserved = std::chrono::system_clock::now();
        v.push_back(std::move(d));
    }
    return v;
}

ProjectionCapabilities XvncVirtualOutputProvider::capabilities() const {
    ProjectionCapabilities c;
    c.bestMode = DesktopProjectionMode::DedicatedVirtualOutput;
    c.canEnumerate = true;
    c.identityQuality = IdentityStability::CompanionMarker;
    c.simultaneousProjectionLimit = static_cast<std::uint32_t>(outputs_.size());
    c.inputIsolation = true;
    c.changesPhysicalConsole = false;
    c.supportedScales = {1.0f};
    c.capturePermission = c.controlPermission = PermissionState::Granted;
    c.survivesEndpointLock = true;  // separate X server, unaffected by the console lock screen
    c.survivesReorder = true;
    c.survivesReconnect = true;  // detach keeps the output and its applications
    c.survivesLogout = false;
    c.survivesReboot = false;
    c.transport = ProjectionTransportKind::Rfb;
    return c;
}

Status XvncVirtualOutputProvider::writePassword(Output& o, std::string& passwordOut) {
    auto pw = randomVncPassword();
    if (!pw)
        return fail(ErrorCode::Internal, "no entropy for one-time password");
    // `vncpasswd -f` reads the plain password on stdin and prints the obfuscated 8-byte form.
    auto obf = runHelper({config_.vncpasswdPath, "-f"}, *pw + "\n", {}, std::chrono::seconds(5));
    if (!obf)
        return std::unexpected(obf.error());
    if (obf->size() < 8)
        return fail(ErrorCode::IoError, "vncpasswd produced no password");
    if (auto w = writeSecretFile(o.passwdFile, std::string_view(*obf).substr(0, 8)); !w)
        return w;
    passwordOut = std::move(*pw);
    return {};
}

Status XvncVirtualOutputProvider::spawn(Output& o, PixelSize size) {
    auto port = pickLoopbackPort();
    if (!port)
        return std::unexpected(port.error());
    o.port = *port;

    // X authority: one MIT-MAGIC-COOKIE-1 entry, FamilyWild, so only holders of this 0600
    // file can open the display (no host-based access).
    unsigned char cookie[16];
    if (!randomBytes(cookie, sizeof cookie))
        return fail(ErrorCode::Internal, "no entropy for X cookie");
    const std::string name = "MIT-MAGIC-COOKIE-1";
    std::string xa;
    put16(xa, 0xFFFF);  // FamilyWild
    put16(xa, 0);       // address
    put16(xa, 0);       // display number: empty == any
    put16(xa, name.size());
    xa += name;
    put16(xa, sizeof cookie);
    xa.append(reinterpret_cast<const char*>(cookie), sizeof cookie);
    ::explicit_bzero(cookie, sizeof cookie);
    if (auto w = writeSecretFile(o.xauthFile, xa); !w)
        return w;

    int dfd[2];
    if (::pipe(dfd) != 0)
        return fail(ErrorCode::IoError, "pipe failed");
    ::fcntl(dfd[0], F_SETFD, FD_CLOEXEC);

    std::vector<std::string> args = {
        config_.xvncPath,
        "-displayfd",
        std::to_string(dfd[1]),
        "-geometry",
        std::to_string(size.width) + "x" + std::to_string(size.height),
        "-depth",
        "24",
        "-rfbport",
        std::to_string(o.port),
        "-localhost",  // RFB: loopback connections only
        "-interface",
        "127.0.0.1",  // and bound to the loopback interface
        "-UseIPv6=0",
        "-SecurityTypes",
        "VncAuth",
        "-rfbauth",
        o.passwdFile,
        "-auth",
        o.xauthFile,
        "-nolisten",
        "tcp",  // no X11-over-TCP
        "-desktop",
        "RemoteWM " + o.spec.name,
        "-AcceptSetDesktopSize=1",
    };
    auto argv = toArgv(args);
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(dfd[0]);
        ::close(dfd[1]);
        return fail(ErrorCode::IoError, "fork failed");
    }
    if (pid == 0) {
        resetChildSignals();
        ::setpgid(0, 0);
        const int lf = ::open(o.logFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
        const int dn = ::open("/dev/null", O_RDONLY);
        if (dn >= 0)
            ::dup2(dn, STDIN_FILENO);
        if (lf >= 0) {
            ::dup2(lf, STDOUT_FILENO);
            ::dup2(lf, STDERR_FILENO);
        }
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::setpgid(pid, pid);
    ::close(dfd[1]);
    o.xvnc = pid;

    auto failStart = [&](ErrorCode code, std::string msg) -> Status {
        ::close(dfd[0]);
        terminateGroup(o.xvnc, config_.stopTimeout);
        o.xvnc = -1;
        return fail(code, std::move(msg));
    };

    // Xvnc writes "<display>\n" to displayfd once the X server is ready.
    std::string num;
    const auto deadline = SteadyClock::now() + config_.startupTimeout;
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - SteadyClock::now()).count();
        if (left <= 0)
            return failStart(ErrorCode::Timeout, "Xvnc did not become ready");
        pollfd pfd{dfd[0], POLLIN, 0};
        const int pr = ::poll(&pfd, 1, static_cast<int>(std::min<long long>(left, 100)));
        if (pr < 0 && errno != EINTR)
            return failStart(ErrorCode::IoError, "poll failed");
        if (pr > 0) {
            char c;
            const ssize_t n = ::read(dfd[0], &c, 1);
            if (n == 1) {
                if (c == '\n')
                    break;
                if (c < '0' || c > '9' || num.size() > 5)
                    return failStart(ErrorCode::ProtocolError, "bad display number");
                num.push_back(c);
                continue;
            }
            if (n == 0) {  // writer closed without a display: Xvnc exited
                int st = 0;
                const bool missing = ::waitpid(o.xvnc, &st, 0) == o.xvnc && WIFEXITED(st) && WEXITSTATUS(st) == 127;
                ::close(dfd[0]);
                o.xvnc = -1;
                return fail(missing ? ErrorCode::Unavailable : ErrorCode::IoError,
                            missing ? "Xvnc executable not found" : "Xvnc exited during startup");
            }
        }
    }
    ::close(dfd[0]);
    if (num.empty())
        return failStart(ErrorCode::ProtocolError, "no display number");
    o.displayNum = std::atoi(num.c_str());

    while (!rfbAnswers(o.port)) {
        if (!processAlive(o.xvnc)) {
            o.xvnc = -1;
            return fail(ErrorCode::IoError, "Xvnc exited during startup");
        }
        if (SteadyClock::now() >= deadline)
            return failStart(ErrorCode::Timeout, "RFB endpoint did not come up");
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    o.size = size;

    if (!o.spec.sessionCommand.empty()) {
        std::vector<std::string> cmd = o.spec.sessionCommand;
        auto cargv = toArgv(cmd);
        const std::string display = ":" + std::to_string(o.displayNum);
        ChildEnv childEnv({{"DISPLAY", display}, {"XAUTHORITY", o.xauthFile}}, {"WAYLAND_DISPLAY"});
        const pid_t sp = ::fork();
        if (sp == 0) {
            resetChildSignals();
            ::setpgid(0, 0);
            const int dn = ::open("/dev/null", O_RDWR);
            if (dn >= 0) {
                ::dup2(dn, STDIN_FILENO);
                ::dup2(dn, STDOUT_FILENO);
                ::dup2(dn, STDERR_FILENO);
            }
            ::execvpe(cargv[0], cargv.data(), childEnv.envp.data());
            ::_exit(127);
        }
        if (sp > 0) {
            ::setpgid(sp, sp);
            o.session = sp;
        } else
            log::warn("projection", "xvnc.session_command_fork_failed", {{"output", o.spec.name}});
    }
    log::info("projection", "xvnc.output_started",
              {{"output", o.spec.name}, {"display", o.displayNum}, {"rfb_port", o.port}});
    return {};
}

void XvncVirtualOutputProvider::destroy(Output& o) {
    if (o.session > 0) {
        terminateGroup(o.session, config_.stopTimeout);
        o.session = -1;
    }
    if (o.xvnc > 0) {
        terminateGroup(o.xvnc, config_.stopTimeout);
        o.xvnc = -1;
        log::info("projection", "xvnc.output_destroyed", {{"output", o.spec.name}});
    }
    o.attached.reset();
    o.port = 0;
    o.displayNum = -1;
    for (const std::string* f : {&o.passwdFile, &o.xauthFile, &o.logFile})
        if (!f->empty())
            ::unlink(f->c_str());
}

Result<ProjectionHandle> XvncVirtualOutputProvider::startProjection(const ProjectionRequest& req) {
    if (req.requestedMode != DesktopProjectionMode::DedicatedVirtualOutput)
        return fail(ErrorCode::Unsupported, "this provider only offers DedicatedVirtualOutput");
    if (!isValidCanonicalSize(req.canonicalSize))
        return fail(ErrorCode::InvalidArgument, "invalid canonical size");
    Output* o = findBySource(req.source);
    if (!o)
        return fail(ErrorCode::NotFound, "unknown virtual output");
    if (o->xvnc > 0 && !processAlive(o->xvnc)) {
        o->xvnc = -1;
        o->attached.reset();
    }
    if (o->attached && *o->attached != req.projection)
        return fail(ErrorCode::AlreadyExists, "virtual output already has a projection attached");
    if (auto d = ensureRuntimeDir(); !d)
        return std::unexpected(d.error());
    const std::string stem = dir_ + "/out" + std::to_string(o->index);
    o->passwdFile = stem + ".passwd";
    o->xauthFile = stem + ".xauth";
    o->logFile = stem + ".log";

    std::string password;
    if (auto w = writePassword(*o, password); !w)
        return std::unexpected(w.error());
    if (o->xvnc <= 0) {
        if (auto s = spawn(*o, req.canonicalSize); !s) {
            ::unlink(o->passwdFile.c_str());
            ::unlink(o->xauthFile.c_str());
            return std::unexpected(s.error());
        }
    }
    o->attached = req.projection;
    o->lastAttached = req.projection;

    ProjectionHandle h;
    h.projection = req.projection;
    h.source = req.source;
    h.negotiatedMode = DesktopProjectionMode::DedicatedVirtualOutput;
    h.actualSize = o->size;
    h.display = ":" + std::to_string(o->displayNum);
    h.transport.kind = ProjectionTransportKind::Rfb;
    h.transport.host = "127.0.0.1";
    h.transport.port = o->port;
    h.transport.loopbackOnly = true;
    h.transport.requiresAuthenticatedTunnel = true;
    h.transport.oneTimePassword = std::move(password);
    h.transport.passwordFile = o->passwdFile;
    return h;
}

Status XvncVirtualOutputProvider::stopProjection(ProjectionId id, const StopOptions& opts) {
    Output* o = nullptr;
    for (Output* c : outputs_)
        if (c->attached && *c->attached == id)
            o = c;
    // An explicit destroy also reaches an output this projection detached from earlier, as long
    // as nobody else has attached since ("stop, later remove" without re-attaching first).
    if (!o && opts.destroyVirtualOutput)
        for (Output* c : outputs_)
            if (!c->attached && c->lastAttached && *c->lastAttached == id)
                o = c;
    if (!o)
        return fail(ErrorCode::NotFound, "no virtual output is attached to this projection");
    if (opts.destroyVirtualOutput) {  // explicit request only
        destroy(*o);
        o->lastAttached.reset();
        return {};
    }
    // Detach: invalidate the issued password and drop viewers; the X server and its
    // applications keep running (§5.15 step 10).
    o->attached.reset();
    std::string discarded;
    Status rotated = writePassword(*o, discarded);
    ::explicit_bzero(discarded.data(), discarded.size());
    if (o->xvnc > 0 && o->displayNum >= 0) {
        (void)runHelper({config_.vncconfigPath, "-display", ":" + std::to_string(o->displayNum), "-disconnect"}, {},
                        {{"XAUTHORITY", o->xauthFile}}, std::chrono::seconds(3));
    }
    return rotated;
}

Status XvncVirtualOutputProvider::activateForActiveOnly(VirtualDesktopId) {
    return fail(ErrorCode::Unsupported, "dedicated virtual outputs are never activated on the physical console");
}

std::vector<XvncVirtualOutputProvider::OutputStatus> XvncVirtualOutputProvider::status() const {
    std::vector<OutputStatus> v;
    for (const Output* o : outputs_) {
        OutputStatus s;
        s.name = o->spec.name;
        s.running = o->xvnc > 0 && ::kill(o->xvnc, 0) == 0;
        s.attached = o->attached.has_value();
        s.xvncPid = o->xvnc;
        s.sessionPid = o->session;
        s.display = o->displayNum >= 0 ? ":" + std::to_string(o->displayNum) : std::string();
        s.rfbPort = o->port;
        s.size = o->size;
        v.push_back(std::move(s));
    }
    return v;
}

}  // namespace remotewm::projection
