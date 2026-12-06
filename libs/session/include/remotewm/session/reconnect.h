// Reconnect policy (design §14.4, SES-004..006): bounded exponential backoff
// with jitter, stop conditions and attempt accounting. Pure: time is passed in
// and the RNG is injectable, so behaviour is deterministic under test.
#pragma once
#include <chrono>
#include <functional>
#include <string_view>
#include <vector>

namespace remotewm::session {

using Millis = std::chrono::milliseconds;

// §14.4 retry categories (+ user disconnect / worker crash).
enum class FailureCategory {
    NetworkUnavailable,     // retry
    HostSleeping,           // wake, then retry
    CredentialRejected,     // stop -> AuthRequired
    CertificateChanged,     // stop -> IdentityBlocked
    ServerBusy,             // retry slowly with visible reason (also licence denied)
    ProtocolIncompatible,   // stop
    RemoteLogout,           // retry only if policy creates a new session
    UserDisconnect,         // stop
    WorkerCrashed,          // retry (fresh worker)
};
std::string_view toString(FailureCategory) noexcept;

enum class ReconnectAction {
    Retry,
    WakeThenRetry,
    StopAuthRequired,
    StopIdentityBlocked,
    Stop,           // incompatible / user disconnect / remote logout without policy / disabled
    StopExhausted,  // maxAttempts reached -> Offline ("policy exhausted")
};
std::string_view toString(ReconnectAction) noexcept;
constexpr bool isRetry(ReconnectAction a) noexcept {
    return a == ReconnectAction::Retry || a == ReconnectAction::WakeThenRetry;
}

struct ReconnectPolicy {
    // §14.4: 0.5 s, 1 s, 2 s, 4 s, 8 s, 15 s, 30 s, then 60 s.
    std::vector<Millis> schedule{Millis{500},  Millis{1000},  Millis{2000},  Millis{4000},
                                 Millis{8000}, Millis{15000}, Millis{30000}, Millis{60000}};
    double jitterFraction = 0.2;   // delay is base * (1 ± jitterFraction), clamped to [minDelay, maxDelay]
    Millis minDelay{100};
    Millis maxDelay{60000};        // hard upper bound, jitter included
    Millis slowRetryFloor{30000};  // ServerBusy never retries faster than this
    Millis stableInterval{30000};  // connection must last this long to reset the attempt counter
    int maxAttempts = 0;           // 0 = unlimited attempts (delays stay bounded)
    bool enabled = true;
    bool newSessionAfterRemoteLogout = false;
};

struct ReconnectDecision {
    ReconnectAction action = ReconnectAction::Stop;
    Millis delay{0};       // wait before the attempt (0 for stop actions)
    int attempt = 0;       // 1-based number of the attempt this decision schedules (0 for stops)
    std::string_view reason;  // stable, user-presentable short reason
};

// Unjittered base delay for a 1-based attempt number (saturates at the last entry).
Millis baseDelay(const ReconnectPolicy&, int attempt) noexcept;

class ReconnectScheduler {
public:
    // rng returns a uniform double in [0, 1). Defaults to a private PRNG.
    using Rng = std::function<double()>;
    explicit ReconnectScheduler(ReconnectPolicy policy = {}, Rng rng = {});

    // A failure / drop was observed at monotonic time `now`.
    ReconnectDecision onFailure(FailureCategory, Millis now);
    // Transport became fully connected at `now`.
    void onConnected(Millis now) noexcept;
    // Explicit reset (user pressed reconnect, identity accepted, credentials fixed).
    void reset() noexcept;

    int attempts() const noexcept { return attempts_; }           // attempts scheduled since last reset
    int totalAttempts() const noexcept { return totalAttempts_; }  // lifetime, never reset
    bool stopped() const noexcept { return stopped_; }             // a stop decision is latched until reset()
    const ReconnectPolicy& policy() const noexcept { return policy_; }

private:
    ReconnectDecision stop(ReconnectAction, std::string_view reason) noexcept;

    ReconnectPolicy policy_;
    Rng rng_;
    int attempts_ = 0;
    int totalAttempts_ = 0;
    bool stopped_ = false;
    bool connected_ = false;
    Millis connectedAt_{0};
};

}  // namespace remotewm::session
