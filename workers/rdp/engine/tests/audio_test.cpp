// Unit tests of the PCM path with a fake audio backend: gain, mute, queue bounds, "no audio
// server" state and recovery, format changes. No FreeRDP objects, no real audio device.
#include "remotewm/rdp/audio.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace remotewm;
using namespace remotewm::rdp;
using namespace std::chrono_literals;

namespace {
struct Shared {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::uint8_t> written;
    std::vector<AudioFormat> opens;
    int closes = 0;
    bool serverUp = true;
    bool failWrites = false;
    bool blockWrites = false;
    std::vector<AudioStatus> statuses;
};
class FakeBackend : public IAudioBackend {
public:
    explicit FakeBackend(std::shared_ptr<Shared> s) : s_(std::move(s)) {}
    Status open(const AudioFormat& f) override {
        std::lock_guard lk(s_->m);
        if (!s_->serverUp)
            return fail(ErrorCode::Unavailable, "audio server unreachable: Connection refused");
        s_->opens.push_back(f);
        return {};
    }
    Status write(std::span<const std::uint8_t> pcm) override {
        std::unique_lock lk(s_->m);
        s_->cv.wait(lk, [&] { return !s_->blockWrites; });
        if (s_->failWrites)
            return fail(ErrorCode::IoError, "audio write failed: Connection terminated");
        s_->written.insert(s_->written.end(), pcm.begin(), pcm.end());
        return {};
    }
    void close() override {
        std::lock_guard lk(s_->m);
        ++s_->closes;
    }

private:
    std::shared_ptr<Shared> s_;
};
template <typename F>
bool waitFor(F&& pred, std::chrono::milliseconds t = 3s) {
    const auto end = std::chrono::steady_clock::now() + t;
    while (std::chrono::steady_clock::now() < end) {
        if (pred())
            return true;
        std::this_thread::sleep_for(2ms);
    }
    return pred();
}
std::vector<std::uint8_t> samples(std::initializer_list<std::int16_t> v) {
    std::vector<std::uint8_t> out;
    for (std::int16_t s : v) {
        out.push_back(static_cast<std::uint8_t>(static_cast<std::uint16_t>(s) & 0xFF));
        out.push_back(static_cast<std::uint8_t>(static_cast<std::uint16_t>(s) >> 8));
    }
    return out;
}
std::int16_t sampleAt(const std::vector<std::uint8_t>& b, std::size_t i) {
    return static_cast<std::int16_t>(static_cast<std::uint16_t>(b[i * 2] | (b[i * 2 + 1] << 8)));
}
struct Rig {
    std::shared_ptr<Shared> sh = std::make_shared<Shared>();
    std::unique_ptr<AudioPlayer> player;
    explicit Rig(AudioPlayer::Config cfg = {}, bool withBackend = true) {
        AudioBackendFactory f;
        if (withBackend)
            f = [s = sh]() -> std::unique_ptr<IAudioBackend> { return std::make_unique<FakeBackend>(s); };
        player = std::make_unique<AudioPlayer>(
            f,
            [s = sh](const AudioStatus& st) {
                std::lock_guard lk(s->m);
                s->statuses.push_back(st);
            },
            cfg);
    }
    std::size_t written() {
        std::lock_guard lk(sh->m);
        return sh->written.size();
    }
    bool sawState(AudioOutputState st) {
        std::lock_guard lk(sh->m);
        for (const auto& s : sh->statuses)
            if (s.state == st)
                return true;
        return false;
    }
};
const AudioFormat k44{44100, 2, 16};
}  // namespace

TEST(AudioGain, ScalesAndSaturates) {
    auto pcm = samples({1000, -1000, 32767, -32768, 0});
    applyGainS16(pcm, 0.5f);
    EXPECT_EQ(sampleAt(pcm, 0), 500);
    EXPECT_EQ(sampleAt(pcm, 1), -500);
    EXPECT_NEAR(sampleAt(pcm, 2), 16383, 1);
    EXPECT_EQ(sampleAt(pcm, 3), -16384);
    EXPECT_EQ(sampleAt(pcm, 4), 0);
    auto same = samples({123, -456});
    applyGainS16(same, 1.0f);
    EXPECT_EQ(sampleAt(same, 0), 123);
    applyGainS16(same, 7.0f);  // never amplifies
    EXPECT_EQ(sampleAt(same, 1), -456);
    applyGainS16(same, 0.0f);
    EXPECT_EQ(sampleAt(same, 0), 0);
    EXPECT_EQ(sampleAt(same, 1), 0);
    auto nan = samples({100});
    applyGainS16(nan, std::nanf(""));
    EXPECT_EQ(sampleAt(nan, 0), 0);
    std::vector<std::uint8_t> odd{1, 2, 3};  // trailing byte is left alone, no overrun
    applyGainS16(odd, 0.5f);
    EXPECT_EQ(odd[2], 3);
    EXPECT_FALSE(AudioFormat{}.valid());
    EXPECT_FALSE((AudioFormat{44100, 2, 8}).valid());
    EXPECT_FALSE((AudioFormat{1, 2, 16}).valid());
    EXPECT_TRUE(k44.valid());
    EXPECT_EQ(k44.bytesPerFrame(), 4u);
}

TEST(AudioPlayer, StartsMutedAndNeverPlaysMutedAudio) {
    Rig r;
    EXPECT_TRUE(r.player->status().muted);
    r.player->audioNegotiated();
    r.player->audioOpen(k44);
    const auto pcm = samples({1, 2, 3, 4, 5, 6, 7, 8});
    EXPECT_EQ(r.player->audioPlay(pcm), 0u);
    ASSERT_TRUE(waitFor([&] { return r.sawState(AudioOutputState::Muted); }));
    EXPECT_EQ(r.written(), 0u);
    {
        std::lock_guard lk(r.sh->m);
        EXPECT_TRUE(r.sh->opens.empty()) << "a muted session must not hold an audio server stream";
    }
    EXPECT_EQ(r.player->status().framesDropped, 4u);  // 16 bytes of 16-bit stereo
    EXPECT_EQ(r.player->status().framesPlayed, 0u);
}

TEST(AudioPlayer, PlaysWithGainThenMuteStopsImmediately) {
    Rig r;
    r.player->setMuted(false);
    r.player->setVolume(0.5f);
    r.player->audioNegotiated();
    r.player->audioOpen(k44);
    ASSERT_TRUE(waitFor([&] { return r.sawState(AudioOutputState::Playing); }));
    r.player->audioPlay(samples({2000, -2000, 400, -400}));
    ASSERT_TRUE(waitFor([&] { return r.written() == 8; }));
    {
        std::lock_guard lk(r.sh->m);
        ASSERT_EQ(r.sh->opens.size(), 1u);
        EXPECT_EQ(r.sh->opens[0], k44);
        EXPECT_EQ(sampleAt(r.sh->written, 0), 1000);
        EXPECT_EQ(sampleAt(r.sh->written, 1), -1000);
        EXPECT_EQ(sampleAt(r.sh->written, 2), 200);
    }
    EXPECT_EQ(r.player->status().framesPlayed, 2u);
    // a partial trailing frame is not written
    r.player->audioPlay(samples({1, 1, 1}));
    ASSERT_TRUE(waitFor([&] { return r.written() == 12; }));
    // mute: stream released, nothing more is written
    r.player->setMuted(true);
    ASSERT_TRUE(waitFor([&] {
        std::lock_guard lk(r.sh->m);
        return r.sh->closes >= 1;
    }));
    r.player->audioPlay(samples({9, 9, 9, 9}));
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(r.written(), 12u);
    EXPECT_TRUE(r.sawState(AudioOutputState::Muted));
    // un-mute (focus returns): plays again on a fresh stream
    r.player->setMuted(false);
    r.player->setVolume(1.0f);
    r.player->audioPlay(samples({7, 7}));
    ASSERT_TRUE(waitFor([&] { return r.written() == 16; }));
    std::lock_guard lk(r.sh->m);
    EXPECT_EQ(r.sh->opens.size(), 2u);
    EXPECT_EQ(sampleAt(r.sh->written, 6), 7);
}

TEST(AudioPlayer, NoAudioServerIsADistinctNonFatalStateAndRecovers) {
    AudioPlayer::Config cfg;
    cfg.retryOpenMs = 30;
    Rig r(cfg);
    {
        std::lock_guard lk(r.sh->m);
        r.sh->serverUp = false;
    }
    r.player->setMuted(false);
    r.player->audioOpen(k44);
    ASSERT_TRUE(waitFor([&] { return r.sawState(AudioOutputState::NoAudioServer); }));
    EXPECT_NE(r.player->status().detail.find("unreachable"), std::string::npos);
    (void)r.player->audioPlay(samples({1, 1, 2, 2}));  // still accepted, never an error for the session
    ASSERT_TRUE(waitFor([&] { return r.player->status().framesDropped >= 2; }));
    EXPECT_EQ(r.written(), 0u);
    // the audio server appears later: the next audio is played without a reconnect of the session
    {
        std::lock_guard lk(r.sh->m);
        r.sh->serverUp = true;
    }
    ASSERT_TRUE(waitFor([&] {
        r.player->audioPlay(samples({5, 5}));
        return r.written() > 0;
    }));
    EXPECT_EQ(r.player->status().state, AudioOutputState::Playing);
    EXPECT_TRUE(r.player->status().detail.empty());
    // a server that dies mid-stream: back to NoAudioServer, then recovery again
    {
        std::lock_guard lk(r.sh->m);
        r.sh->failWrites = true;
        r.sh->statuses.clear();
    }
    ASSERT_TRUE(waitFor([&] {
        r.player->audioPlay(samples({5, 5}));
        return r.sawState(AudioOutputState::NoAudioServer);
    }));
    {
        std::lock_guard lk(r.sh->m);
        r.sh->failWrites = false;
    }
    const std::size_t before = r.written();
    ASSERT_TRUE(waitFor([&] {
        r.player->audioPlay(samples({6, 6}));
        return r.written() > before;
    }));
}

TEST(AudioPlayer, NotBuiltWithoutBackend) {
    Rig r({}, false);
    r.player->setMuted(false);
    r.player->audioOpen(k44);
    r.player->audioPlay(samples({1, 1}));
    ASSERT_TRUE(waitFor([&] { return r.sawState(AudioOutputState::NotBuilt); }));
    EXPECT_EQ(r.player->status().framesPlayed, 0u);
}

TEST(AudioPlayer, QueueIsBoundedAndNeverBlocksTheCaller) {
    AudioPlayer::Config cfg;
    cfg.maxQueueMs = 100;  // 44100 * 4 / 10 = 17640 bytes
    Rig r(cfg);
    r.player->setMuted(false);
    r.player->audioOpen(k44);
    ASSERT_TRUE(waitFor([&] { return r.sawState(AudioOutputState::Playing); }));
    {
        std::lock_guard lk(r.sh->m);
        r.sh->blockWrites = true;  // audio server stalls
    }
    const std::vector<std::uint8_t> chunk(4096, 1);
    const auto t0 = std::chrono::steady_clock::now();
    std::uint32_t latency = 0;
    for (int i = 0; i < 200; ++i)
        latency = r.player->audioPlay(chunk);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 500ms) << "audioPlay must not block on a stalled server";
    EXPECT_LE(latency, 110u);
    EXPECT_GT(r.player->status().framesDropped, 0u);
    {
        std::lock_guard lk(r.sh->m);
        r.sh->blockWrites = false;
    }
    r.sh->cv.notify_all();
    ASSERT_TRUE(waitFor([&] { return r.written() > 0; }));
    // an absurdly large single chunk is dropped, not queued
    const std::vector<std::uint8_t> giant(1 << 20, 1);
    const auto dropped = r.player->status().framesDropped;
    r.player->audioPlay(giant);
    EXPECT_EQ(r.player->status().framesDropped, dropped + giant.size() / 4);
}

TEST(AudioPlayer, FormatChangeReopensAndCloseDrains) {
    Rig r;
    r.player->setMuted(false);
    r.player->audioOpen(k44);
    r.player->audioPlay(samples({1, 1}));
    ASSERT_TRUE(waitFor([&] { return r.written() == 4; }));
    const AudioFormat k48{48000, 1, 16};
    r.player->audioOpen(k48);
    r.player->audioPlay(samples({2}));
    ASSERT_TRUE(waitFor([&] { return r.written() == 6; }));
    {
        std::lock_guard lk(r.sh->m);
        ASSERT_EQ(r.sh->opens.size(), 2u);
        EXPECT_EQ(r.sh->opens[1], k48);
    }
    // close after queuing: what was queued is still played, then the state returns to idle
    r.player->audioPlay(samples({3, 4}));
    r.player->audioClose();
    ASSERT_TRUE(waitFor([&] { return r.written() == 10; }));
    ASSERT_TRUE(waitFor([&] { return r.player->status().state == AudioOutputState::Idle; }));
    EXPECT_FALSE(r.player->status().remoteActive);
    EXPECT_EQ(r.player->audioPlay(samples({5})), 0u);  // not open: ignored
    std::this_thread::sleep_for(30ms);
    EXPECT_EQ(r.written(), 10u);
    // invalid formats are ignored
    r.player->audioOpen(AudioFormat{44100, 2, 8});
    EXPECT_FALSE(r.player->status().remoteActive);
    // reset (disconnect) forgets negotiation
    r.player->audioNegotiated();
    EXPECT_TRUE(r.player->status().negotiated);
    r.player->reset();
    EXPECT_FALSE(r.player->status().negotiated);
}

TEST(AudioPlayer, DestructorDoesNotHangOnStalledBackend) {
    auto r = std::make_unique<Rig>();
    r->player->setMuted(false);
    r->player->audioOpen(k44);
    ASSERT_TRUE(waitFor([&] { return r->sawState(AudioOutputState::Playing); }));
    auto sh = r->sh;
    {
        std::lock_guard lk(sh->m);
        sh->blockWrites = true;
    }
    r->player->audioPlay(samples({1, 1}));
    std::this_thread::sleep_for(50ms);
    const auto t0 = std::chrono::steady_clock::now();
    r->player.reset();  // audio thread is stuck inside write(): bounded wait, then abandoned
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 4s);
    {
        std::lock_guard lk(sh->m);
        sh->blockWrites = false;
    }
    sh->cv.notify_all();
    std::this_thread::sleep_for(50ms);  // let the abandoned thread finish cleanly
}
