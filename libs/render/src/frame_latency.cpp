#include "remotewm/render/frame_latency.h"

#include <cmath>
#include <cstdio>
#include <ctime>
#include <limits>

namespace remotewm::render {

std::int64_t monotonicNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

void LatencyHistogram::add(std::int64_t us) {
    if (us < 0)
        us = 0;
    const auto i = static_cast<std::uint64_t>(us) / kBucketUs;
    ++b_[i < kBuckets ? i : kBuckets - 1];
    ++n_;
    if (us > max_)
        max_ = us;
}

double LatencyHistogram::percentileMs(double p) const {
    if (n_ == 0)
        return std::numeric_limits<double>::quiet_NaN();
    const auto want = static_cast<std::uint64_t>(std::ceil(p * static_cast<double>(n_)));
    std::uint64_t acc = 0;
    for (std::uint32_t i = 0; i < kBuckets; ++i) {
        acc += b_[i];
        if (acc >= want && acc > 0)
            return (i + 0.5) * kBucketUs / 1000.0;  // bucket centre
    }
    return maxMs();
}

void LatencyHistogram::clear() {
    b_.fill(0);
    n_ = 0;
    max_ = 0;
}

FrameLatencyStats& FrameLatencyStats::instance() {
    static FrameLatencyStats s;
    return s;
}

void FrameLatencyStats::record(std::int64_t publishedNs, std::int64_t pulledNs, std::int64_t presentedNs) {
    if (pulledNs <= 0 || presentedNs <= 0 || presentedNs < pulledNs)
        return;
    std::lock_guard lock(mu_);
    s_.render.add((presentedNs - pulledNs) / 1000);
    // A publish stamp from another clock domain (or none) would be nonsense: only same-host monotonic stamps that
    // precede the pull by less than a minute are used.
    if (publishedNs > 0 && publishedNs <= pulledNs && pulledNs - publishedNs < 60'000'000'000LL) {
        s_.relay.add((pulledNs - publishedNs) / 1000);
        s_.total.add((presentedNs - publishedNs) / 1000);
    }
}

FrameLatencySnapshot FrameLatencyStats::snapshot() const {
    std::lock_guard lock(mu_);
    return s_;
}

void FrameLatencyStats::reset() {
    std::lock_guard lock(mu_);
    s_.relay.clear();
    s_.render.clear();
    s_.total.clear();
}

std::string FrameLatencyStats::summary() const {
    const FrameLatencySnapshot s = snapshot();
    char buf[256];
    std::snprintf(buf, sizeof buf,
                  "relay p50 %.1f p95 %.1f | render p50 %.1f p95 %.1f | total p50 %.1f p95 %.1f max %.1f ms | n=%llu",
                  s.relay.percentileMs(.5), s.relay.percentileMs(.95), s.render.percentileMs(.5),
                  s.render.percentileMs(.95), s.total.percentileMs(.5), s.total.percentileMs(.95), s.total.maxMs(),
                  static_cast<unsigned long long>(s.render.count()));
    return buf;
}

}  // namespace remotewm::render
