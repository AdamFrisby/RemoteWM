#include "remotewm/stream/wire.h"

#include <gtest/gtest.h>

using namespace remotewm::stream;

TEST(StreamWire, VideoRoundTripAndStrictness) {
    VideoFragment f;
    f.codec = Codec::H264;
    f.flags = kVideoFlagKeyframe;
    f.frameBytes = 5000;
    f.block = 0;
    f.blockK = static_cast<std::uint8_t>(blockDataShards(5000, 0));
    f.blockM = 1;
    f.index = 4;  // last data shard (short)
    f.frameId = 7;
    std::vector<std::uint8_t> m;
    writeVideoHeader(m, f);
    m.resize(m.size() + dataShardBytes(5000, 0, 4), 0xAB);
    auto p = parseVideo(m);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->frameId, 7u);
    EXPECT_EQ(p->payload.size(), 5000u - 4 * kShardBytes);
    m.push_back(0);
    EXPECT_FALSE(parseVideo(m));  // trailing byte
    m.pop_back();
    m[3] = 3;  // wrong k for this frame size
    EXPECT_FALSE(parseVideo(m));
}

TEST(StreamWire, FeedbackInputStatusRoundTrip) {
    Feedback fb;
    fb.keyRequestSerial = 3;
    fb.nacks.push_back({9, 1, 2});
    fb.lostFrames = {4, 5};
    std::vector<std::uint8_t> m;
    serialize(m, fb);
    auto f2 = parseFeedback(m);
    ASSERT_TRUE(f2);
    EXPECT_EQ(f2->nacks.size(), 1u);
    EXPECT_EQ(f2->lostFrames.size(), 2u);

    std::vector<InputEvent> ev(3);
    for (std::size_t i = 0; i < ev.size(); ++i) {
        ev[i].seq = i + 10;
        ev[i].kind = InputKind::Key;
        ev[i].a = 0x61;
    }
    m.clear();
    serialize(m, ev);
    auto e2 = parseInput(m);
    ASSERT_TRUE(e2);
    EXPECT_EQ(e2->size(), 3u);
    std::swap(m[2], m[2 + kInputEventBytes]);  // sequence no longer increasing
    EXPECT_FALSE(parseInput(m));

    StatusMsg s;
    s.width = 1920;
    s.height = 1080;
    s.inputAckSeq = 12;
    m.clear();
    serialize(m, s);
    auto s2 = parseStatus(m);
    ASSERT_TRUE(s2);
    EXPECT_EQ(s2->inputAckSeq, 12u);
}

// ADR 0014: the console state rides on Status.flags; other unknown bits are still refused.
TEST(StreamWire, StatusConsoleFlags) {
    StatusMsg s;
    s.width = 1280;
    s.height = 800;
    s.flags = kStatusCursorVisible | kStatusSecureDesktop | kStatusNoUser;
    std::vector<std::uint8_t> m;
    serialize(m, s);
    auto s2 = parseStatus(m);
    ASSERT_TRUE(s2);
    EXPECT_EQ(s2->flags & kStatusConsoleMask, kStatusSecureDesktop | kStatusNoUser);
    EXPECT_STREQ(consoleStateName(s2->flags & kStatusConsoleMask), "logon");
    EXPECT_STREQ(consoleStateName(kStatusSecureDesktop | kStatusLocked), "locked");
    EXPECT_STREQ(consoleStateName(kStatusSecureDesktop), "secure_desktop");
    EXPECT_STREQ(consoleStateName(kStatusSecureDesktop | kStatusLocked | kStatusWithheld), "withheld");
    EXPECT_STREQ(consoleStateName(0), "user");
    m[1] = 0x80;  // an undefined flag bit
    EXPECT_FALSE(parseStatus(m));
}

TEST(StreamWire, EnvelopeRejectsBadDims) {
    FrameEnvelope e;
    e.codec = Codec::TilesLz4;
    e.width = 100000;
    e.height = 10;
    std::vector<std::uint8_t> m;
    writeEnvelope(m, e);
    EXPECT_FALSE(parseEnvelope(m));
}
