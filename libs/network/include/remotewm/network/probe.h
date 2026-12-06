// TCP reachability probe against the configured protocol port (design §18.4, NET-002).
// Never uses ICMP. The connect itself is non-blocking + poll with a hard timeout; the
// calling thread still waits up to `timeout`, so run it via AsyncRunner from core.
#pragma once
#include <chrono>
#include <cstdint>
#include <string>

#include "remotewm/base/result.h"

namespace remotewm::network {

enum class ProbeOutcome {
    Connected,      // TCP handshake completed: service port accepts
    Refused,        // host answered with RST: machine is up, service is not listening
    TimedOut,       // no answer within the timeout
    Unreachable,    // network/host unreachable or other connect error
    ResolveFailed,  // name could not be resolved
};
const char* toString(ProbeOutcome) noexcept;

struct ProbeResult {
    ProbeOutcome outcome = ProbeOutcome::Unreachable;
    std::chrono::milliseconds elapsed{0};
    std::string resolvedAddress;  // numeric address that produced the outcome (may be empty)
    int sysErrno = 0;
    bool serviceReachable() const noexcept { return outcome == ProbeOutcome::Connected; }
    bool hostAlive() const noexcept { return outcome == ProbeOutcome::Connected || outcome == ProbeOutcome::Refused; }
};

struct ProbeOptions {
    std::chrono::milliseconds timeout{1500};
    bool numericHostOnly = false;  // true: never perform (blocking) DNS resolution
};

// Errors (InvalidArgument) only for unusable input; every network condition is a ProbeResult.
Result<ProbeResult> tcpProbe(const std::string& host, std::uint16_t port, const ProbeOptions& options = {});

}  // namespace remotewm::network
