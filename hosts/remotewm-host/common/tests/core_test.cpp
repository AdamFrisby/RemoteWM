// Unit tests of the portable remotewm-host helpers: tile change detection / rect merging in CaptureManager, PNG
// encoding, down-scaling, the synthetic load average, the in-process socket pair.
#include <gtest/gtest.h>

#include <cstring>
#include <map>

#include "fake_backend.h"
#include "remotewm/host/capture_manager.h"
#include "remotewm/host/image.h"
#include "remotewm/host/load.h"
#include "remotewm/host/net.h"
#include "remotewm/seamless/frame_codec.h"

using namespace remotewm;
using namespace remotewm::host;
using namespace remotewm::seamless;

namespace {

// Splits a byte string of binary messages into parsed window frames.
std::vector<WindowFrameView> frames(const std::string& bytes, std::vector<std::string>& keep) {
    StreamFramer f;
    f.enableBinary();
    EXPECT_TRUE(f.feed(bytes));
    std::vector<WindowFrameView> out;
    while (auto item = f.next()) {
        auto* bin = std::get_if<BinaryMessage>(&*item);
        if (!bin || bin->type != static_cast<std::uint8_t>(BinaryType::WindowFrame)) continue;
        keep.push_back(bin->payload);
        auto v = parseWindowFrame(std::as_bytes(std::span(keep.back().data(), keep.back().size())));
        EXPECT_TRUE(v);
        if (v) out.push_back(*v);
    }
    return out;
}

TEST(CaptureManager, KeyframeThenOnlyChangedTilesMergedIntoRects) {
    test::FakeBackend fake;
    fake.caps.cursor = false;
    RemoteWindow w;
    w.id = 7;
    w.rect = {0, 0, 300, 200};
    fake.putWindow(w, 0xff000000);
    CaptureManager cm(fake);
    cm.addConsumer(1, PixelEncoding::Raw);
    cm.sync({{7, w}});
    std::string out;
    cm.pump(1, 1000, out, 1u << 30);
    std::vector<std::string> keep;
    auto f = frames(out, keep);
    ASSERT_EQ(f.size(), 1u);
    EXPECT_TRUE(f[0].keyframe());
    EXPECT_TRUE(f[0].end());
    EXPECT_EQ(f[0].width, 300u);
    EXPECT_EQ(f[0].generation, 1u);
    // Nothing changed: nothing is sent.
    out.clear();
    cm.pump(1, 2000, out, 1u << 30);
    EXPECT_TRUE(out.empty());
    // Two changes in tiles (0,0)+(1,0) and (4,2)+(4,3): two rects, tile aligned, clipped to the window.
    fake.paint(7, Rect{10, 10, 100, 5}, 0xffffffff);
    fake.paint(7, Rect{290, 190, 5, 5}, 0xffffffff);
    out.clear();
    cm.pump(1, 3000, out, 1u << 30);
    keep.clear();
    f = frames(out, keep);
    ASSERT_EQ(f.size(), 1u);
    EXPECT_FALSE(f[0].keyframe());
    ASSERT_EQ(f[0].rects.size(), 2u);
    EXPECT_EQ(f[0].rects[0].rect, (Rect{0, 0, 128, 64}));
    EXPECT_EQ(f[0].rects[1].rect, (Rect{256, 128, 44, 72}));  // tiles (4,2)+(4,3) merged downwards
    // A new size is a new generation and a keyframe.
    w.rect.w = 320;
    fake.putWindow(w);
    cm.sync({{7, w}});
    out.clear();
    cm.pump(1, 4000, out, 1u << 30);
    keep.clear();
    f = frames(out, keep);
    ASSERT_EQ(f.size(), 1u);
    EXPECT_TRUE(f[0].keyframe());
    EXPECT_EQ(f[0].generation, 2u);
}

TEST(CaptureManager, TiersPaceAndPausedWindowsAreNotCaptured) {
    test::FakeBackend fake;
    fake.caps.cursor = false;
    RemoteWindow w;
    w.id = 9;
    w.rect = {0, 0, 64, 64};
    fake.putWindow(w);
    CaptureManager cm(fake);
    cm.addConsumer(1, PixelEncoding::Zlib);
    cm.sync({{9, w}});
    ASSERT_TRUE(cm.setTier(1, 9, StreamTier::Paused));
    std::string out;
    cm.pump(1, 1000, out, 1u << 30);
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(fake.captures.load(), 0);
    EXPECT_EQ(cm.timeoutMs(1, 1000), -1);
    ASSERT_TRUE(cm.setTier(1, 9, StreamTier::Background));  // 2 fps
    cm.pump(1, 1000, out, 1u << 30);
    EXPECT_FALSE(out.empty());
    EXPECT_EQ(cm.timeoutMs(1, 1100), 400);
    const int before = fake.captures.load();
    out.clear();
    cm.pump(1, 1200, out, 1u << 30);  // not due yet
    EXPECT_EQ(fake.captures.load(), before);
}

TEST(CaptureManager, QuietVisibleWindowBacksOffAndInteractiveRecoversImmediately) {
    test::FakeBackend fake;
    fake.caps.cursor = false;
    RemoteWindow w;
    w.id = 8;
    w.rect = {0, 0, 64, 64};
    fake.putWindow(w);
    CaptureManager cm(fake);
    cm.addConsumer(1, PixelEncoding::Zlib);
    cm.sync({{8, w}});
    ASSERT_TRUE(cm.setTier(1, 8, StreamTier::Visible));
    std::string out;
    for (int i = 1; i <= 18; ++i) {
        out.clear();
        cm.pump(1, i * 500, out, 1u << 30);
    }
    EXPECT_EQ(cm.timeoutMs(1, 9000), 250);
    ASSERT_TRUE(cm.setTier(1, 8, StreamTier::Interactive));
    EXPECT_LE(cm.timeoutMs(1, 9000), 17);
    fake.paint(8, Rect{0, 0, 12, 12}, 0xffffffff);
    out.clear();
    cm.pump(1, 9020, out, 1u << 30);
    EXPECT_FALSE(out.empty());
}

TEST(Image, PngRoundTripHeaderAndFit) {
    Image img{3, 2, std::vector<std::uint8_t>(3 * 2 * 4, 0x7f)};
    const auto png = encodePng(img);
    ASSERT_GT(png.size(), 33u);
    auto dims = pngDimensions(png);
    ASSERT_TRUE(dims);
    EXPECT_EQ(dims->w, 3);
    EXPECT_EQ(dims->h, 2);
    Image big{256, 128, std::vector<std::uint8_t>(256 * 128 * 4, 0xff)};
    const Image small = fitWithin(big, 64);
    EXPECT_EQ(small.width, 64);
    EXPECT_EQ(small.height, 32);
    EXPECT_EQ(small.bgra[3], 0xff);
}

TEST(SyntheticLoad, ConvergesToCpuDemand) {
    SyntheticLoad l;
    std::uint64_t t = 0;
    CpuTimes cpu{0, 0, true};
    l.update(cpu, 8, t);
    for (int i = 0; i < 400; ++i) {  // 50 % busy on 8 CPUs for 2000 s
        t += 5000;
        cpu.busy += 50;
        cpu.total += 100;
        l.update(cpu, 8, t);
    }
    EXPECT_NEAR(l.load1(), 4.0, 0.01);
    EXPECT_NEAR(l.load15(), 4.0, 0.5);
    EXPECT_DOUBLE_EQ(cpuPercent(CpuTimes{0, 0, true}, CpuTimes{25, 100, true}), 25.0);
    EXPECT_DOUBLE_EQ(cpuPercent(CpuTimes{}, CpuTimes{25, 100, true}), 0.0);
}

TEST(Net, SocketPairCarriesBytesBothWays) {
    SocketHandle p[2];
    ASSERT_TRUE(net::socketPair(p));
    ASSERT_EQ(net::sendSome(p[0], "ping", 4).bytes, 4u);
    char buf[8] = {};
    ASSERT_EQ(net::recvSome(p[1], buf, sizeof buf).bytes, 4u);
    EXPECT_EQ(std::string(buf, 4), "ping");
    net::closeSocket(p[0]);
    EXPECT_EQ(net::recvSome(p[1], buf, sizeof buf).status, net::IoStatus::Closed);
    net::closeSocket(p[1]);
}

}  // namespace
