#include "remotewm/render/fit.h"

#include <gtest/gtest.h>

#include <vector>

#include "remotewm/render/frame_source.h"

using namespace remotewm::render;

TEST(FrameValidation, PopupAlphaIsConfinedToEdgesEvenOnPartialUpdates) {
    std::uint8_t pixels[] = {205, 25, 12, 80, 100, 20, 15, 0};
    constrainPopupAlpha(pixels, 11, 2, 50, 100, 100);
    EXPECT_EQ(pixels[0], 80);
    EXPECT_EQ(pixels[1], 25);
    EXPECT_EQ(pixels[3], 80);
    EXPECT_EQ(pixels[4], 100);
    EXPECT_EQ(pixels[7], 255);
    constrainPopupAlpha(pixels, 0, 1, 0, 1, 1);
    EXPECT_EQ(pixels[3], 255);
}

TEST(Fit, ContainLetterboxesWideItem) {
    auto f = computeFit({0, 0, 1920, 1080}, 3840, 1080, FitMode::Contain);
    ASSERT_TRUE(f.valid);
    EXPECT_DOUBLE_EQ(f.dest.w, 1920);
    EXPECT_DOUBLE_EQ(f.dest.h, 1080);
    EXPECT_DOUBLE_EQ(f.dest.x, 960);
    EXPECT_DOUBLE_EQ(f.dest.y, 0);
    EXPECT_FALSE(itemToRemote(f, 100, 100).has_value());  // letterbox bar
    auto p = itemToRemote(f, 960, 0);
    ASSERT_TRUE(p);
    EXPECT_DOUBLE_EQ(p->x, 0);
    EXPECT_DOUBLE_EQ(p->y, 0);
    p = itemToRemote(f, 960 + 1919.5, 1079.5);
    ASSERT_TRUE(p);
    EXPECT_DOUBLE_EQ(p->x, 1919);
    EXPECT_DOUBLE_EQ(p->y, 1079);
    auto c = itemToRemote(f, 5000, -20, true);  // clamped while dragging outside
    ASSERT_TRUE(c);
    EXPECT_DOUBLE_EQ(c->x, 1919);
    EXPECT_DOUBLE_EQ(c->y, 0);
}

TEST(Fit, ContainScalesDown) {
    auto f = computeFit({0, 0, 2000, 1000}, 1000, 1000, FitMode::Contain);
    ASSERT_TRUE(f.valid);
    EXPECT_DOUBLE_EQ(f.dest.w, 1000);
    EXPECT_DOUBLE_EQ(f.dest.h, 500);
    EXPECT_DOUBLE_EQ(f.dest.y, 250);
    auto p = itemToRemote(f, 500, 500);
    ASSERT_TRUE(p);
    EXPECT_DOUBLE_EQ(p->x, 1000);
    EXPECT_DOUBLE_EQ(p->y, 500);
    auto back = remoteToItem(f, 1000, 500);
    EXPECT_DOUBLE_EQ(back.x, 500);
    EXPECT_DOUBLE_EQ(back.y, 500);
}

TEST(Fit, CoverCropsSourceCentred) {
    auto f = computeFit({0, 0, 2000, 1000}, 1000, 1000, FitMode::Cover);
    ASSERT_TRUE(f.valid);
    EXPECT_DOUBLE_EQ(f.dest.x, 0);
    EXPECT_DOUBLE_EQ(f.dest.w, 1000);
    EXPECT_DOUBLE_EQ(f.src.x, 500);
    EXPECT_DOUBLE_EQ(f.src.w, 1000);
    auto p = itemToRemote(f, 0, 0);
    ASSERT_TRUE(p);
    EXPECT_DOUBLE_EQ(p->x, 500);
}

TEST(Fit, OneToOneCentresAndCrops) {
    auto small = computeFit({0, 0, 800, 600}, 1000, 1000, FitMode::OneToOne);
    EXPECT_DOUBLE_EQ(small.dest.x, 100);
    EXPECT_DOUBLE_EQ(small.dest.w, 800);
    auto big = computeFit({0, 0, 3000, 600}, 1000, 1000, FitMode::OneToOne);
    EXPECT_DOUBLE_EQ(big.dest.w, 1000);
    EXPECT_DOUBLE_EQ(big.src.x, 1000);
    EXPECT_DOUBLE_EQ(big.src.w, 1000);
    auto hidpi = computeFit({0, 0, 800, 600}, 1000, 1000, FitMode::OneToOne, 2.0);
    EXPECT_DOUBLE_EQ(hidpi.dest.w, 400);
}

TEST(Fit, StretchAndSourceCrop) {
    auto f = computeFit({100, 50, 400, 200}, 800, 800, FitMode::Stretch);
    ASSERT_TRUE(f.valid);
    auto p = itemToRemote(f, 400, 400);
    ASSERT_TRUE(p);
    EXPECT_DOUBLE_EQ(p->x, 300);
    EXPECT_DOUBLE_EQ(p->y, 150);
}

TEST(Fit, DegenerateInputsAreInvalid) {
    EXPECT_FALSE(computeFit({0, 0, 0, 100}, 10, 10, FitMode::Contain).valid);
    EXPECT_FALSE(computeFit({0, 0, 100, 100}, 0, 10, FitMode::Cover).valid);
    EXPECT_FALSE(itemToRemote(FitResult{}, 1, 1).has_value());
}

TEST(FrameValidation, RejectsHostileMetadata) {
    std::vector<std::uint8_t> buf(64 * 4 * 32);
    FrameView v{buf.data(), buf.size(), 64, 32, 64 * 4, PixelFormat::Bgrx8888, 1, 0, {}};
    EXPECT_TRUE(validateFrame(v));
    auto bad = v;
    bad.height = 33;
    EXPECT_FALSE(validateFrame(bad));
    bad = v;
    bad.stride = 16;
    EXPECT_FALSE(validateFrame(bad));
    bad = v;
    bad.width = 0xFFFFFFFFu;
    EXPECT_FALSE(validateFrame(bad));
    bad = v;
    bad.stride = 0xFFFFFFFFu;
    EXPECT_FALSE(validateFrame(bad));
    bad = v;
    bad.data = nullptr;
    EXPECT_FALSE(validateFrame(bad));
}

TEST(FrameValidation, ClampsDirtyRects) {
    auto r = clampDirtyRect({-10, -10, 30, 30}, 100, 100);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->x, 0);
    EXPECT_EQ(r->w, 20);
    EXPECT_FALSE(clampDirtyRect({200, 0, 10, 10}, 100, 100));
    EXPECT_FALSE(clampDirtyRect({0, 0, -5, 10}, 100, 100));
    r = clampDirtyRect({90, 90, 2147483647, 2147483647}, 100, 100);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->w, 10);
    EXPECT_EQ(r->h, 10);
}
