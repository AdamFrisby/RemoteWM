#include <gtest/gtest.h>
#include <vector>
#include "playback.h"

using namespace remotewm::host::mac;

TEST(MacPlayback, StereoPlanarAndInterleavedProduceSamePcm) {
    PlaybackBuffer samples;
    const float left[]{-2.f, 0.5f}, right[]{2.f, NAN};
    const float stereo[]{-2.f, 2.f, 0.5f, NAN};
    const std::string expected("\x00\x80\xff\x7f\x00\x40\x00\x00", 8);
    ASSERT_TRUE(samples.append(2, left, right));
    EXPECT_EQ(samples.take(), expected);
    ASSERT_TRUE(samples.append(2, stereo));
    EXPECT_EQ(samples.take(), expected);
    EXPECT_TRUE(samples.take().empty());
    EXPECT_FALSE(samples.append(2, left));
    EXPECT_FALSE(samples.append(2, left, stereo));
}

TEST(MacPlayback, DropsOldFramesAtPacketLimit) {
    PlaybackBuffer samples;
    const std::vector<float> zeros(4800);
    const float frame[]{-1.f, 0.5f};
    ASSERT_TRUE(samples.append(2400, zeros));
    ASSERT_TRUE(samples.append(1, frame));
    const auto bytes = samples.take();
    ASSERT_EQ(bytes.size(), 9600u);
    EXPECT_EQ(bytes.substr(9596), std::string("\x00\x80\x00\x40", 4));
}
