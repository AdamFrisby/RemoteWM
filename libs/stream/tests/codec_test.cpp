#include "remotewm/stream/codec.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <random>

#include "remotewm/stream/color.h"

using namespace remotewm::stream;

namespace {
std::vector<std::uint8_t> pattern(std::uint32_t w, std::uint32_t h, int seed) {
    std::vector<std::uint8_t> p(std::size_t{w} * h * 4);
    std::mt19937 rng(static_cast<unsigned>(seed));
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            auto* q = &p[(std::size_t{y} * w + x) * 4];
            const bool text = ((x / 7 + y / 11 + seed) % 5) == 0;
            q[0] = text ? 20 : static_cast<std::uint8_t>(200 + (x % 30));
            q[1] = text ? 20 : static_cast<std::uint8_t>(180 + (y % 40));
            q[2] = text ? 20 : static_cast<std::uint8_t>(rng() % 8 + 230);
            q[3] = 0xFF;
        }
    return p;
}
double meanAbsDiff(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    double s = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.size(); i += 4, ++n)
        s += std::abs(a[i] - b[i]) + std::abs(a[i + 1] - b[i + 1]) + std::abs(a[i + 2] - b[i + 2]);
    return s / (3.0 * static_cast<double>(n));
}
}  // namespace

TEST(StreamCodec, TilesAreLosslessAndDamageOnly) {
    for (Codec c : {Codec::TilesLz4, Codec::TilesZstd}) {
        const std::uint32_t w = 300, h = 200;
        EncoderConfig cfg;
        cfg.codec = c;
        cfg.width = w;
        cfg.height = h;
        auto enc = makeEncoder(cfg);
        ASSERT_TRUE(enc) << enc.error().message;
        auto dec = makeDecoder(c, w, h, false);
        ASSERT_TRUE(dec);
        auto a = pattern(w, h, 1);
        std::vector<std::uint8_t> out(a.size(), 0);
        DecodeTarget t{out.data(), w * 4, w, h};
        auto e1 = (*enc)->encode(RawFrame{a.data(), w * 4, w, h, {}, true}, true);
        ASSERT_TRUE(e1);
        ASSERT_TRUE((*dec)->decode(e1->payload, true, t));
        EXPECT_EQ(out, a);
        // Change one small region: only its tiles travel.
        auto b = a;
        for (std::uint32_t y = 70; y < 80; ++y)
            for (std::uint32_t x = 130; x < 140; ++x)
                b[(y * w + x) * 4] ^= 0xFF;
        Rect r{130, 70, 10, 10};
        auto e2 = (*enc)->encode(RawFrame{b.data(), w * 4, w, h, std::span<const Rect>(&r, 1), false}, false);
        ASSERT_TRUE(e2);
        EXPECT_EQ(e2->tiles, 1u);
        auto d2 = (*dec)->decode(e2->payload, false, t);
        ASSERT_TRUE(d2);
        EXPECT_EQ(d2->damage.size(), 1u);
        EXPECT_EQ(out, b);
    }
}

TEST(StreamCodec, ColourConversionRoundTripIsClose) {
    const std::uint32_t w = 64, h = 32;
    auto a = pattern(w, h, 3);
    std::vector<std::uint8_t> y(w * h), uv(w * h / 2), back(a.size());
    bgrxToNv12(a.data(), w * 4, w, h, y.data(), w, uv.data(), w, nullptr);
    nv12ToBgrx(y.data(), w, uv.data(), w, w, h, back.data(), w * 4, nullptr);
    EXPECT_LT(meanAbsDiff(a, back), 12.0);
}

static void videoRoundTrip(Codec c, bool hw) {
    const std::uint32_t w = 640, h = 360;
    EncoderConfig cfg;
    cfg.codec = c;
    cfg.width = w;
    cfg.height = h;
    cfg.hardware = hw;
    cfg.bitrateKbps = 8000;
    auto enc = makeEncoder(cfg);
    if (!enc)
        GTEST_SKIP() << enc.error().message;
    auto dec = makeDecoder(c, w, h, hw);
    if (!dec)
        GTEST_SKIP() << dec.error().message;
    std::vector<std::uint8_t> out(std::size_t{w} * h * 4);
    DecodeTarget t{out.data(), w * 4, w, h};
    for (int i = 0; i < 5; ++i) {
        auto a = pattern(w, h, i);
        auto e = (*enc)->encode(RawFrame{a.data(), w * 4, w, h, {}, true}, i == 0);
        ASSERT_TRUE(e) << e.error().message;
        ASSERT_FALSE(e->payload.empty()) << "encoder held the frame back (async depth > 1?)";
        if (i == 0) {
            EXPECT_TRUE(e->keyframe);
        }
        auto d = (*dec)->decode(e->payload, e->keyframe, t);
        ASSERT_TRUE(d) << d.error().message;
        EXPECT_TRUE(d->produced) << "decoder delayed output (frame " << i << ")";
        if (d->produced) {
            EXPECT_LT(meanAbsDiff(a, out), 20.0) << "frame " << i;
        }
    }
}

TEST(StreamCodec, H264VaapiLowDelay) {
    if (access("/dev/dri/renderD128", R_OK | W_OK) != 0)
        GTEST_SKIP() << "no render node";
    videoRoundTrip(Codec::H264, true);
}
TEST(StreamCodec, HevcVaapiLowDelay) {
    if (access("/dev/dri/renderD128", R_OK | W_OK) != 0)
        GTEST_SKIP() << "no render node";
    videoRoundTrip(Codec::Hevc, true);
}
TEST(StreamCodec, H264OpenH264Software) {
    videoRoundTrip(Codec::H264, false);
}
