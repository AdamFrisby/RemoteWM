#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include <google/protobuf/util/json_util.h>

#include "companion_state.pb.h"

#include "relay.h"

namespace rws::companion {
namespace st = rws::companion::state::v1;

namespace {
std::filesystem::path xdg(const char* var, const char* fallback) {
    if (const char* v = std::getenv(var); v && v[0] == '/') return v;
    const char* home = std::getenv("HOME");
    return std::filesystem::path(home && home[0] ? home : "/nonexistent") / fallback;
}
const char* const kScopeNames[] = {"",              "health",        "relay.wake",   "notification.read", "audio.capture",
                                   "file.transfer", "power",         "process.job",  "session.state",     "vdesktop.enumerate",
                                   "vdesktop.project", "voutput.manage"};
}  // namespace

std::filesystem::path defaultConfigPath() { return xdg("XDG_CONFIG_HOME", ".config") / "rws-companion" / "config.json"; }
std::filesystem::path defaultStateDir() { return xdg("XDG_STATE_HOME", ".local/state") / "rws-companion"; }

const char* scopeName(int scope) noexcept { return scope >= 1 && scope <= 11 ? kScopeNames[scope] : "unknown"; }
int scopeFromName(std::string_view name) noexcept {
    for (int i = 1; i <= 11; ++i)
        if (name == kScopeNames[i]) return i;
    return 0;
}
bool scopeImplemented(int scope) noexcept { return scope == 1 || scope == 2; }

Status RelayConfig::validate() const {
    using namespace std::chrono_literals;
    if (name.empty() || name.size() > 64) return fail(ErrorCode::InvalidArgument, "name must be 1..64 chars");
    if (allowed.size() > 1024) return fail(ErrorCode::ResourceExhausted, "too many allowed endpoints");
    for (const auto& a : allowed)
        if (auto s = a.mac.validateWakeTarget(); !s) return s;
    if (maxWakesPerMinute < 1 || maxWakesPerMinute > 600 || maxWakesPerMinuteGlobal < 1 || maxWakesPerMinuteGlobal > 6000)
        return fail(ErrorCode::InvalidArgument, "rate limit out of range");
    if (freshnessWindow < 1s || freshnessWindow > 10min) return fail(ErrorCode::InvalidArgument, "freshness window out of range");
    if (ioTimeout < 100ms || ioTimeout > 60s) return fail(ErrorCode::InvalidArgument, "io timeout out of range");
    if (maxConnections < 1 || maxConnections > 256) return fail(ErrorCode::InvalidArgument, "max connections out of range");
    if (auto s = burst.validate(); !s) return s;
    return {};
}

Result<RelayConfig> RelayConfig::fromJson(const std::string& text) {
    if (text.size() > 1024 * 1024) return fail(ErrorCode::ResourceExhausted, "config file too large");
    st::ConfigFile f;
    // Unknown keys are errors on purpose: a typo must not silently fall back to a default.
    if (auto status = google::protobuf::util::JsonStringToMessage(text, &f); !status.ok())
        return fail(ErrorCode::InvalidArgument, "config: " + status.ToString());
    RelayConfig c;
    if (!f.name().empty()) c.name = f.name();
    if (!f.listen_address().empty()) c.listenAddress = f.listen_address();
    if (f.port() > 65535) return fail(ErrorCode::InvalidArgument, "config: port out of range");
    if (f.port() != 0) c.port = static_cast<std::uint16_t>(f.port());
    for (const auto& e : f.allowed_endpoints()) {
        auto mac = wol::MacAddress::parse(e.mac());
        if (!mac) return std::unexpected(mac.error());
        c.allowed.push_back({*mac, e.name()});
    }
    const auto& w = f.wake();
    if (w.ports_size() > 0) {
        c.wakePorts.clear();
        for (auto p : w.ports()) {
            if (p == 0 || p > 65535) return fail(ErrorCode::InvalidArgument, "config: wake port out of range");
            c.wakePorts.push_back(static_cast<std::uint16_t>(p));
        }
    }
    c.wakeInterface = w.interface();
    if (w.has_interface_broadcasts()) c.interfaceBroadcasts = w.interface_broadcasts();
    c.limitedBroadcast = w.limited_broadcast();
    c.wakeAddresses.assign(w.addresses().begin(), w.addresses().end());
    if (w.bursts() != 0) c.burst.bursts = static_cast<int>(std::min<std::uint32_t>(w.bursts(), 1000));
    if (w.has_burst_interval_ms()) c.burst.interval = std::chrono::milliseconds(std::min<std::uint32_t>(w.burst_interval_ms(), 1'000'000));
    const auto& l = f.limits();
    auto bounded = [](std::uint32_t v) { return static_cast<int>(std::min<std::uint32_t>(v, 100'000'000)); };
    if (l.wakes_per_minute_per_controller()) c.maxWakesPerMinute = bounded(l.wakes_per_minute_per_controller());
    if (l.wakes_per_minute_global()) c.maxWakesPerMinuteGlobal = bounded(l.wakes_per_minute_global());
    if (l.freshness_window_ms()) c.freshnessWindow = std::chrono::milliseconds(bounded(l.freshness_window_ms()));
    if (l.max_connections()) c.maxConnections = bounded(l.max_connections());
    if (auto s = c.validate(); !s) return std::unexpected(s.error());
    return c;
}

Result<RelayConfig> RelayConfig::loadFile(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in) return fail(ErrorCode::NotFound, "cannot read config file " + path.string());
    std::stringstream ss;
    ss << in.rdbuf();
    return fromJson(ss.str());
}

std::string RelayConfig::exampleJson() {
    return R"({
  "name": "study-relay",
  "listen_address": "0.0.0.0",
  "port": 47810,
  "allowed_endpoints": [
    { "mac": "00:11:22:33:44:55", "name": "build-server" }
  ],
  "wake": {
    "ports": [9, 7],
    "interface": "",
    "interface_broadcasts": true,
    "limited_broadcast": false,
    "addresses": [],
    "bursts": 3,
    "burst_interval_ms": 150
  },
  "limits": {
    "wakes_per_minute_per_controller": 6,
    "wakes_per_minute_global": 30,
    "freshness_window_ms": 30000,
    "max_connections": 16
  }
}
)";
}

}  // namespace rws::companion
