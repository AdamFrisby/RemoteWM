#include "remotewm/session/reconnect.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <random>

namespace remotewm::session {

std::string_view toString(FailureCategory c) noexcept {
    switch (c) {
        case FailureCategory::NetworkUnavailable:
            return "network_unavailable";
        case FailureCategory::HostSleeping:
            return "host_sleeping";
        case FailureCategory::CredentialRejected:
            return "credential_rejected";
        case FailureCategory::CertificateChanged:
            return "certificate_changed";
        case FailureCategory::ServerBusy:
            return "server_busy";
        case FailureCategory::ProtocolIncompatible:
            return "protocol_incompatible";
        case FailureCategory::RemoteLogout:
            return "remote_logout";
        case FailureCategory::UserDisconnect:
            return "user_disconnect";
        case FailureCategory::WorkerCrashed:
            return "worker_crashed";
    }
    return "unknown";
}

std::string_view toString(ReconnectAction a) noexcept {
    switch (a) {
        case ReconnectAction::Retry:
            return "retry";
        case ReconnectAction::WakeThenRetry:
            return "wake_then_retry";
        case ReconnectAction::StopAuthRequired:
            return "stop_auth_required";
        case ReconnectAction::StopIdentityBlocked:
            return "stop_identity_blocked";
        case ReconnectAction::Stop:
            return "stop";
        case ReconnectAction::StopExhausted:
            return "stop_exhausted";
    }
    return "stop";
}

Millis baseDelay(const ReconnectPolicy& p, int attempt) noexcept {
    if (p.schedule.empty())
        return p.maxDelay;
    const std::size_t idx = static_cast<std::size_t>(std::max(attempt, 1) - 1);
    return p.schedule[std::min(idx, p.schedule.size() - 1)];
}

ReconnectScheduler::ReconnectScheduler(ReconnectPolicy policy, Rng rng)
    : policy_(std::move(policy)), rng_(std::move(rng)) {
    policy_.jitterFraction = std::clamp(policy_.jitterFraction, 0.0, 1.0);
    if (policy_.maxDelay < policy_.minDelay)
        policy_.maxDelay = policy_.minDelay;
    if (!rng_) {
        auto engine = std::make_shared<std::mt19937_64>(std::random_device{}());
        rng_ = [engine] { return std::uniform_real_distribution<double>(0.0, 1.0)(*engine); };
    }
}

ReconnectDecision ReconnectScheduler::stop(ReconnectAction action, std::string_view reason) noexcept {
    stopped_ = true;
    connected_ = false;
    return ReconnectDecision{action, Millis{0}, 0, reason};
}

void ReconnectScheduler::onConnected(Millis now) noexcept {
    connected_ = true;
    connectedAt_ = now;
    stopped_ = false;
}

void ReconnectScheduler::reset() noexcept {
    attempts_ = 0;
    stopped_ = false;
    connected_ = false;
}

ReconnectDecision ReconnectScheduler::onFailure(FailureCategory category, Millis now) {
    // "Reset after a stable connection interval": a connection that dropped
    // quickly does NOT reset the backoff, so a flapping endpoint is not hammered.
    if (connected_ && now - connectedAt_ >= policy_.stableInterval)
        attempts_ = 0;
    connected_ = false;

    switch (category) {
        case FailureCategory::CredentialRejected:
            return stop(ReconnectAction::StopAuthRequired, "Authentication required");
        case FailureCategory::CertificateChanged:
            return stop(ReconnectAction::StopIdentityBlocked, "Identity changed");
        case FailureCategory::ProtocolIncompatible:
            return stop(ReconnectAction::Stop, "Protocol incompatible");
        case FailureCategory::UserDisconnect:
            return stop(ReconnectAction::Stop, "Disconnected by user");
        case FailureCategory::RemoteLogout:
            if (!policy_.newSessionAfterRemoteLogout)
                return stop(ReconnectAction::Stop, "Remote session logged out");
            break;
        default:
            break;
    }
    // A latched stop (auth / identity / user) is never overridden by a later
    // transient failure; only reset() or a successful connection clears it.
    if (stopped_)
        return ReconnectDecision{ReconnectAction::Stop, Millis{0}, 0, "Reconnect stopped"};
    if (!policy_.enabled)
        return stop(ReconnectAction::Stop, "Automatic reconnect disabled");
    if (policy_.maxAttempts > 0 && attempts_ >= policy_.maxAttempts)
        return stop(ReconnectAction::StopExhausted, "Reconnect attempts exhausted");

    ++attempts_;
    ++totalAttempts_;
    const double base = static_cast<double>(baseDelay(policy_, attempts_).count());
    double u = rng_();
    if (!(u >= 0.0))
        u = 0.0;  // also handles NaN
    if (u > 1.0)
        u = 1.0;
    double ms = base * (1.0 + policy_.jitterFraction * (2.0 * u - 1.0));
    if (category == FailureCategory::ServerBusy)
        ms = std::max(ms, static_cast<double>(policy_.slowRetryFloor.count()));
    ms = std::clamp(ms, static_cast<double>(policy_.minDelay.count()), static_cast<double>(policy_.maxDelay.count()));

    ReconnectDecision d;
    d.delay = Millis{static_cast<Millis::rep>(std::llround(ms))};
    d.attempt = attempts_;
    switch (category) {
        case FailureCategory::HostSleeping:
            d.action = ReconnectAction::WakeThenRetry;
            d.reason = "Endpoint sleeping";
            break;
        case FailureCategory::ServerBusy:
            d.action = ReconnectAction::Retry;
            d.reason = "Server busy";
            break;
        case FailureCategory::WorkerCrashed:
            d.action = ReconnectAction::Retry;
            d.reason = "Session worker restarted";
            break;
        case FailureCategory::RemoteLogout:
            d.action = ReconnectAction::Retry;
            d.reason = "Creating new session after remote logout";
            break;
        default:
            d.action = ReconnectAction::Retry;
            d.reason = "Network unavailable";
            break;
    }
    return d;
}

}  // namespace remotewm::session
