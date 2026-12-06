// runSender (sender.h): the product sender loop over a fake capture and the real UDP transport: frames reach a
// ReceiverSession, input reaches the injector, and session mode ends the sender when no client arrives / when the
// client goes silent (what remotewm-companion and remotewm-host rely on to reap per-session senders).
#include "remotewm/stream/sender.h"

#include <gtest/gtest.h>

#include <atomic>
#include <mutex>
#include <thread>

#include "remotewm/stream/session.h"
#include "remotewm/stream/udp_transport.h"
#include "test_support.h"

using namespace remotewm::stream;

namespace {

// 128x64 BGRX canvas; damage when the test asks for it.
class FakeCapture final : public CaptureSource {
public:
    FakeCapture() : px_(std::size_t{kW} * kH * 4, 0x30), frame_(px_) {}
    std::uint32_t width() const override { return kW; }
    std::uint32_t height() const override { return kH; }
    bool pump() override { return damage_.load(); }
    bool damagePending() const override { return damage_.load() || all_; }
    std::uint64_t firstDamageNs() const override { return nowNs(); }
    void markAllDamaged() override { all_ = true; }
    std::vector<Rect> capture(bool& full) override {
        std::lock_guard lk(m_);
        frame_ = px_;  // readback: the encoder works on this copy
        full = true;
        all_ = false;
        damage_ = false;
        return {};
    }
    const std::uint8_t* frame() const override { return frame_.data(); }
    std::uint32_t stride() const override { return kW * 4; }
    std::optional<CursorImage> takeCursorShape() override { return std::nullopt; }
    bool pointer(std::int32_t& x, std::int32_t& y) override {
        x = y = 1;
        return true;
    }
    void wait(std::uint64_t ns, const Waker& w) override {
        pollfd p{w.fd(), POLLIN, 0};
        ::poll(&p, 1, static_cast<int>(std::min<std::uint64_t>(ns / 1'000'000 + 1, 20)));
    }
    std::string describe() const override { return "fake"; }
    void paint(std::uint8_t v) {
        std::lock_guard lk(m_);
        std::fill(px_.begin(), px_.end(), v);
        damage_ = true;
    }

private:
    static constexpr std::uint32_t kW = 128, kH = 64;
    std::mutex m_;
    std::vector<std::uint8_t> px_, frame_;
    std::atomic<bool> damage_{false};
    bool all_ = true;
};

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
};

SenderOptions sessionOptions() {
    SenderOptions o;
    o.enc.codec = Codec::TilesZstd;
    o.enc.threads = 1;
    o.maxFps = 120;
    o.sessionMode = true;
    o.firstPeerTimeoutNs = 400'000'000;
    o.peerSilenceNs = 300'000'000;
    return o;
}

}  // namespace

TEST(StreamSender, SessionModeEndsWhenNoClientArrives) {
    std::vector<std::uint8_t> key(32, 7);
    auto srv = UdpTransport::listen("127.0.0.1", 0, key);
    ASSERT_TRUE(srv);
    EXPECT_NE((*srv)->localPort(), 0);
    FakeCapture cap;
    std::atomic<bool> stop{false};
    const auto t0 = nowNs();
    EXPECT_EQ(runSender(**srv, cap, {}, sessionOptions(), stop), SenderExit::NoPeer);
    EXPECT_LT(nowNs() - t0, 3'000'000'000ull);
}

TEST(StreamSender, FramesAndInputThenSessionEndsWhenTheClientGoesSilent) {
    std::vector<std::uint8_t> key(32, 9);
    auto srv = UdpTransport::listen("127.0.0.1", 0, key);
    ASSERT_TRUE(srv);
    const std::uint16_t port = (*srv)->localPort();
    FakeCapture cap;
    std::mutex injMu;
    std::vector<InputEvent> injected;
    std::atomic<bool> stop{false};
    std::atomic<int> exitCode{-1};
    std::thread sender([&] {
        const auto e = runSender(
            **srv, cap,
            [&](const InputEvent& ev) {
                std::lock_guard lk(injMu);
                injected.push_back(ev);
            },
            sessionOptions(), stop);
        exitCode = static_cast<int>(e);
    });

    {
        auto cli = UdpTransport::connect("127.0.0.1", port, key);
        ASSERT_TRUE(cli);
        Sink sink;
        ReceiverConfig rc;
        rc.hardwareDecode = false;
        rc.decodeThreads = 1;
        ReceiverSession recv(**cli, rc, sink);
        (*cli)->setHandler([&](std::span<const std::uint8_t> m) { recv.onMessage(m); });
        auto tick = [&] { recv.tick(nowNs()); };
        ASSERT_TRUE(test::pump({cli->get()}, [&] { return sink.published >= 1; }, 3000, tick)) << "no first frame";
        EXPECT_EQ(sink.w, 128u);
        EXPECT_EQ(sink.px[0], 0x30);
        cap.paint(0x77);
        ASSERT_TRUE(test::pump(
            {cli->get()}, [&] { return !sink.px.empty() && sink.px[0] == 0x77; }, 3000, tick))
            << "damage not streamed";
        InputEvent k;
        k.kind = InputKind::Key;
        k.pressed = true;
        k.a = 0x61;
        recv.sendInput(k);
        ASSERT_TRUE(test::pump(
            {cli->get()},
            [&] {
                std::lock_guard lk(injMu);
                return !injected.empty();
            },
            3000, tick))
            << "input not injected";
        std::lock_guard lk(injMu);
        EXPECT_EQ(injected.front().kind, InputKind::Key);
        EXPECT_EQ(injected.front().a, 0x61);
    }  // the client goes away without a word

    for (int i = 0; i < 300 && exitCode.load() < 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    stop = true;
    sender.join();
    EXPECT_EQ(exitCode.load(), static_cast<int>(SenderExit::PeerGone));
    // The sender never leaves a key held: its last injection is a release-all.
    std::lock_guard lk(injMu);
    ASSERT_FALSE(injected.empty());
    EXPECT_EQ(injected.back().kind, InputKind::ReleaseAll);
}
