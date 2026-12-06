// remotewm-core entry point. See `remotewm-core --help`.
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/socket.h>
#include <sys/un.h>
#endif

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QSocketNotifier>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include "core.h"
#include "remotewm/base/log.h"

namespace {
#ifdef _WIN32
// Console Ctrl+C / close / logoff / shutdown (ADR 0016): quit the event loop like SIGINT / SIGTERM.
BOOL WINAPI onConsoleCtrl(DWORD) {
    QMetaObject::invokeMethod(QCoreApplication::instance(), &QCoreApplication::quit, Qt::QueuedConnection);
    return TRUE;
}
#else
int g_sigPipe[2] = {-1, -1};
void onSignal(int) {
    const char b = 1;
    (void)!::write(g_sigPipe[1], &b, 1);
}
#endif

#ifdef __linux__
// systemd Type=notify (packaging/linux/systemd/remotewm-core.service): one datagram to $NOTIFY_SOCKET, no libsystemd.
void sdNotify(const char* state) {
    const char* path = std::getenv("NOTIFY_SOCKET");
    if (!path || (path[0] != '/' && path[0] != '@') || std::strlen(path) >= sizeof(sockaddr_un::sun_path))
        return;
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path, std::strlen(path));
    if (addr.sun_path[0] == '@')
        addr.sun_path[0] = '\0';  // abstract namespace
    (void)!::sendto(fd, state, std::strlen(state), MSG_NOSIGNAL, reinterpret_cast<const sockaddr*>(&addr),
                    static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + std::strlen(path)));
    ::close(fd);
}
#else
void sdNotify(const char*) {}
#endif

// Packaged layout: workers live in <prefix>/libexec/remotewm, next to bin/ (build trees keep them beside core).
QString defaultWorkerDir() {
    const QString libexec = QCoreApplication::applicationDirPath() + QStringLiteral("/../libexec/remotewm");
    return QFileInfo(libexec + QStringLiteral("/remotewm-vnc-worker")).isExecutable() ? QDir::cleanPath(libexec)
                                                                                      : QString();
}
}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName("remotewm-core");
    QCoreApplication::setApplicationVersion(remotewm::core::kCoreVersion);
    remotewm::log::setProcessName("remotewm-core");

    QCommandLineParser parser;
    parser.setApplicationDescription(
        "RemoteWM core daemon. Env: REMOTEWM_RUNTIME_DIR / XDG_RUNTIME_DIR (sockets), "
        "REMOTEWM_CORE_SOCKET, XDG_DATA_HOME (state).");
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption({"data-dir", "State directory (default $XDG_DATA_HOME/remotewm).", "dir"});
    parser.addOption({"worker-dir",
                      "Directory containing remotewm-*-worker (default: ../libexec/remotewm when installed, else next "
                      "to remotewm-core).",
                      "dir"});
    parser.addOption({"socket", "API socket path (default <runtime dir>/core.sock).", "path"});
    parser.addOption(
        {"vault-sealer",
         "secret-service (default) | passphrase-stdin | insecure-dev-file (UNPROTECTED key; tests/demos only).", "kind",
         "secret-service"});
    parser.addOption({"log-level", "trace|debug|info|warn|error", "level", "info"});
    parser.addOption(
        {"allow-inline-worker-credentials",
         "TEST ONLY: also run workers that do not declare accepts_fd_credentials and hand them secrets inline "
         "on the control channel. Never use outside tests."});
    parser.process(app);

    const QString lvl = parser.value("log-level");
    remotewm::log::setLevel(lvl == "trace"   ? remotewm::log::Level::Trace
                            : lvl == "debug" ? remotewm::log::Level::Debug
                            : lvl == "warn"  ? remotewm::log::Level::Warn
                            : lvl == "error" ? remotewm::log::Level::Error
                                             : remotewm::log::Level::Info);

    remotewm::core::Core::installLogRing();  // stderr + a bounded ring for `remotewm diagnostics collect`
    remotewm::core::Options opt;
    opt.dataDir = parser.value("data-dir");
    opt.workerDir = parser.isSet("worker-dir") ? parser.value("worker-dir") : defaultWorkerDir();
    opt.socketPath = parser.value("socket");
    opt.vaultSealer = parser.value("vault-sealer");
    opt.allowInlineWorkerCredentials = parser.isSet("allow-inline-worker-credentials");
    if (opt.allowInlineWorkerCredentials)
        remotewm::log::warn(
            "core", "core.inline_worker_credentials_allowed",
            {{"warning", "TEST MODE: secrets may be sent inline to workers without accepts_fd_credentials"}});
    if (opt.vaultSealer == "passphrase-stdin") {
        std::getline(std::cin, opt.passphrase);  // one line; never echoed or logged
    }

    remotewm::core::Core core(opt);
    if (auto s = core.start(); !s) {
        remotewm::log::error("core", "core.start_failed", {{"reason", s.error().message}});
        return 1;
    }

#ifdef _WIN32
    ::SetConsoleCtrlHandler(onConsoleCtrl, TRUE);
#else
    if (::pipe(g_sigPipe) == 0) {
        std::signal(SIGINT, onSignal);
        std::signal(SIGTERM, onSignal);
        auto* n = new QSocketNotifier(g_sigPipe[0], QSocketNotifier::Read, &app);
        QObject::connect(n, &QSocketNotifier::activated, &app, [&] { app.quit(); });
    }
#endif
    sdNotify("READY=1");  // the API socket is listening
    const int rc = app.exec();
    sdNotify("STOPPING=1");
    core.stop();
    return rc;
}
