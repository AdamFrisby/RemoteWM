#include "../agent/app_playback.h"
#include <gtest/gtest.h>

namespace remotewm::wayland_agent {

TEST(AppPlayback, SelectsOnlyOneExactPidWithStableSerial) {
    PlaybackGraph g;
    g.sources = {{4, {0, 42}}, {7, {321, 0}}, {10, {123, 88}}, {11, {321, 89}}, {12, {321, 90}}};
    EXPECT_EQ(g.select(0), 0u);
    EXPECT_EQ(g.select(777), 0u);
    EXPECT_EQ(g.select(321), 11u);
    EXPECT_EQ(g.select(123), 10u);
}

TEST(AppPlayback, RequiresVerifiedLinksAndRejectsMixedInputs) {
    PlaybackGraph g;
    const PlaybackGraph::Source wanted{321, 88};
    g.sources.emplace(10, wanted);
    EXPECT_FALSE(g.isolated(44, 10, wanted));
    g.links = {{1, {44, 10}}, {2, {44, 10}}, {3, {45, 11}}};
    EXPECT_TRUE(g.isolated(44, 10, wanted));
    g.links[4] = {44, 11};
    EXPECT_FALSE(g.isolated(44, 10, wanted));
    g.links[5] = {UINT32_MAX, 10};
    EXPECT_FALSE(g.isolated(UINT32_MAX, 10, wanted));
}

TEST(AppPlayback, RemovedReusedAndRetargetedNodesFailClosed) {
    PlaybackGraph g;
    const PlaybackGraph::Source wanted{321, 88};
    g.links[1] = {44, 10};
    EXPECT_FALSE(g.isolated(44, 10, wanted));
    g.sources[10] = {321, 89};
    EXPECT_FALSE(g.isolated(44, 10, wanted));
    g.sources[10] = {322, 88};
    EXPECT_FALSE(g.isolated(44, 10, wanted));
}

}  // namespace remotewm::wayland_agent
