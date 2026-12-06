// Endpoint reachability / wake state machine (design §18.4, WOL-002, WOL-003).
// Pure logic: no sockets, no threads, injectable clock. The owner feeds events and
// executes the returned actions (send wake packets, run a TCP probe), then calls
// tick() no later than nextDeadline().
#pragma once
#include <chrono>
#include <functional>
#include <optional>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::network {

enum class ReachabilityState {
    Unknown,         // never probed
    Probing,         // a probe was requested, no verdict yet
    Reachable,       // protocol port accepted a TCP connection
    Unreachable,     // last probe failed
    Waking,          // wake requested; packets may have been sent; NOT yet proven awake
    WakeSendFailed,  // no wake packet could be emitted at all (local/relay failure)
    WakeTimedOut,    // bounded wake window elapsed without a successful probe
};
const char* toString(ReachabilityState) noexcept;

enum class ReachabilityAction {
    Probe,           // run a TCP probe and report via onProbeResult()
    SendWakePacket,  // emit a wake burst (direct or relay) and report via onWakePacketResult()
};

struct WakePolicy {
    std::chrono::milliseconds totalWindow{120'000};       // §18.4 default 120 s
    std::chrono::milliseconds firstProbeDelay{2'000};
    std::chrono::milliseconds probeInterval{2'000};       // grows by probeBackoff up to maxProbeInterval
    double probeBackoff = 1.5;
    std::chrono::milliseconds maxProbeInterval{10'000};
    std::chrono::milliseconds packetResendInterval{10'000};
    int maxPacketBursts = 6;
    Status validate() const;
};

class ReachabilityMachine {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using NowFn = std::function<TimePoint()>;
    using Actions = std::vector<ReachabilityAction>;

    explicit ReachabilityMachine(WakePolicy policy = {}, NowFn now = [] { return Clock::now(); });

    ReachabilityState state() const noexcept { return state_; }

    Actions requestProbe();                   // ignored while Waking (schedule owns probing)
    Actions requestWake();                    // no-op if Reachable or already Waking
    Actions onProbeResult(bool serviceReachable);
    Actions onWakePacketResult(bool anyPacketSent);
    Actions tick();
    void cancelWake();                        // Waking -> Unreachable
    void reset();                             // -> Unknown

    std::optional<TimePoint> nextDeadline() const;  // only while Waking
    // Diagnostics for honest status text.
    int wakeBurstsRequested() const noexcept { return burstsRequested_; }
    int wakeBurstsSent() const noexcept { return burstsSent_; }
    int wakeProbesFailed() const noexcept { return wakeProbesFailed_; }
    std::optional<std::chrono::milliseconds> lastWakeDuration() const noexcept { return lastWakeDuration_; }
    std::optional<std::chrono::milliseconds> wakeElapsed() const;

private:
    WakePolicy policy_;
    NowFn now_;
    ReachabilityState state_ = ReachabilityState::Unknown;
    TimePoint wakeStart_{};
    TimePoint nextProbeAt_{};
    TimePoint nextPacketAt_{};
    std::chrono::milliseconds currentProbeInterval_{0};
    int burstsRequested_ = 0;
    int burstsSent_ = 0;
    int burstsFailed_ = 0;
    int wakeProbesFailed_ = 0;
    std::optional<std::chrono::milliseconds> lastWakeDuration_;
};

}  // namespace remotewm::network
