// In-product frame latency instrumentation (docs/performance/latency.md, "instrumentation").
//
// Every remote frame carries the worker's CLOCK_MONOTONIC publish time in its ring slot. The shell records, per
// presented frame:
//   relay   = shell pulled the frame        - worker published it   (FrameReady through core, GUI wake-up)
//   render  = frame swapped (presented)     - shell pulled it        (scene-graph sync, upload, draw, swap)
//   total   = frame swapped                 - worker published it
// into fixed-bucket histograms (lock-free enough for one GUI + one render thread: a mutex taken once per frame).
// Snapshots are available to tests and diagnostics; with REMOTEWM_LATENCY_STATS=1 the shell logs a summary every
// 10 s ("render.frame_latency"). Qt-free.
#pragma once
#include <array>
#include <cstdint>
#include <mutex>
#include <string>

namespace remotewm::render {

class LatencyHistogram {
public:
    static constexpr std::uint32_t kBucketUs = 100;   // 0.1 ms resolution
    static constexpr std::uint32_t kBuckets = 2000;   // up to 200 ms; slower lands in the last bucket
    void add(std::int64_t us);
    std::uint64_t count() const { return n_; }
    double percentileMs(double p) const;  // NaN when empty
    double maxMs() const { return n_ ? static_cast<double>(max_) / 1000.0 : 0.0; }
    void clear();

private:
    std::array<std::uint32_t, kBuckets> b_{};
    std::uint64_t n_ = 0;
    std::int64_t max_ = 0;
};

struct FrameLatencySnapshot {
    LatencyHistogram relay, render, total;
};

class FrameLatencyStats {
public:
    static FrameLatencyStats& instance();
    // Times in CLOCK_MONOTONIC nanoseconds (0 = unknown, the sample is skipped).
    void record(std::int64_t publishedNs, std::int64_t pulledNs, std::int64_t presentedNs);
    FrameLatencySnapshot snapshot() const;
    void reset();
    std::string summary() const;  // "relay p50/p95 ... render ... total ... n=..."

private:
    mutable std::mutex mu_;
    FrameLatencySnapshot s_;
};

std::int64_t monotonicNs();

}  // namespace remotewm::render
