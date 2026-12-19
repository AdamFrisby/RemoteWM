// remotewm-wayland-agent: the RemoteWM seamless agent for KDE Plasma 6 on Wayland (ADR 0015).
//
//   remotewm-wayland-agent [run] [--listen-unix PATH] [--listen-tcp PORT] [--virtual-output auto|always|off|WxH]
//       Serves the agent protocol (v1-v3, remotewm/seamless/protocol.h) on a unix socket (default
//       $XDG_RUNTIME_DIR/remotewm-seamless.sock, mode 0600) that remotewm-companion tunnels to after mTLS
//       ("seamless": {"agent_unix_socket": ...}). --listen-tcp binds 127.0.0.1 only and is for tests: there is no
//       authentication on the agent socket itself.
//   remotewm-wayland-agent install [--no-start]
//       Per-user install, no root: the desktop files that make KWin grant zkde_screencast_unstable_v1 and
//       org_kde_kwin_fake_input to this binary and to remotewm-stream-host next to it
//       (~/.local/share/applications/remotewm-*.desktop, X-KDE-Wayland-Interfaces=) and the systemd user unit
//       remotewm-wayland-agent.service (started with the Plasma session), then enables and starts it.
//   remotewm-wayland-agent uninstall
//   remotewm-wayland-agent icon NAME OUT.png        (diagnostics: render a theme icon as the agent does)
//
// Runs inside the user's Plasma session (it needs the session bus and the Wayland socket). Logs are metadata only.
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <QGuiApplication>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "kwin_backend.h"
#include "remotewm/base/log.h"
#include "remotewm/host/engine.h"

using namespace remotewm;

namespace {
constexpr const char* kLog = "wayland_agent";
std::atomic<wayland_agent::KWinBackend*> gBackend{nullptr};
int gStopFd[2] = {-1, -1};

void onSignal(int) {
    if (auto* b = gBackend.load())
        b->requestQuit();  // eventfd write: async-signal-safe
    if (gStopFd[1] >= 0)
        (void)!::write(gStopFd[1], "x", 1);
}

std::string selfPath() {
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string() : p.string();
}
std::string homeDir() {
    const char* h = std::getenv("HOME");
    return h ? h : "";
}
std::string dataHome() {
    const char* d = std::getenv("XDG_DATA_HOME");
    return d && *d ? d : homeDir() + "/.local/share";
}
std::string configHome() {
    const char* d = std::getenv("XDG_CONFIG_HOME");
    return d && *d ? d : homeDir() + "/.config";
}
std::string runtimeDir() {
    const char* d = std::getenv("XDG_RUNTIME_DIR");
    return d && *d ? d : "/tmp";
}

bool writeFile(const std::string& path, const std::string& text) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream f(path, std::ios::trunc);
    f << text;
    return static_cast<bool>(f);
}

int runCommand(std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& a : args)
        argv.push_back(a.data());
    argv.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    int st = 0;
    while (pid > 0 && ::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return pid > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

std::string desktopFile(const std::string& name, const std::string& exec) {
    return "[Desktop Entry]\n"
           "Type=Application\n"
           "Name=" +
           name +
           "\n"
           "Comment=RemoteWM endpoint component (not an application to start by hand)\n"
           "Exec=" +
           exec +
           "\n"
           "NoDisplay=true\n"
           "X-KDE-Wayland-Interfaces=org_kde_kwin_fake_input,zkde_screencast_unstable_v1\n";
}

int install(bool start) {
    const std::string self = selfPath();
    if (self.empty()) {
        std::fprintf(stderr, "cannot determine the agent's own path\n");
        return 1;
    }
    const std::string dir = std::filesystem::path(self).parent_path().string();
    const std::string apps = dataHome() + "/applications/";
    bool ok = writeFile(apps + "remotewm-wayland-agent.desktop", desktopFile("RemoteWM Wayland agent", self));
    const std::string streamHost = dir + "/remotewm-stream-host";
    if (::access(streamHost.c_str(), X_OK) == 0)
        ok = writeFile(apps + "remotewm-stream-host.desktop", desktopFile("RemoteWM stream sender", streamHost)) && ok;
    const std::string unit =
        "# RemoteWM Wayland agent (ADR 0015): seamless windows of this Plasma session for remotewm-companion.\n"
        "[Unit]\n"
        "Description=RemoteWM Wayland agent (KDE Plasma)\n"
        "PartOf=graphical-session.target\n"
        "After=graphical-session.target plasma-workspace.target\n"
        "\n"
        "[Service]\n"
        "Type=exec\n"
        "ExecStart=" +
        self +
        " run --listen-unix %t/remotewm-seamless.sock\n"
        "Restart=always\n"
        "RestartSec=2\n"
        "# Programs launched from the RemoteWM start menu must survive an agent restart.\n"
        "KillMode=process\n"
        "NoNewPrivileges=yes\n"
        "UMask=0077\n"
        "\n"
        "[Install]\n"
        "WantedBy=graphical-session.target\n";
    ok = writeFile(configHome() + "/systemd/user/remotewm-wayland-agent.service", unit) && ok;
    if (!ok) {
        std::fprintf(stderr, "could not write the desktop files / unit\n");
        return 1;
    }
    std::printf("installed: %sremotewm-*.desktop, %s/systemd/user/remotewm-wayland-agent.service\n", apps.c_str(),
                configHome().c_str());
    if (start) {
        runCommand({"systemctl", "--user", "daemon-reload"});
        if (runCommand({"systemctl", "--user", "enable", "--now", "remotewm-wayland-agent.service"}) != 0) {
            std::fprintf(stderr, "systemctl --user enable --now remotewm-wayland-agent failed\n");
            return 1;
        }
        std::printf("started remotewm-wayland-agent.service\n");
    }
    std::printf("companion config: \"seamless\": {\"agent_unix_socket\": \"%s/remotewm-seamless.sock\"}\n",
                runtimeDir().c_str());
    return 0;
}

int uninstall() {
    runCommand({"systemctl", "--user", "disable", "--now", "remotewm-wayland-agent.service"});
    std::error_code ec;
    std::filesystem::remove(configHome() + "/systemd/user/remotewm-wayland-agent.service", ec);
    std::filesystem::remove(dataHome() + "/applications/remotewm-wayland-agent.desktop", ec);
    std::filesystem::remove(dataHome() + "/applications/remotewm-stream-host.desktop", ec);
    runCommand({"systemctl", "--user", "daemon-reload"});
    std::printf("uninstalled\n");
    return 0;
}

int listenUnix(const std::string& path) {
    sockaddr_un addr{};
    if (path.size() >= sizeof addr.sun_path)
        return -1;
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    ::unlink(path.c_str());
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const mode_t old = ::umask(0177);
    const int rc = fd >= 0 ? ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) : -1;
    ::umask(old);
    if (fd < 0 || rc != 0 || ::listen(fd, 8) != 0) {
        if (fd >= 0)
            ::close(fd);
        return -1;
    }
    return fd;
}

int listenTcp(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(fd, 8) != 0) {
        if (fd >= 0)
            ::close(fd);
        return -1;
    }
    return fd;
}

bool parsePolicy(const std::string& v, wayland_agent::VirtualOutputPolicy& p) {
    using M = wayland_agent::VirtualOutputPolicy::Mode;
    if (v == "auto")
        p.mode = M::Auto;
    else if (v == "always")
        p.mode = M::Always;
    else if (v == "off")
        p.mode = M::Off;
    else {
        int w = 0, h = 0;
        if (std::sscanf(v.c_str(), "%dx%d", &w, &h) != 2 || w < 320 || h < 200 || w > 8192 || h > 8192)
            return false;
        p.width = w;
        p.height = h;
    }
    return true;
}

void usage() {
    std::fprintf(stderr,
                 "usage: remotewm-wayland-agent [run] [--listen-unix PATH | --listen-tcp PORT] "
                 "[--virtual-output auto|always|off|WxH] [--share-app-audio] [--check-options]\n"
                 "       remotewm-wayland-agent install [--no-start] | uninstall\n");
}
}  // namespace

int main(int argc, char** argv) {
    std::string cmd = "run";
    int first = 1;
    if (argc > 1 && argv[1][0] != '-') {
        cmd = argv[1];
        first = 2;
    }
    if (cmd == "install") {
        bool start = true;
        for (int i = first; i < argc; ++i)
            if (std::string(argv[i]) == "--no-start")
                start = false;
        return install(start);
    }
    if (cmd == "uninstall")
        return uninstall();
    if (cmd == "icon" && argc >= 4) {  // diagnostics: how the agent renders an icon name
        char a0[] = "remotewm-wayland-agent", a1[] = "-platform", a2[] = "offscreen";
        char* av[] = {a0, a1, a2, nullptr};
        int ac = 3;
        QGuiApplication app(ac, av);
        wayland_agent::IconRenderer icons;
        auto img = icons.render(argv[2], 48);
        if (!img) {
            std::fprintf(stderr, "no icon for %s (theme %s)\n", argv[2],
                         wayland_agent::IconRenderer::userIconTheme().c_str());
            return 1;
        }
        const auto png = host::encodePng(*img, true);
        std::ofstream(argv[3], std::ios::binary)
            .write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
        std::printf("%dx%d\n", img->width, img->height);
        return 0;
    }
    if (cmd != "run") {
        usage();
        return 2;
    }
    std::string unixPath = runtimeDir() + "/remotewm-seamless.sock";
    int tcpPort = 0;
    wayland_agent::VirtualOutputPolicy policy;
    bool shareAppAudio = false;
    bool checkOptions = false;
    for (int i = first; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--listen-unix" && i + 1 < argc)
            unixPath = argv[++i];
        else if (a == "--listen-tcp" && i + 1 < argc) {
            tcpPort = std::atoi(argv[++i]);
            unixPath.clear();
        } else if (a == "--check-options") {
            checkOptions = true;
        } else if (a == "--share-app-audio") {
            shareAppAudio = true;
        } else if (a == "--virtual-output" && i + 1 < argc) {
            if (!parsePolicy(argv[++i], policy)) {
                usage();
                return 2;
            }
        } else {
            usage();
            return 2;
        }
    }

    // Check the service arguments without opening a display, a listener or PipeWire.
    if (checkOptions) {
        std::printf("application playback request: %s\n", shareAppAudio ? "selected process only" : "off");
        return 0;
    }

    // Qt only renders icons here: the offscreen platform keeps it from becoming a Wayland client (and from passing
    // QT_QPA_PLATFORM on to the programs the agent launches).
    char arg0[] = "remotewm-wayland-agent", arg1[] = "-platform", arg2[] = "offscreen";
    char* qtArgv[] = {arg0, arg1, arg2, nullptr};
    int qtArgc = 3;
    QGuiApplication app(qtArgc, qtArgv);

    ::signal(SIGPIPE, SIG_IGN);
    if (::pipe2(gStopFd, O_CLOEXEC) != 0)
        return 1;
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);

    wayland_agent::KWinBackend backend;
    std::string error;
    if (!backend.init(policy, error, shareAppAudio)) {
        log::error(kLog, "init_failed", {{"error", error}});
        std::fprintf(stderr, "remotewm-wayland-agent: %s\n", error.c_str());
        return 1;
    }
    gBackend = &backend;
    const int listener = !unixPath.empty() ? listenUnix(unixPath) : listenTcp(tcpPort);
    if (listener < 0) {
        std::fprintf(stderr, "remotewm-wayland-agent: cannot listen on %s\n",
                     !unixPath.empty() ? unixPath.c_str() : ("127.0.0.1:" + std::to_string(tcpPort)).c_str());
        return 1;
    }
    log::info(kLog, "listening", {{"socket", !unixPath.empty() ? "unix" : "tcp-loopback"}});
    host::AgentEngine engine(backend);
    std::thread acceptor([&] {
        for (;;) {
            pollfd p[2] = {{listener, POLLIN, 0}, {gStopFd[0], POLLIN, 0}};
            if (::poll(p, 2, -1) < 0 && errno != EINTR)
                break;
            if (p[1].revents)
                break;
            if (p[0].revents & POLLIN) {
                const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
                if (fd >= 0)
                    engine.addController(fd, "");
            }
        }
    });
    engine.run();
    gBackend = nullptr;
    (void)!::write(gStopFd[1], "x", 1);
    acceptor.join();
    ::close(listener);
    if (!unixPath.empty())
        ::unlink(unixPath.c_str());
    log::info(kLog, "stopped", {});
    return 0;
}
