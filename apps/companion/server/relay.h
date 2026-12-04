// rws-companion relay internals: configuration, persistent state, request handling.
// Built as a static library so the integration test can run the relay in-process.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rws/base/result.h"
#include "rws/wol/sender.h"
#include "tls.h"

namespace rws::companion {

inline constexpr const char* kVersion = "0.1.0";
inline constexpr std::uint16_t kDefaultPort = 47810;

struct AllowedEndpoint {
    wol::MacAddress mac;
    std::string name;
};

struct RelayConfig {
    std::string name = "rws-companion";
    std::string listenAddress = "0.0.0.0";
    std::uint16_t port = kDefaultPort;
    std::vector<AllowedEndpoint> allowed;  // ONLY these MACs may ever be woken

    // Emission policy is fixed by the relay operator; requests cannot choose addresses or
    // payloads ("no arbitrary packet forwarding", §18.3).
    std::vector<std::uint16_t> wakePorts{9, 7};
    std::string wakeInterface;
    bool interfaceBroadcasts = true;
    bool limitedBroadcast = false;
    std::vector<std::string> wakeAddresses;
    std::vector<wol::UdpTarget> explicitTargets;
    wol::BurstPolicy burst;

    int maxWakesPerMinute = 6;         // per enrolled controller
    int maxWakesPerMinuteGlobal = 30;  // across all controllers
    std::chrono::milliseconds freshnessWindow{30'000};
    std::chrono::milliseconds ioTimeout{5'000};
    int maxConnections = 16;

    Status validate() const;
    static Result<RelayConfig> fromJson(const std::string& text);
    static Result<RelayConfig> loadFile(const std::filesystem::path& path);
    static std::string exampleJson();
};

std::filesystem::path defaultConfigPath();  // $XDG_CONFIG_HOME/rws-companion/config.json
std::filesystem::path defaultStateDir();    // $XDG_STATE_HOME/rws-companion

// Scope names used in the CLI/state files; numeric values are companion.proto Scope.
const char* scopeName(int scope) noexcept;
int scopeFromName(std::string_view name) noexcept;  // 0 if unknown
bool scopeImplemented(int scope) noexcept;

struct Controller {
    std::string fingerprint;
    std::string name;
    std::vector<int> scopes;
    std::int64_t enrolledAtUnixMs = 0;
    bool has(int scope) const;
};

// Files (all 0600 inside a 0700 directory): cert.pem, key.pem, companion_id,
// controllers.json, pending_enrolments.json, audit.log. Cross-process safe via flock.
class StateStore {
public:
    explicit StateStore(std::filesystem::path dir);
    Status init(const std::string& companionName);

    const tls::Identity& identity() const noexcept { return identity_; }
    const std::string& companionId() const noexcept { return companionId_; }
    const std::string& fingerprint() const noexcept { return fingerprint_; }
    const std::filesystem::path& dir() const noexcept { return dir_; }

    Result<std::vector<Controller>> controllers() const;
    Result<Controller> findController(const std::string& fingerprint) const;  // NotFound
    Status revokeController(const std::string& fingerprintPrefix);

    // Returns the one-time code to show to the user (never stored: only its derived key is).
    Result<std::string> createEnrolmentCode(const std::vector<int>& scopes, std::chrono::seconds ttl, std::int64_t nowUnixMs);
    // Consumes a pending enrolment whose proof matches. Unauthenticated otherwise (and the
    // failure is counted against all pending codes; 5 failures invalidate a code).
    Result<Controller> completeEnrolment(const tls::Bytes32& exporter, std::string_view clientProof,
                                         const std::string& controllerFingerprint, const std::string& controllerName,
                                         std::int64_t nowUnixMs, tls::Bytes32& serverProofOut);

    void audit(const std::string& jsonLine) const;

private:
    std::filesystem::path dir_;
    tls::Identity identity_;
    std::string companionId_;
    std::string fingerprint_;
};

class RelayServer {
public:
    using NowFn = std::function<std::int64_t()>;  // unix ms
    RelayServer(RelayConfig config, StateStore& store, NowFn now = {});
    ~RelayServer();
    Result<std::uint16_t> start();  // bound port (config.port may be 0 = ephemeral)
    void stop();

private:
    struct Outcome;
    void acceptLoop();
    void serve(int fd, std::string peerAddress);
    std::string handle(const std::string& requestBytes, tls::Connection& conn, const std::string& peerAddress);

    RelayConfig config_;
    StateStore& store_;
    NowFn now_;
    std::shared_ptr<tls::Context> ctx_;
    int listenFd_ = -1;
    std::atomic<bool> stopping_{false};
    std::thread acceptThread_;
    std::mutex mutex_;
    std::condition_variable idle_;
    int active_ = 0;
    std::map<std::string, std::int64_t> seenNonces_;            // fp+nonce -> forget-after
    std::map<std::string, std::deque<std::int64_t>> wakeTimes_;  // per controller
    std::deque<std::int64_t> wakeTimesGlobal_;
};

}  // namespace rws::companion
