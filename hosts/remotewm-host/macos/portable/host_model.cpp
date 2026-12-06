#include "host_model.h"

#include <cerrno>
#include <cstdlib>

namespace remotewm::host::mac {

std::uint64_t memAvailable(const VmPages& vm, std::uint64_t pageSize, std::uint64_t memTotal) {
    const std::uint64_t app = vm.internal > vm.purgeable ? vm.internal - vm.purgeable : 0;
    const std::uint64_t usedPages = app + vm.wired + vm.compressor;
    if (pageSize == 0) return 0;
    if (usedPages > memTotal / pageSize) return 0;
    return memTotal - usedPages * pageSize;
}

CpuTicks cpuTicks(std::uint32_t user, std::uint32_t system, std::uint32_t idle, std::uint32_t nice) {
    const std::uint64_t busy = static_cast<std::uint64_t>(user) + system + nice;
    return CpuTicks{busy, busy + idle};
}

std::string captureUnavailableReason(const Permissions& p) {
    if (p.screenRecording) return {};
    return "screen_recording_permission_required: allow RemoteWM Host in System Settings > Privacy & Security > "
           "Screen Recording (or Screen & System Audio Recording), then restart RemoteWM Host";
}

std::string inputUnavailableReason(const Permissions& p) {
    if (p.accessibility) return {};
    return "accessibility_permission_required: allow RemoteWM Host in System Settings > Privacy & Security > Accessibility";
}

std::string describe(const Permissions& p) {
    return std::string("screen recording: ") + (p.screenRecording ? "granted" : "NOT granted") +
           ", accessibility: " + (p.accessibility ? "granted" : "NOT granted");
}

CommandLine parseCommandLine(const std::vector<std::string>& args) {
    CommandLine c;
    auto setError = [&](std::string e) {
        if (c.error.empty()) c.error = std::move(e);
    };
    auto number = [&](const std::string& s, long lo, long hi, const char* what) -> long {
        errno = 0;
        char* end = nullptr;
        const long v = std::strtol(s.c_str(), &end, 10);
        if (s.empty() || errno != 0 || !end || *end != '\0' || v < lo || v > hi) {
            setError(std::string("invalid ") + what);
            return lo;
        }
        return v;
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= args.size()) {
                setError(a + " needs a value");
                return {};
            }
            return args[++i];
        };
        if (a.starts_with("-psn_")) continue;
        if (a == "--out") c.outFile = next();
        else if (a == "--scopes") c.scopes = next();
        else if (a == "--ttl") c.ttl = number(next(), 30, 86400, "--ttl");
        else if (a == "--port") c.port = static_cast<int>(number(next(), 1, 65535, "--port"));
        else if (a == "--no-start") c.start = false;
        else if (a == "--purge") c.purge = true;
        else if (a == "-h") c.command = c.command.empty() ? "--help" : c.command;
        else if (a.starts_with("--") && c.command.empty()) c.command = a;
        else if (!a.starts_with("-") && c.positional.empty()) c.positional = a;
        else setError("unexpected argument: " + a);
    }
    if (c.command == "--run") c.command.clear();
    static const char* kKnown[] = {"",           "--install",          "--uninstall",          "--enrol",   "--list-controllers",
                                   "--revoke",   "--fingerprint",      "--status",             "--version", "--help",
                                   "--permissions", "--register-login-item", "--unregister-login-item"};
    bool known = false;
    for (const char* k : kKnown) known = known || c.command == k;
    if (!known) setError("unknown command: " + c.command);
    if (c.command == "--revoke" && c.positional.empty()) setError("--revoke needs a fingerprint");
    if (c.command != "--revoke" && !c.positional.empty()) setError("unexpected argument: " + c.positional);
    return c;
}

}  // namespace remotewm::host::mac
