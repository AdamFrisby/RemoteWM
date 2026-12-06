#include "remotewm/render/frame_latency.h"

#include <gtest/gtest.h>

#include <cmath>

using namespace remotewm::render;

TEST(FrameLatency, HistogramPercentilesAtBucketResolution) {
    LatencyHistogram h;
    EXPECT_TRUE(std::isnan(h.percentileMs(0.5)));
    for (int i = 1; i <= 100; ++i)
        h.add(i * 100);  // 0.1 .. 10.0 ms
    EXPECT_EQ(h.count(), 100u);
    EXPECT_NEAR(h.percentileMs(0.5), 5.0, 0.11);
    EXPECT_NEAR(h.percentileMs(0.95), 9.5, 0.11);
    EXPECT_DOUBLE_EQ(h.maxMs(), 10.0);
    h.add(10'000'000);  // 10 s: clamped into the last bucket, max still exact
    EXPECT_DOUBLE_EQ(h.maxMs(), 10000.0);
    h.clear();
    EXPECT_EQ(h.count(), 0u);
}

TEST(FrameLatency, RecordSplitsRelayRenderTotalAndRejectsForeignStamps) {
    auto& s = FrameLatencyStats::instance();
    s.reset();
    const std::int64_t pub = 1'000'000'000, pull = pub + 2'000'000, swap = pull + 3'000'000;  // 2 ms, 3 ms
    s.record(pub, pull, swap);
    auto snap = s.snapshot();
    EXPECT_EQ(snap.relay.count(), 1u);
    EXPECT_NEAR(snap.relay.percentileMs(0.5), 2.0, 0.06);
    EXPECT_NEAR(snap.render.percentileMs(0.5), 3.0, 0.06);
    EXPECT_NEAR(snap.total.percentileMs(0.5), 5.0, 0.06);
    s.record(pull + 1, pull, swap);  // published "after" the pull: another clock, only render is counted
    s.record(0, pull, swap);         // no publish stamp
    snap = s.snapshot();
    EXPECT_EQ(snap.render.count(), 3u);
    EXPECT_EQ(snap.relay.count(), 1u);
    s.record(pub, swap, pull);  // presented before pulled: dropped
    EXPECT_EQ(s.snapshot().render.count(), 3u);
    EXPECT_NE(s.summary().find("n=3"), std::string::npos);
    s.reset();
}
