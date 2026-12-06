// remotewm-companion: endpoint companion — Wake-on-LAN relay, virtual desktop projection host and
// authenticated stream tunnel (design §8.12, §18.3, §31, Epics 2.6 / 4.8).
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "relay.h"
#include "remotewm/base/log.h"

using namespace remotewm;
using namespace remotewm::companion;

namespace {

int usage(FILE* out) {
    std::fputs(
        "Usage: remotewm-companion <command> [options]\n"
        "  run                      run the relay (foreground; see packaging/remotewm-companion.service)\n"
        "  enrol-code               create a one-time enrolment code for a controller\n"
        "      --scopes LIST        comma separated; default 'health'. Scopes: health, relay.wake,\n"
        "                           vdesktop.enumerate, vdesktop.project, voutput.manage, seamless,\n"
        "                           stream (RemoteWM native stream of the desktop, ADR 0013),\n"
        "                           unlock (the lock screen / greeter in the stream, ADR 0014; needs stream);\n"
        "                           'projection' = the three vdesktop/voutput scopes\n"
        "      --ttl SECONDS        30..3600, default 600\n"
        "  list-controllers         show enrolled controllers and their scopes\n"
        "  revoke FINGERPRINT       remove an enrolled controller (>= 8 hex chars prefix)\n"
        "  fingerprint              print this companion's certificate fingerprint\n"
        "  example-config           print an example config.json\n"
        "  check-config             validate the configuration file\n"
        "Common options:\n"
        "  --config PATH            default $XDG_CONFIG_HOME/remotewm-companion/config.json\n"
        "  --state-dir DIR          default $XDG_STATE_HOME/remotewm-companion\n",
        out);
    return out == stderr ? 2 : 0;
}

int die(const Error& e) {
    std::fprintf(stderr, "remotewm-companion: %s: %s\n", toString(e.code), e.message.c_str());
    return 1;
}

std::int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2)
        return usage(stderr);
    const std::string cmd = argv[1];
    std::filesystem::path configPath = defaultConfigPath(), stateDir = defaultStateDir();
    std::string scopesArg = "health", positional;
    long ttl = 600;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (a == "--config" && (v = next()))
            configPath = v;
        else if (a == "--state-dir" && (v = next()))
            stateDir = v;
        else if (a == "--scopes" && (v = next()))
            scopesArg = v;
        else if (a == "--ttl" && (v = next()))
            ttl = std::strtol(v, nullptr, 10);
        else if (!a.starts_with("--") && positional.empty())
            positional = a;
        else
            return usage(stderr);
    }
    if (cmd == "help" || cmd == "--help" || cmd == "-h")
        return usage(stdout);
    if (cmd == "example-config") {
        std::fputs(RelayConfig::exampleJson().c_str(), stdout);
        return 0;
    }

    log::setProcessName("remotewm-companion");
    RelayConfig config;
    if (auto c = RelayConfig::loadFile(configPath))
        config = std::move(*c);
    else if (c.error().code != ErrorCode::NotFound || cmd == "check-config")
        return die(c.error());
    else if (cmd == "run")
        std::fprintf(stderr,
                     "remotewm-companion: no config at %s; running with defaults (no MAC approved, no projection "
                     "output, no seamless agent)\n",
                     configPath.c_str());
    if (cmd == "check-config") {
        std::printf("ok: %zu allowed endpoint(s)\n", config.allowed.size());
        return 0;
    }

    StateStore store(stateDir);
    if (auto s = store.init(config.name); !s)
        return die(s.error());

    if (cmd == "fingerprint") {
        std::printf("%s\n", store.fingerprint().c_str());
        return 0;
    }
    if (cmd == "enrol-code") {
        auto scopes = parseScopeList(scopesArg);
        if (!scopes)
            return die(scopes.error());
        auto code = store.createEnrolmentCode(*scopes, std::chrono::seconds(ttl), nowMs());
        if (!code)
            return die(code.error());
        std::string granted;
        for (int s : *scopes)
            granted += (granted.empty() ? "" : ",") + std::string(scopeName(s));
        std::printf("Enrolment code (one-time, valid %ld s): %s\nCompanion fingerprint: %s\nScopes: %s\n", ttl,
                    code->c_str(), store.fingerprint().c_str(), granted.c_str());
        return 0;
    }
    if (cmd == "list-controllers") {
        auto all = store.controllers();
        if (!all)
            return die(all.error());
        for (const auto& c : *all) {
            std::string scopes;
            for (int s : c.scopes)
                scopes += (scopes.empty() ? "" : ",") + std::string(scopeName(s));
            std::printf("%s  %-24s %s\n", c.fingerprint.c_str(), c.name.c_str(), scopes.c_str());
        }
        return 0;
    }
    if (cmd == "revoke") {
        if (auto s = store.revokeController(positional); !s)
            return die(s.error());
        std::puts("revoked");
        return 0;
    }
    if (cmd != "run")
        return usage(stderr);

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);  // inherited by server threads
    RelayServer server(config, store);
    auto port = server.start();
    if (!port)
        return die(port.error());
    int sig = 0;
    sigwait(&set, &sig);
    log::info("companion", "relay.stopping", {{"signal", sig}});
    server.stop();
    return 0;
}
