// remotewm-greeter-helper (ADR 0014): a small root service that lets the user's remotewm-companion stream the display
// manager's greeter (sign-in screen after boot / logout, LightDM's lock screen) when seat0 shows it.
//
//   remotewm-greeter-helper [--listen /run/remotewm-greeter.sock] [--group remotewm-greeter] [--run-as nobody]
//                           [--stream-host PATH] [--max-sessions 2]
//   Normally socket-activated (apps/companion/packaging/remotewm-greeter-helper.{socket,service}): the socket is 0660
//   root:remotewm-greeter, so only members of that group (the account whose companion may do this) can connect.
//
// Protocol, one request per connection: "START 1 <codec> <max-fps> <udp-port>\n" sent with SCM_RIGHTS carrying two
// descriptors: the read end of the session-secret pipe and the write end of the READY pipe (exactly what the
// companion would hand a local remotewm-stream-host as fds 3 and 4). Answers: "OK\n" | "NOT_GREETER <why>\n" |
// "ERR <why>\n". After OK the connection stays open for the life of the sender: the companion closing it stops the
// sender; the sender ending closes it.
//
// Checks before anything starts: the peer (SO_PEERCRED) is root or a member of the group; logind says seat0's active
// session is a greeter of type x11; its display's X server is a root process whose `-auth` file is root-owned. The
// sender is started as root only to read that X authority (XAUTHORITY in a clean environment, never on argv) and
// drops to --run-as before it touches the network (remotewm-stream-host --run-as). Tile codecs only (no GPU access).
// Nothing here parses the stream; secrets pass through as descriptors and are never read by this process.
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <systemd/sd-daemon.h>
#include <systemd/sd-login.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct Config {
    std::string listen = "/run/remotewm-greeter.sock";
    std::string group = "remotewm-greeter";
    std::string runAs = "nobody";
    std::string host;  // default: remotewm-stream-host next to this executable
    int maxSessions = 2;
};

std::atomic<int> gActive{0};

void logLine(const std::string& s) {
    std::fprintf(stderr, "remotewm-greeter-helper: %s\n", s.c_str());
}

bool peerAllowed(int fd, const Config& c, uid_t& uidOut) {
    ucred cr{};
    socklen_t len = sizeof cr;
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0)
        return false;
    uidOut = cr.uid;
    if (cr.uid == 0)
        return true;
    const group* g = ::getgrnam(c.group.c_str());
    const passwd* pw = ::getpwuid(cr.uid);
    if (!g || !pw)
        return false;
    int n = 64;
    std::vector<gid_t> groups(static_cast<std::size_t>(n));
    if (::getgrouplist(pw->pw_name, pw->pw_gid, groups.data(), &n) < 0)
        return false;
    for (int i = 0; i < n; ++i)
        if (groups[static_cast<std::size_t>(i)] == g->gr_gid)
            return true;
    return false;
}

// The greeter seat0 shows now: its X display, or "" + why.
std::string activeGreeterDisplay(std::string& why) {
    char* session = nullptr;
    if (sd_seat_get_active("seat0", &session, nullptr) < 0 || !session) {
        why = "seat0 has no active session";
        return {};
    }
    char *cls = nullptr, *type = nullptr, *display = nullptr;
    sd_session_get_class(session, &cls);
    sd_session_get_type(session, &type);
    sd_session_get_display(session, &display);
    std::string out;
    const std::string c = cls ? cls : "", t = type ? type : "", d = display ? display : "";
    if (c != "greeter" && c != "lock-screen")
        why = "seat0 shows a " + (c.empty() ? std::string("non-graphical") : c) + " session, not a greeter";
    else if (t != "x11" || d.empty())
        why = "the greeter runs on " + (t.empty() ? std::string("an unknown display server") : t) +
              ", only X11 greeters can be streamed";
    else
        out = d;
    std::free(session);
    std::free(cls);
    std::free(type);
    std::free(display);
    return out;
}

// The `-auth` file of the root-owned X server that serves `display` (LightDM, SDDM and GDM-on-Xorg all pass one).
std::string xAuthorityOf(const std::string& display) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/proc", ec)) {
        const std::string pid = e.path().filename().string();
        if (pid.find_first_not_of("0123456789") != std::string::npos)
            continue;
        struct stat st{};
        if (::stat(e.path().c_str(), &st) != 0 || st.st_uid != 0)
            continue;
        std::ifstream in(e.path() / "cmdline", std::ios::binary);
        std::string all((std::istreambuf_iterator<char>(in)), {});
        std::vector<std::string> args;
        for (std::size_t p = 0; p < all.size();) {
            const std::size_t z = all.find('\0', p);
            args.push_back(all.substr(p, z == std::string::npos ? std::string::npos : z - p));
            p = z == std::string::npos ? all.size() : z + 1;
        }
        if (args.empty() || fs::path(args[0]).filename().string().find("X") == std::string::npos)
            continue;
        bool forDisplay = false;
        std::string auth;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == display)
                forDisplay = true;
            if (args[i] == "-auth" && i + 1 < args.size())
                auth = args[i + 1];
        }
        if (!forDisplay || auth.empty())
            continue;
        struct stat as{};
        if (::lstat(auth.c_str(), &as) == 0 && S_ISREG(as.st_mode) && as.st_uid == 0 && !(as.st_mode & 0022))
            return auth;
    }
    return {};
}

void reply(int fd, const std::string& line) {
    (void)!::send(fd, line.data(), line.size(), MSG_NOSIGNAL);
}

// One request: read the line and the two descriptors.
bool readRequest(int fd, std::string& line, int fds[2]) {
    char buf[256] = {};
    alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * 2)] = {};
    iovec iov{buf, sizeof buf - 1};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl;
    msg.msg_controllen = sizeof ctrl;
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, 5000) <= 0)
        return false;
    const ssize_t n = ::recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n <= 0)
        return false;
    fds[0] = fds[1] = -1;
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int) * 2))
            std::memcpy(fds, CMSG_DATA(c), sizeof(int) * 2);
    line.assign(buf, static_cast<std::size_t>(n));
    return fds[0] >= 0 && fds[1] >= 0 && !(msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC));
}

void serve(int fd, const Config& cfg) {
    uid_t peer = 0;
    std::string line;
    int fds[2] = {-1, -1};
    auto done = [&](const std::string& answer) {
        reply(fd, answer);
        for (int f : fds)
            if (f >= 0)
                ::close(f);
        ::close(fd);
    };
    if (!peerAllowed(fd, cfg, peer))
        return done("ERR not allowed (group " + cfg.group + ")\n");
    if (!readRequest(fd, line, fds))
        return done("ERR malformed request\n");
    char codec[33] = {};
    unsigned version = 0, fps = 0, port = 0;
    if (std::sscanf(line.c_str(), "START %u %32s %u %u", &version, codec, &fps, &port) != 4 || version != 1 ||
        port > 65535 || fps == 0 || fps > 240)
        return done("ERR malformed request\n");
    const std::string codecName = std::string(codec) == "tiles-lz4" ? "tiles-lz4" : "tiles-zstd";
    std::string why;
    const std::string display = activeGreeterDisplay(why);
    if (display.empty())
        return done("NOT_GREETER " + why + "\n");
    const std::string auth = xAuthorityOf(display);
    if (auth.empty())
        return done("ERR no root-owned X authority for the greeter's display " + display + "\n");
    if (gActive.fetch_add(1) >= cfg.maxSessions) {
        --gActive;
        return done("ERR too many greeter streams\n");
    }
    std::vector<std::string> args = {cfg.host,
                                     "--display",
                                     display,
                                     "--listen",
                                     "0.0.0.0:" + std::to_string(port),
                                     "--transport",
                                     "udp",
                                     "--codec",
                                     codecName,
                                     "--max-fps",
                                     std::to_string(fps),
                                     "--psk-fd",
                                     "3",
                                     "--ready-fd",
                                     "4",
                                     "--session",
                                     "--greeter",
                                     "--console-policy",
                                     "show",
                                     "--run-as",
                                     cfg.runAs};
    std::vector<char*> argv;
    for (auto& a : args)
        argv.push_back(a.data());
    argv.push_back(nullptr);
    std::string xa = "XAUTHORITY=" + auth;
    std::string path = "PATH=/usr/bin:/bin";
    char* envp[] = {xa.data(), path.data(), nullptr};
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (::dup2(fds[0], 3) < 0 || ::dup2(fds[1], 4) < 0)
            ::_exit(127);
        ::close_range(5, ~0U, 0);
        ::setsid();
        ::execve(argv[0], argv.data(), envp);
        ::_exit(127);
    }
    ::close(fds[0]);
    ::close(fds[1]);
    fds[0] = fds[1] = -1;
    if (pid < 0) {
        --gActive;
        return done("ERR fork failed\n");
    }
    logLine("greeter stream started for uid " + std::to_string(peer) + " on " + display + " (pid " +
            std::to_string(pid) + ")");
    reply(fd, "OK\n");
    // Until either side ends: the companion closing the connection stops the sender, and vice versa.
    int status = 0;
    bool exited = false;
    for (;;) {
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            exited = true;
            break;
        }
        pollfd p{fd, POLLIN | POLLRDHUP, 0};
        if (::poll(&p, 1, 300) > 0 && (p.revents & (POLLIN | POLLHUP | POLLRDHUP | POLLERR))) {
            char c;
            if (::recv(fd, &c, 1, MSG_DONTWAIT) <= 0)
                break;
        }
    }
    if (!exited) {
        ::kill(pid, SIGTERM);
        for (int i = 0; i < 20 && ::waitpid(pid, &status, WNOHANG) != pid; ++i)
            ::usleep(100'000);
        if (::kill(pid, 0) == 0) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
        }
    }
    logLine("greeter stream ended (pid " + std::to_string(pid) + ", status " +
            std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status)) + ")");
    --gActive;
    ::close(fd);
}

int listenSocket(const Config& c) {
    if (sd_listen_fds(1) == 1)
        return SD_LISTEN_FDS_START;  // socket activation: the unit set owner, group and mode
    const int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (c.listen.size() >= sizeof a.sun_path)
        return -1;
    std::memcpy(a.sun_path, c.listen.c_str(), c.listen.size());
    ::unlink(c.listen.c_str());
    const mode_t old = ::umask(0177);
    const int b = ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    ::umask(old);
    const group* g = ::getgrnam(c.group.c_str());
    if (b != 0 || !g || ::chown(c.listen.c_str(), 0, g->gr_gid) != 0 || ::chmod(c.listen.c_str(), 0660) != 0 ||
        ::listen(s, 8) != 0) {
        ::close(s);
        return -1;
    }
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--listen")
            cfg.listen = next();
        else if (a == "--group")
            cfg.group = next();
        else if (a == "--run-as")
            cfg.runAs = next();
        else if (a == "--stream-host")
            cfg.host = next();
        else if (a == "--max-sessions")
            cfg.maxSessions = std::max(1, std::atoi(next().c_str()));
        else {
            std::fputs(
                "usage: remotewm-greeter-helper [--listen PATH] [--group G] [--run-as USER] [--stream-host PATH]\n",
                stderr);
            return 2;
        }
    }
    if (::geteuid() != 0) {
        logLine("must run as root (it reads the greeter's X authority)");
        return 2;
    }
    if (cfg.host.empty())
        cfg.host = (fs::read_symlink("/proc/self/exe").parent_path() / "remotewm-stream-host").string();
    if (::access(cfg.host.c_str(), X_OK) != 0) {
        logLine("no remotewm-stream-host at " + cfg.host);
        return 2;
    }
    ::signal(SIGPIPE, SIG_IGN);
    const int ls = listenSocket(cfg);
    if (ls < 0) {
        logLine("cannot listen on " + cfg.listen + " (group " + cfg.group + " must exist)");
        return 1;
    }
    logLine("listening");
    for (;;) {
        const int fd = ::accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        std::thread([fd, cfg] { serve(fd, cfg); }).detach();
    }
}
