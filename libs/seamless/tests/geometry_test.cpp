#include "remotewm/seamless/geometry.h"

#include <gtest/gtest.h>

#include <limits>

using namespace remotewm::seamless;

TEST(Geometry, IdentityScale) {
    CarveMapping m{{100, 200, 640, 480}, 1.0};
    EXPECT_EQ(m.localToRemote({0, 0}), (Point{100, 200}));
    EXPECT_EQ(m.localToRemote({639.9, 479.9}), (Point{739, 679}));
    EXPECT_EQ(m.localToRemote({640, 10}), std::nullopt);
    EXPECT_EQ(m.localToRemote({-0.1, 10}), std::nullopt);
    EXPECT_EQ(m.localToRemoteClamped({900, -5}), (Point{739, 200}));
}

TEST(Geometry, HiDpiAndDownscale) {
    CarveMapping up{{10, 20, 100, 50}, 2.0};  // 2 local px per remote px
    EXPECT_DOUBLE_EQ(up.localSize().w, 200);
    EXPECT_EQ(up.localToRemote({199, 99}), (Point{109, 69}));
    EXPECT_EQ(up.localToRemote({3, 3}), (Point{11, 21}));
    CarveMapping down{{0, 0, 1000, 1000}, 0.5};
    EXPECT_EQ(down.localToRemote({499.9, 0}), (Point{999, 0}));
    EXPECT_EQ(down.localToRemote({500, 0}), std::nullopt);
    const PointF back = up.remoteToLocal({60, 45});
    EXPECT_DOUBLE_EQ(back.x, 100);
    EXPECT_DOUBLE_EQ(back.y, 50);
    EXPECT_EQ(up.localToRemote(back), (Point{60, 45}));  // round trip
}

TEST(Geometry, RejectsInvalidAndNonFinite) {
    const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    CarveMapping m{{0, 0, 10, 10}, 1.0};
    EXPECT_EQ(m.localToRemote({nan, 1}), std::nullopt);
    EXPECT_EQ(m.localToRemoteClamped({inf, 1}), std::nullopt);
    EXPECT_EQ((CarveMapping{{0, 0, 0, 10}, 1.0}).localToRemote({0, 0}), std::nullopt);
    EXPECT_EQ((CarveMapping{{0, 0, 10, 10}, 0.0}).localToRemote({0, 0}), std::nullopt);
    EXPECT_EQ((CarveMapping{{0, 0, 10, 10}, -1.0}).localToRemoteClamped({0, 0}), std::nullopt);
}

TEST(Geometry, CarveClipsToDesktopAndHandlesFrame) {
    RemoteWindow w;
    w.rect = {-50, 30, 200, 100};
    w.frame = {2, 2, 20, 2};
    auto client = carveFor(w, 1920, 1080, false);
    ASSERT_TRUE(client);
    EXPECT_EQ(client->source, (Rect{0, 30, 150, 100}));
    auto framed = carveFor(w, 1920, 1080, true, 1.5);
    ASSERT_TRUE(framed);
    EXPECT_EQ(framed->source, (Rect{0, 10, 152, 122}));
    EXPECT_DOUBLE_EQ(framed->scale, 1.5);
    w.rect = {5000, 5000, 10, 10};
    EXPECT_FALSE(carveFor(w, 1920, 1080, true));
    EXPECT_FALSE(carveFor(w, 0, 1080, true));
    w.rect = {0, 0, 10, 10};
    EXPECT_FALSE(carveFor(w, 1920, 1080, true, 0.0));
    // Every in-bounds local point maps inside the desktop.
    w.rect = {1900, 1070, 100, 100};
    auto edge = carveFor(w, 1920, 1080, false, 2.0);
    ASSERT_TRUE(edge);
    const auto p = edge->localToRemote({edge->localSize().w - 0.01, edge->localSize().h - 0.01});
    ASSERT_TRUE(p);
    EXPECT_EQ(*p, (Point{1919, 1079}));
}

TEST(Geometry, LocalDeltaToRemoteRect) {
    EXPECT_EQ(localDeltaToRemoteRect({100, 100, 400, 300}, 2.0, 40, -20, 100, 0), (Rect{120, 90, 450, 300}));
    EXPECT_EQ(localDeltaToRemoteRect({100, 100, 400, 300}, 1.0, 0, 0, -1000, 1e12), (Rect{100, 100, 1, 32767}));
    EXPECT_EQ(localDeltaToRemoteRect({1, 2, 3, 4}, 0.0, 5, 5, 5, 5), (Rect{1, 2, 3, 4}));
}

TEST(Geometry, IntersectOverflowSafe) {
    const std::int32_t big = std::numeric_limits<std::int32_t>::max();
    EXPECT_EQ(intersect({big - 5, 0, big, 10}, {big - 2, 0, 10, 10}), (Rect{big - 2, 0, 10, 10}));
    EXPECT_TRUE(intersect({0, 0, 10, 10}, {10, 0, 10, 10}).empty());
}
