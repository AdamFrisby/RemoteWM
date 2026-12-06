#include <google/protobuf/util/json_util.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "companion_state.pb.h"
#include "relay.h"
#include "remotewm/base/legacy_paths.h"

namespace remotewm::companion {
namespace st = remotewm::companion::state::v1;

namespace {
std::filesystem::path xdg(const char* var, const char* fallback) {
    if (const char* v = std::getenv(var); v && v[0] == '/')
        return v;
    const char* home = std::getenv("HOME");
    return std::filesystem::path(home && home[0] ? home : "/nonexistent") / fallback;
}
}  // namespace

// Directories from before the RemoteWM rename (rws-companion) move over once, so enrolled controllers and the
// companion identity survive the upgrade.
std::filesystem::path defaultConfigPath() {
    const auto base = xdg("XDG_CONFIG_HOME", ".config");
    (void)migrateLegacyPath(base / "rws-companion", base / "remotewm-companion");
    return base / "remotewm-companion" / "config.json";
}
std::filesystem::path defaultStateDir() {
    const auto base = xdg("XDG_STATE_HOME", ".local/state");
    (void)migrateLegacyPath(base / "rws-companion", base / "remotewm-companion");
    return base / "remotewm-companion";
}

Status RelayConfig::validate() const {
    using namespace std::chrono_literals;
    if (name.empty() || name.size() > 64)
        return fail(ErrorCode::InvalidArgument, "name must be 1..64 chars");
    if (allowed.size() > 1024)
        return fail(ErrorCode::ResourceExhausted, "too many allowed endpoints");
    for (const auto& a : allowed)
        if (auto s = a.mac.validateWakeTarget(); !s)
            return s;
    if (maxWakesPerMinute < 1 || maxWakesPerMinute > 600 || maxWakesPerMinuteGlobal < 1 ||
        maxWakesPerMinuteGlobal > 6000)
        return fail(ErrorCode::InvalidArgument, "rate limit out of range");
    if (freshnessWindow < 1s || freshnessWindow > 10min)
        return fail(ErrorCode::InvalidArgument, "freshness window out of range");
    if (ioTimeout < 100ms || ioTimeout > 60s)
        return fail(ErrorCode::InvalidArgument, "io timeout out of range");
    if (maxConnections < 1 || maxConnections > 256)
        return fail(ErrorCode::InvalidArgument, "max connections out of range");
    if (maxTunnels < 0 || maxTunnels > maxConnections)
        return fail(ErrorCode::InvalidArgument, "max tunnels out of range");
    if (maxProjectionStartsPerMinute < 1 || maxProjectionStartsPerMinute > 600)
        return fail(ErrorCode::InvalidArgument, "projection start rate limit out of range");
    if (projectionOutputs.size() > 8)
        return fail(ErrorCode::ResourceExhausted, "too many projection outputs (max 8)");
    for (std::size_t i = 0; i < projectionOutputs.size(); ++i) {
        const auto& o = projectionOutputs[i];
        const bool nameOk = !o.name.empty() && o.name.size() <= 32 && std::ranges::all_of(o.name, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                   c == ' ';
        });
        if (!nameOk)
            return fail(ErrorCode::InvalidArgument, "projection output names must be 1..32 chars of [A-Za-z0-9 _-]");
        for (std::size_t j = 0; j < i; ++j)
            if (projectionOutputs[j].name == o.name)
                return fail(ErrorCode::InvalidArgument, "duplicate projection output name");
        if (o.sessionCommand.size() > 32)
            return fail(ErrorCode::InvalidArgument, "projection session command too long");
    }
    if (!seamlessAgentUnixSocket.empty() && seamlessAgentTcpPort != 0)
        return fail(ErrorCode::InvalidArgument,
                    "configure either seamless.agent_unix_socket or seamless.agent_tcp_port, not both");
    if (!seamlessAgentUnixSocket.empty() && (seamlessAgentUnixSocket[0] != '/' || seamlessAgentUnixSocket.size() > 100))
        return fail(ErrorCode::InvalidArgument,
                    "seamless.agent_unix_socket must be an absolute path of at most 100 chars");
    if (auto s = burst.validate(); !s)
        return s;
    if (auto s = stream.validate(); !s)
        return s;
    return {};
}

Result<RelayConfig> RelayConfig::fromJson(const std::string& text) {
    if (text.size() > 1024 * 1024)
        return fail(ErrorCode::ResourceExhausted, "config file too large");
    st::ConfigFile f;
    // Unknown keys are errors on purpose: a typo must not silently fall back to a default.
    if (auto status = google::protobuf::util::JsonStringToMessage(text, &f); !status.ok())
        return fail(ErrorCode::InvalidArgument, "config: " + status.ToString());
    RelayConfig c;
    if (!f.name().empty())
        c.name = f.name();
    if (!f.listen_address().empty())
        c.listenAddress = f.listen_address();
    if (f.port() > 65535)
        return fail(ErrorCode::InvalidArgument, "config: port out of range");
    if (f.port() != 0)
        c.port = static_cast<std::uint16_t>(f.port());
    for (const auto& e : f.allowed_endpoints()) {
        auto mac = wol::MacAddress::parse(e.mac());
        if (!mac)
            return std::unexpected(mac.error());
        c.allowed.push_back({*mac, e.name()});
    }
    const auto& w = f.wake();
    if (w.ports_size() > 0) {
        c.wakePorts.clear();
        for (auto p : w.ports()) {
            if (p == 0 || p > 65535)
                return fail(ErrorCode::InvalidArgument, "config: wake port out of range");
            c.wakePorts.push_back(static_cast<std::uint16_t>(p));
        }
    }
    c.wakeInterface = w.interface();
    if (w.has_interface_broadcasts())
        c.interfaceBroadcasts = w.interface_broadcasts();
    c.limitedBroadcast = w.limited_broadcast();
    c.wakeAddresses.assign(w.addresses().begin(), w.addresses().end());
    if (w.bursts() != 0)
        c.burst.bursts = static_cast<int>(std::min<std::uint32_t>(w.bursts(), 1000));
    if (w.has_burst_interval_ms())
        c.burst.interval = std::chrono::milliseconds(std::min<std::uint32_t>(w.burst_interval_ms(), 1'000'000));
    const auto& l = f.limits();
    auto bounded = [](std::uint32_t v) { return static_cast<int>(std::min<std::uint32_t>(v, 100'000'000)); };
    if (l.wakes_per_minute_per_controller())
        c.maxWakesPerMinute = bounded(l.wakes_per_minute_per_controller());
    if (l.wakes_per_minute_global())
        c.maxWakesPerMinuteGlobal = bounded(l.wakes_per_minute_global());
    if (l.freshness_window_ms())
        c.freshnessWindow = std::chrono::milliseconds(bounded(l.freshness_window_ms()));
    if (l.max_connections())
        c.maxConnections = bounded(l.max_connections());
    if (l.max_tunnels())
        c.maxTunnels = bounded(l.max_tunnels());
    if (l.projection_starts_per_minute())
        c.maxProjectionStartsPerMinute = bounded(l.projection_starts_per_minute());
    const auto& pr = f.projection();
    for (const auto& o : pr.outputs())
        c.projectionOutputs.push_back({o.name(), {o.session_command().begin(), o.session_command().end()}});
    if (!pr.xvnc_path().empty())
        c.xvncPath = pr.xvnc_path();
    if (!pr.vncpasswd_path().empty())
        c.vncpasswdPath = pr.vncpasswd_path();
    if (!pr.vncconfig_path().empty())
        c.vncconfigPath = pr.vncconfig_path();
    c.projectionRuntimeDir = pr.runtime_dir();
    c.seamlessAgentUnixSocket = f.seamless().agent_unix_socket();
    if (f.seamless().agent_tcp_port() > 65535)
        return fail(ErrorCode::InvalidArgument, "config: seamless agent port out of range");
    c.seamlessAgentTcpPort = static_cast<std::uint16_t>(f.seamless().agent_tcp_port());
    if (f.has_stream()) {
        const auto& sc = f.stream();
        c.stream.enabled = sc.enabled();
        c.stream.display = sc.display();
        c.stream.hostPath = sc.host_path();
        c.stream.greeterSocket = sc.greeter_socket();
        if (sc.udp_port() > 65535)
            return fail(ErrorCode::InvalidArgument, "config: stream.udp_port out of range");
        c.stream.udpPort = static_cast<std::uint16_t>(sc.udp_port());
        if (!sc.codec().empty())
            c.stream.codec = sc.codec();
        if (sc.max_sessions())
            c.stream.maxSessions = static_cast<int>(std::min<std::uint32_t>(sc.max_sessions(), 1000));
        if (sc.max_fps())
            c.stream.maxFps = std::min<std::uint32_t>(sc.max_fps(), 100000);
    }
    if (auto s = c.validate(); !s)
        return std::unexpected(s.error());
    return c;
}

Result<RelayConfig> RelayConfig::loadFile(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in)
        return fail(ErrorCode::NotFound, "cannot read config file " + path.string());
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
    "max_connections": 32,
    "max_tunnels": 8,
    "projection_starts_per_minute": 20
  },
  "projection": {
    "outputs": [
      { "name": "build", "session_command": ["openbox-session"] }
    ]
  },
  "seamless": {
    "agent_unix_socket": ""
  },
  "stream": {
    "enabled": true,
    "display": ":0",
    "udp_port": 0,
    "codec": "tiles-zstd",
    "max_sessions": 2
  }
}
)";
}

}  // namespace remotewm::companion
