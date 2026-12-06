#include "remotewm/frame/dirty_rects.h"

#include <gtest/gtest.h>

#include <limits>

using namespace remotewm::frame;

TEST(DirtyRects, ClampBasics) {
    EXPECT_EQ(clampRect({10, 10, 20, 20}, 100, 100), (Rect{10, 10, 20, 20}));
    EXPECT_EQ(clampRect({90, 95, 20, 20}, 100, 100), (Rect{90, 95, 10, 5}));
    EXPECT_TRUE(clampRect({100, 0, 5, 5}, 100, 100).empty());
    EXPECT_TRUE(clampRect({0, 100, 5, 5}, 100, 100).empty());
    EXPECT_TRUE(clampRect({5, 5, 0, 5}, 100, 100).empty());
}

TEST(DirtyRects, ClampHostileOverflow) {
    const auto max = std::numeric_limits<std::uint32_t>::max();
    EXPECT_EQ(clampRect({50, 50, max, max}, 100, 80), (Rect{50, 50, 50, 30}));
    EXPECT_TRUE(clampRect({max, max, max, max}, 100, 80).empty());
    EXPECT_EQ(clampRect({0, 0, max, max}, 16384, 16384), (Rect{0, 0, 16384, 16384}));
}

TEST(DirtyRects, CoalesceLossless) {
    std::vector<Rect> r{{0, 0, 10, 10}, {10, 0, 10, 10}, {2, 2, 3, 3}, {0, 0, 10, 10}, {0, 0, 0, 7}};
    coalesceRects(r, 64);
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0], (Rect{0, 0, 20, 10}));

    std::vector<Rect> apart{{0, 0, 10, 10}, {50, 50, 10, 10}};
    coalesceRects(apart, 64);
    EXPECT_EQ(apart.size(), 2u);
}

TEST(DirtyRects, CoalesceCapsCountAndCoversInput) {
    std::vector<Rect> r;
    for (std::uint32_t i = 0; i < 100; ++i)
        r.push_back({i * 20, (i % 7) * 30, 5, 5});
    const auto input = r;
    coalesceRects(r, 8);
    EXPECT_LE(r.size(), 8u);
    for (const Rect& in : input) {
        bool covered = false;
        for (const Rect& out : r)
            covered |= in.x >= out.x && in.y >= out.y && in.x + in.width <= out.x + out.width &&
                       in.y + in.height <= out.y + out.height;
        EXPECT_TRUE(covered);
    }
    std::vector<Rect> huge(5000, Rect{1, 1, 2, 2});
    huge.push_back({100, 100, 1, 1});
    coalesceRects(huge, 64);
    ASSERT_EQ(huge.size(), 1u);
    EXPECT_EQ(huge[0], (Rect{1, 1, 100, 100}));
}

TEST(DirtyRects, NormalizeAndMerge) {
    const Rect in[] = {{0, 0, 200, 200}};
    EXPECT_TRUE(normalizeDamage(in, false, 100, 100).full);  // clamps to whole surface => full
    Damage a = normalizeDamage(std::span<const Rect>{}, false, 100, 100);
    EXPECT_TRUE(a.emptyDamage());
    const Rect b[] = {{1, 1, 2, 2}};
    mergeDamage(a, normalizeDamage(b, false, 100, 100));
    EXPECT_EQ(a.rects.size(), 1u);
    mergeDamage(a, Damage::fullFrame());
    EXPECT_TRUE(a.full);
}

TEST(DirtyRects, PlanUploadThresholds) {
    const Rect small[] = {{0, 0, 10, 10}, {50, 50, 10, 10}};
    auto p = planUpload(small, false, 100, 100);
    EXPECT_FALSE(p.full);
    EXPECT_EQ(p.rects.size(), 2u);

    const Rect big[] = {{0, 0, 100, 60}};
    EXPECT_TRUE(planUpload(big, false, 100, 100).full);
    EXPECT_TRUE(planUpload(small, true, 100, 100).full);

    auto none = planUpload(std::span<const Rect>{}, false, 100, 100);
    EXPECT_FALSE(none.full);
    EXPECT_TRUE(none.rects.empty());

    std::vector<Rect> many;
    for (std::uint32_t i = 0; i < 40; ++i)
        many.push_back({i * 25, i * 25, 2, 2});
    UploadPolicy pol;
    pol.maxRects = 4;
    pol.fullUploadAreaFraction = 1.0;
    auto capped = planUpload(many, false, 1000, 1000, pol);
    EXPECT_FALSE(capped.full);
    EXPECT_LE(capped.rects.size(), 4u);
}
