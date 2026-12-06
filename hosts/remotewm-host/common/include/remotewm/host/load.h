// Synthetic load average for platforms without one (Windows has no runnable-queue load average).
//
// remotewm-host reports `load` = exponentially damped 1/5/15-minute moving averages of the CPU DEMAND, i.e. the busy
// share of all CPUs times the number of logical CPUs, sampled every ~5 s with the classic Unix formula
// load = load * e^(-dt/period) + demand * (1 - e^(-dt/period)). A fully busy 8-CPU machine converges to 8.0 like
// a Unix load average without waiting tasks would; it does NOT count threads waiting for a CPU, so it never
// exceeds the CPU count. Documented in hosts/remotewm-host/README.md.
#pragma once
#include <cmath>
#include <cstdint>

#include "remotewm/host/backend.h"

namespace remotewm::host {

// Busy share in percent (0..100) between two samples; 0 when either is invalid or no time passed.
inline double cpuPercent(const CpuTimes& before, const CpuTimes& now) {
    if (!before.valid || !now.valid || now.total <= before.total || now.busy < before.busy) return 0.0;
    const double pct = 100.0 * static_cast<double>(now.busy - before.busy) / static_cast<double>(now.total - before.total);
    return pct < 0 ? 0 : pct > 100 ? 100 : pct;
}

class SyntheticLoad {
public:
    static constexpr std::uint64_t kSampleMs = 5000;
    // Feed at any rate: a sample is taken when >= kSampleMs passed since the previous one.
    void update(const CpuTimes& cpu, std::uint32_t cpus, std::uint64_t nowMs) {
        if (!last_.valid) { last_ = cpu; lastAt_ = nowMs; return; }
        if (nowMs < lastAt_ + kSampleMs) return;
        const double dt = static_cast<double>(nowMs - lastAt_) / 1000.0;
        const double demand = cpuPercent(last_, cpu) / 100.0 * static_cast<double>(cpus);
        auto damp = [&](double& v, double period) {
            const double e = std::exp(-dt / period);
            v = v * e + demand * (1.0 - e);
        };
        damp(l1_, 60.0);
        damp(l5_, 300.0);
        damp(l15_, 900.0);
        last_ = cpu;
        lastAt_ = nowMs;
    }
    double load1() const noexcept { return l1_; }
    double load5() const noexcept { return l5_; }
    double load15() const noexcept { return l15_; }

private:
    CpuTimes last_;
    std::uint64_t lastAt_ = 0;
    double l1_ = 0, l5_ = 0, l15_ = 0;
};

}  // namespace remotewm::host
