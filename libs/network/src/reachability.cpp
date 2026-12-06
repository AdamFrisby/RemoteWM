#include "remotewm/network/reachability.h"

#include <algorithm>

namespace remotewm::network {

const char* toString(ReachabilityState s) noexcept {
    switch (s) {
        case ReachabilityState::Unknown:
            return "unknown";
        case ReachabilityState::Probing:
            return "probing";
        case ReachabilityState::Reachable:
            return "reachable";
        case ReachabilityState::Unreachable:
            return "unreachable";
        case ReachabilityState::Waking:
            return "waking";
        case ReachabilityState::WakeSendFailed:
            return "wake_send_failed";
        case ReachabilityState::WakeTimedOut:
            return "wake_timed_out";
    }
    return "unknown";
}

Status WakePolicy::validate() const {
    using namespace std::chrono_literals;
    if (totalWindow < 1s || totalWindow > 30min)
        return fail(ErrorCode::InvalidArgument, "wake window out of range");
    if (probeInterval < 100ms || maxProbeInterval < probeInterval)
        return fail(ErrorCode::InvalidArgument, "probe interval out of range");
    if (firstProbeDelay < 0ms || firstProbeDelay > totalWindow)
        return fail(ErrorCode::InvalidArgument, "first probe delay out of range");
    if (probeBackoff < 1.0 || probeBackoff > 10.0)
        return fail(ErrorCode::InvalidArgument, "probe backoff out of range");
    if (packetResendInterval < 100ms)
        return fail(ErrorCode::InvalidArgument, "packet resend interval out of range");
    if (maxPacketBursts < 1 || maxPacketBursts > 100)
        return fail(ErrorCode::InvalidArgument, "packet burst count out of range");
    return {};
}

ReachabilityMachine::ReachabilityMachine(WakePolicy policy, NowFn now)
    : policy_(policy.validate() ? policy : WakePolicy{}), now_(std::move(now)) {}

ReachabilityMachine::Actions ReachabilityMachine::requestProbe() {
    if (state_ == ReachabilityState::Waking)
        return {};
    state_ = ReachabilityState::Probing;
    return {ReachabilityAction::Probe};
}

ReachabilityMachine::Actions ReachabilityMachine::requestWake() {
    if (state_ == ReachabilityState::Reachable || state_ == ReachabilityState::Waking)
        return {};
    const auto now = now_();
    state_ = ReachabilityState::Waking;
    wakeStart_ = now;
    currentProbeInterval_ = policy_.probeInterval;
    nextProbeAt_ = now + policy_.firstProbeDelay;
    nextPacketAt_ = now + policy_.packetResendInterval;
    burstsRequested_ = 1;
    burstsSent_ = 0;
    burstsFailed_ = 0;
    wakeProbesFailed_ = 0;
    lastWakeDuration_.reset();
    return {ReachabilityAction::SendWakePacket};
}

ReachabilityMachine::Actions ReachabilityMachine::onProbeResult(bool serviceReachable) {
    if (serviceReachable) {
        if (state_ == ReachabilityState::Waking)
            lastWakeDuration_ = std::chrono::duration_cast<std::chrono::milliseconds>(now_() - wakeStart_);
        state_ = ReachabilityState::Reachable;
        return {};
    }
    switch (state_) {
        case ReachabilityState::Waking:
            ++wakeProbesFailed_;
            return tick();  // may time out; the schedule drives the next probe
        case ReachabilityState::Probing:
        case ReachabilityState::Reachable:
        case ReachabilityState::Unknown:
            state_ = ReachabilityState::Unreachable;
            return {};
        case ReachabilityState::Unreachable:
        case ReachabilityState::WakeSendFailed:
        case ReachabilityState::WakeTimedOut:
            return {};  // keep the more informative terminal state
    }
    return {};
}

ReachabilityMachine::Actions ReachabilityMachine::onWakePacketResult(bool anyPacketSent) {
    if (state_ != ReachabilityState::Waking)
        return {};
    if (anyPacketSent) {
        ++burstsSent_;  // emission only: state stays Waking until a probe succeeds (WOL-002)
        return {};
    }
    ++burstsFailed_;
    // Nothing was ever emitted and nothing is pending: there is no point waiting 120 s.
    if (burstsSent_ == 0 && burstsFailed_ >= burstsRequested_)
        state_ = ReachabilityState::WakeSendFailed;
    return {};
}

ReachabilityMachine::Actions ReachabilityMachine::tick() {
    if (state_ != ReachabilityState::Waking)
        return {};
    const auto now = now_();
    if (now - wakeStart_ >= policy_.totalWindow) {
        state_ = ReachabilityState::WakeTimedOut;
        return {};
    }
    Actions actions;
    if (now >= nextPacketAt_ && burstsRequested_ < policy_.maxPacketBursts) {
        ++burstsRequested_;
        nextPacketAt_ = now + policy_.packetResendInterval;
        actions.push_back(ReachabilityAction::SendWakePacket);
    }
    if (now >= nextProbeAt_) {
        nextProbeAt_ = now + currentProbeInterval_;
        auto grown = std::chrono::milliseconds(static_cast<std::chrono::milliseconds::rep>(
            static_cast<double>(currentProbeInterval_.count()) * policy_.probeBackoff));
        currentProbeInterval_ = std::min(grown, policy_.maxProbeInterval);
        actions.push_back(ReachabilityAction::Probe);
    }
    return actions;
}

void ReachabilityMachine::cancelWake() {
    if (state_ == ReachabilityState::Waking)
        state_ = ReachabilityState::Unreachable;
}

void ReachabilityMachine::reset() {
    state_ = ReachabilityState::Unknown;
    burstsRequested_ = burstsSent_ = burstsFailed_ = wakeProbesFailed_ = 0;
    lastWakeDuration_.reset();
}

std::optional<ReachabilityMachine::TimePoint> ReachabilityMachine::nextDeadline() const {
    if (state_ != ReachabilityState::Waking)
        return std::nullopt;
    TimePoint d = std::min(nextProbeAt_, wakeStart_ + policy_.totalWindow);
    if (burstsRequested_ < policy_.maxPacketBursts)
        d = std::min(d, nextPacketAt_);
    return d;
}

std::optional<std::chrono::milliseconds> ReachabilityMachine::wakeElapsed() const {
    if (state_ != ReachabilityState::Waking)
        return std::nullopt;
    return std::chrono::duration_cast<std::chrono::milliseconds>(now_() - wakeStart_);
}

}  // namespace remotewm::network
