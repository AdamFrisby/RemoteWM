#include "remotewm/stream/session.h"

#include <gtest/gtest.h>

#include "remotewm/stream/udp_transport.h"
#include "test_support.h"

using namespace remotewm::stream;

namespace {
struct Sink : FrameSink {
    std::vector<std::uint8_t> px;
    std::uint32_t w = 0, h = 0;
    int published = 0;
    std::optional<DecodeTarget> beginFrame(std::uint32_t ww, std::uint32_t hh, bool) override {
        if (ww != w || hh != h) {
            w = ww;
            h = hh;
            px.assign(std::size_t{w} * h * 4, 0);
        }
        return DecodeTarget{px.data(), w * 4, w, h};
    }
    void publish(const DecodeResult&, FrameTiming& t) override {
        t.publishNs = nowNs();
        ++published;
    }
    void cursorShape(std::uint16_t, std::uint16_t, std::uint16_t, std::uint16_t,
                     std::span<const std::uint8_t>) override {}
    void cursorPosition(std::int32_t, std::int32_t, bool) override {}
    std::vector<std::uint8_t> console;  // ADR 0014 console states in arrival order
    void consoleState(std::uint8_t flags) override { console.push_back(flags); }
};
}  // namespace

TEST(StreamSession, TileFramesAndInputEndToEndOverUdp) {
    std::vector<std::uint8_t> key(32, 3);
    auto srv = UdpTransport::listen("127.0.0.1", 47821, key);
    auto cli = UdpTransport::connect("127.0.0.1", 47821, key);
    ASSERT_TRUE(srv && cli);
    std::vector<InputEvent> injected;
    bool keyWanted = false;
    SenderCallbacks cb;
    cb.inject = [&](const InputEvent& e) { injected.push_back(e); };
    cb.keyframeRequested = [&] { keyWanted = true; };
    SenderSession sender(**srv, cb);
    (*srv)->setHandler([&](std::span<const std::uint8_t> m) { sender.onMessage(m); });
    Sink sink;
    ReceiverConfig rc;
    ReceiverSession recv(**cli, rc, sink);
    (*cli)->setHandler([&](std::span<const std::uint8_t> m) { recv.onMessage(m); });
    auto tick = [&] {
        sender.tick(nowNs());
        recv.tick(nowNs());
    };
    ASSERT_TRUE(test::pump({srv->get(), cli->get()}, [&] { return keyWanted; }, 3000, tick));

    const std::uint32_t w = 256, h = 128;
    EncoderConfig ec;
    ec.codec = Codec::TilesLz4;
    ec.width = w;
    ec.height = h;
    auto enc = makeEncoder(ec);
    ASSERT_TRUE(enc);
    std::vector<std::uint8_t> frame(std::size_t{w} * h * 4, 0x40);
    for (int i = 0; i < 3; ++i) {
        frame[std::size_t(i) * 4000] ^= 0xFF;
        auto e = (*enc)->encode(RawFrame{frame.data(), w * 4, w, h, {}, true}, i == 0);
        ASSERT_TRUE(e);
        FrameEnvelope env;
        env.codec = Codec::TilesLz4;
        env.flags = e->keyframe ? kVideoFlagKeyframe : 0;
        env.width = w;
        env.height = h;
        std::vector<std::uint8_t> bytes;
        writeEnvelope(bytes, env);
        bytes.insert(bytes.end(), e->payload.begin(), e->payload.end());
        (*enc)->assignedFrameId(sender.submit(Codec::TilesLz4, e->keyframe, std::move(bytes)));
    }
    InputEvent k;
    k.kind = InputKind::Key;
    k.pressed = true;
    k.a = 0x61;
    recv.sendInput(k);
    ASSERT_TRUE(test::pump(
        {srv->get(), cli->get()},
        [&] { return sink.published == 3 && !injected.empty() && recv.stats().inputAcked == 1; }, 3000, tick));
    for (std::size_t i = 0; i < frame.size(); i += 4)
        frame[i + 3] = 0xFF;  // decoder writes opaque alpha
    EXPECT_EQ(sink.px, frame);
    EXPECT_EQ(injected.size(), 1u);
    EXPECT_EQ(injected[0].a, 0x61);

    // ADR 0014: the sender's console state reaches the receiver's sink: the first Status ("user"), then once per
    // change.
    ASSERT_EQ(sink.console.size(), 1u);
    EXPECT_EQ(sink.console[0], 0);
    sender.setConsoleFlags(kStatusSecureDesktop | kStatusLocked);
    ASSERT_TRUE(test::pump({srv->get(), cli->get()}, [&] { return sink.console.size() == 2; }, 3000, tick));
    EXPECT_EQ(sink.console[1], kStatusSecureDesktop | kStatusLocked);
    sender.setConsoleFlags(0);
    ASSERT_TRUE(test::pump({srv->get(), cli->get()}, [&] { return sink.console.size() == 3; }, 3000, tick));
    EXPECT_EQ(sink.console[2], 0);
}
