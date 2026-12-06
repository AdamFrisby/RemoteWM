// rws-host's companion server side (design §31, apps/companion/README.md): the SAME wire protocol, enrolment,
// pinning, scopes and audit as rws-companion, portable, for an endpoint where the seamless agent runs in-process.
//
//   - TLS 1.3, mutually pinned self-signed Ed25519 certificates (apps/companion/common/tls.h);
//   - enrolment with a one-time code bound to the TLS channel (StateStore::completeEnrolment);
//   - scopes implemented by rws-host: `health` and `seamless` (hostScopeImplemented). Everything else
//     (relay.wake, vdesktop.*, voutput.manage, ...) answers STATUS_UNSUPPORTED and cannot be granted;
//     projection_capabilities answers honestly "Unsupported" with the permission fields;
//   - `open_tunnel{seamless_agent}`: authorised (enrolled -> `seamless` scope -> tunnel limit), then the TLS
//     connection becomes the agent stream. The other end is NOT a socket anybody can connect to: it is one end
//     of an in-process socket pair whose other end is handed to the agent engine (TunnelSink). Revoking the
//     controller or its scope closes the stream within ~2 s.
//   - nothing else listens: the only listening socket is this mTLS port.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "rws/base/result.h"
#include "rws/host/backend.h"
#include "stream_service.h"

namespace rws::companion {
class StateStore;
namespace tls {
class Context;
class Connection;
}  // namespace tls
}  // namespace rws::companion

namespace rws::host {

inline constexpr const char* kHostVersion = "0.1.0";
inline constexpr std::uint16_t kDefaultHostPort = 47810;

// Scopes rws-host implements (companion.proto numbering): health (1), seamless (12) and stream (13, ADR 0013).
bool hostScopeImplemented(int scope) noexcept;

struct HostServerConfig {
    std::string name = "rws-host";
    std::string listenAddress = "0.0.0.0";
    std::uint16_t port = kDefaultHostPort;  // 0 = ephemeral (tests)
    std::chrono::milliseconds ioTimeout{5000};
    int maxConnections = 32;  // includes tunnels
    int maxTunnels = 8;
    // RemoteWM native stream (ADR 0013): on by default for rws-host (config section "stream" overrides).
    companion::StreamConfig stream = [] {
        companion::StreamConfig c;
        c.enabled = true;
        return c;
    }();
    Status validate() const;
};

// Loads %LOCALAPPDATA%\RWS Host\config.json-style files (the rws-companion config format, proto3 JSON; only
// name, listen_address, port and limits.max_connections / max_tunnels are meaningful for rws-host; sections it
// does not implement are rejected so nobody believes they took effect). NotFound when the file is missing.
Result<HostServerConfig> loadHostConfig(const std::string& path);

class HostCompanionServer {
public:
    using NowFn = std::function<std::int64_t()>;  // unix ms
    // Called on a connection thread with the engine's end of a new seamless stream and the enrolled controller's
    // (sanitised) name. Return false to refuse (the controller then sees the stream close).
    using TunnelSink = std::function<bool(SocketHandle engineEnd, const std::string& controllerName)>;

    HostCompanionServer(HostServerConfig config, companion::StateStore& store, TunnelSink seamless, NowFn now = {});
    ~HostCompanionServer();
    // The platform's stream sender (start_stream). Without one, start_stream answers Unsupported. Before start().
    void setStreamService(std::shared_ptr<companion::IStreamService> s) { stream_ = std::move(s); }
    Result<std::uint16_t> start();  // the bound port
    void stop();                    // closes the listener and every connection (tunnels included), waits for them

private:
    struct Tunnel;
    void acceptLoop();
    void serve(SocketHandle fd, std::string peer);
    std::string handle(const std::string& request, companion::tls::Connection& conn, const std::string& peer, Tunnel& tunnel);
    void runTunnel(companion::tls::Connection& conn, Tunnel& tunnel, const std::string& peer, bool relayable);

    HostServerConfig config_;
    companion::StateStore& store_;
    TunnelSink sink_;
    NowFn now_;
    std::shared_ptr<companion::tls::Context> ctx_;
    SocketHandle listen_ = kInvalidSocket;
    std::atomic<bool> stopping_{false};
    std::thread acceptThread_;
    std::mutex mutex_;
    std::condition_variable idle_;
    int active_ = 0;
    int tunnels_ = 0;
    std::shared_ptr<companion::IStreamService> stream_;
};

}  // namespace rws::host
