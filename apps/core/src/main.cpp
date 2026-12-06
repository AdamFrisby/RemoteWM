// remotewm-core entry point. See `remotewm-core --help`.
#include <csignal>
#include <cstdio>
#include <iostream>
#include <string>

#include <unistd.h>

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QSocketNotifier>

#include "core.h"
#include "remotewm/base/log.h"

namespace {
int g_sigPipe[2] = {-1, -1};
void onSignal(int) {
    const char b = 1;
    (void)!::write(g_sigPipe[1], &b, 1);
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
    parser.addOption({"worker-dir", "Directory containing remotewm-*-worker (default: next to remotewm-core).", "dir"});
    parser.addOption({"socket", "API socket path (default <runtime dir>/core.sock).", "path"});
    parser.addOption({"vault-sealer",
                      "secret-service (default) | passphrase-stdin | insecure-dev-file (UNPROTECTED key; tests/demos only).",
                      "kind", "secret-service"});
    parser.addOption({"log-level", "trace|debug|info|warn|error", "level", "info"});
    parser.addOption({"allow-inline-worker-credentials",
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
    opt.workerDir = parser.value("worker-dir");
    opt.socketPath = parser.value("socket");
    opt.vaultSealer = parser.value("vault-sealer");
    opt.allowInlineWorkerCredentials = parser.isSet("allow-inline-worker-credentials");
    if (opt.allowInlineWorkerCredentials)
        remotewm::log::warn("core", "core.inline_worker_credentials_allowed",
                       {{"warning", "TEST MODE: secrets may be sent inline to workers without accepts_fd_credentials"}});
    if (opt.vaultSealer == "passphrase-stdin") {
        std::getline(std::cin, opt.passphrase);  // one line; never echoed or logged
    }

    remotewm::core::Core core(opt);
    if (auto s = core.start(); !s) {
        remotewm::log::error("core", "core.start_failed", {{"reason", s.error().message}});
        return 1;
    }

    if (::pipe(g_sigPipe) == 0) {
        std::signal(SIGINT, onSignal);
        std::signal(SIGTERM, onSignal);
        auto* n = new QSocketNotifier(g_sigPipe[0], QSocketNotifier::Read, &app);
        QObject::connect(n, &QSocketNotifier::activated, &app, [&] { app.quit(); });
    }
    const int rc = app.exec();
    core.stop();
    return rc;
}
