// rws-core entry point. See `rws-core --help`.
#include <csignal>
#include <cstdio>
#include <iostream>
#include <string>

#include <unistd.h>

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QSocketNotifier>

#include "core.h"
#include "rws/base/log.h"

namespace {
int g_sigPipe[2] = {-1, -1};
void onSignal(int) {
    const char b = 1;
    (void)!::write(g_sigPipe[1], &b, 1);
}
}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName("rws-core");
    QCoreApplication::setApplicationVersion(rws::core::kCoreVersion);
    rws::log::setProcessName("rws-core");

    QCommandLineParser parser;
    parser.setApplicationDescription(
        "Remote Workspace Shell core daemon. Env: RWS_RUNTIME_DIR / XDG_RUNTIME_DIR (sockets), "
        "RWS_CORE_SOCKET, XDG_DATA_HOME (state).");
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption({"data-dir", "State directory (default $XDG_DATA_HOME/rws).", "dir"});
    parser.addOption({"worker-dir", "Directory containing rws-*-worker (default: next to rws-core).", "dir"});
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
    rws::log::setLevel(lvl == "trace"   ? rws::log::Level::Trace
                       : lvl == "debug" ? rws::log::Level::Debug
                       : lvl == "warn"  ? rws::log::Level::Warn
                       : lvl == "error" ? rws::log::Level::Error
                                        : rws::log::Level::Info);

    rws::core::Core::installLogRing();  // stderr + a bounded ring for `rws diagnostics collect`
    rws::core::Options opt;
    opt.dataDir = parser.value("data-dir");
    opt.workerDir = parser.value("worker-dir");
    opt.socketPath = parser.value("socket");
    opt.vaultSealer = parser.value("vault-sealer");
    opt.allowInlineWorkerCredentials = parser.isSet("allow-inline-worker-credentials");
    if (opt.allowInlineWorkerCredentials)
        rws::log::warn("core", "core.inline_worker_credentials_allowed",
                       {{"warning", "TEST MODE: secrets may be sent inline to workers without accepts_fd_credentials"}});
    if (opt.vaultSealer == "passphrase-stdin") {
        std::getline(std::cin, opt.passphrase);  // one line; never echoed or logged
    }

    rws::core::Core core(opt);
    if (auto s = core.start(); !s) {
        rws::log::error("core", "core.start_failed", {{"reason", s.error().message}});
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
