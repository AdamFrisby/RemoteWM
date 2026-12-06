// Host statistics of remotewm-seamless-agent (protocol v3 `stats`), read from /proc. Linux only; values that cannot
// be read are reported as 0.
#pragma once
#include <cstdint>

#include "remotewm/seamless/protocol.h"

namespace remotewm::agent {

// Cumulative CPU time of all CPUs (/proc/stat "cpu" line, in clock ticks).
struct CpuSample {
    std::uint64_t busy = 0, total = 0;
    bool valid = false;
};
CpuSample readCpuSample();
// Busy share in percent between two samples (0 when either is invalid or no time passed).
double cpuPercent(const CpuSample& before, const CpuSample& now);

// Everything except cpuPercent and windows, which the caller fills in.
seamless::HostStats readHostStats();

}  // namespace remotewm::agent
