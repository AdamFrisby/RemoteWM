// AudioPlayer: decouples FreeRDP's rdpsnd callbacks from the (blocking) audio server.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "remotewm/base/log.h"
#include "remotewm/rdp/audio.h"

namespace remotewm::rdp {

namespace {
constexpr const char* kLog = "rdp.audio";
using Clock = std::chrono::steady_clock;
}  // namespace

const char* toString(AudioOutputState s) noexcept {
    switch (s) {
        case AudioOutputState::Idle:
            return "idle";
        case AudioOutputState::Playing:
            return "playing";
        case AudioOutputState::Muted:
            return "muted";
        case AudioOutputState::NoAudioServer:
            return "no_audio_server";
        case AudioOutputState::NotBuilt:
            return "not_built";
    }
    return "unknown";
}

void applyGainS16(std::span<std::uint8_t> pcm, float gain) noexcept {
    if (!(gain >= 0.0f))
        gain = 0.0f;  // also catches NaN
    if (gain >= 1.0f)
        return;
    const auto g = static_cast<std::int32_t>(gain * 32768.0f + 0.5f);  // Q15
    for (std::size_t i = 0; i + 1 < pcm.size(); i += 2) {
        const auto v = static_cast<std::int16_t>(static_cast<std::uint16_t>(pcm[i] | (pcm[i + 1] << 8)));
        const std::int32_t scaled = std::clamp((static_cast<std::int32_t>(v) * g) >> 15, -32768, 32767);
        const auto u = static_cast<std::uint16_t>(static_cast<std::int16_t>(scaled));
        pcm[i] = static_cast<std::uint8_t>(u & 0xFF);
        pcm[i + 1] = static_cast<std::uint8_t>(u >> 8);
    }
}

struct AudioPlayer::State {
    AudioBackendFactory factory;
    std::function<void(const AudioStatus&)> onStatus;
    Config cfg;

    std::mutex mu;
    std::condition_variable cv, finishedCv;
    std::deque<std::vector<std::uint8_t>> queue;
    std::size_t queuedBytes = 0;
    AudioStatus st;        // guarded by mu
    AudioStatus notified;  // last status handed to onStatus (guarded by notifyMu)
    bool everNotified = false;
    std::mutex notifyMu;
    std::uint64_t openEpoch = 0;  // bumped by audioOpen/audioClose/reset: the thread re-evaluates the backend
    bool stop = false, finished = false;
    std::thread thread;

    // audio-thread only
    std::unique_ptr<IAudioBackend> backend;
    bool backendOpen = false;
    AudioFormat backendFormat;
    Clock::time_point lastOpenAttempt{};
    bool openFailed = false;

    std::size_t maxQueueBytes() const {  // mu held
        const std::uint64_t bps = static_cast<std::uint64_t>(st.format.sampleRate) * st.format.bytesPerFrame();
        return static_cast<std::size_t>(std::max<std::uint64_t>(bps * cfg.maxQueueMs / 1000, 4096));
    }
    void notify() {
        AudioStatus cur;
        {
            std::lock_guard lk(mu);
            cur = st;
        }
        {
            std::lock_guard lk(notifyMu);
            if (everNotified && notified.sameAs(cur))
                return;
            notified = cur;
            everNotified = true;
        }
        log::info(kLog, "audio.status",
                  {{"state", toString(cur.state)},
                   {"rate", cur.format.sampleRate},
                   {"channels", cur.format.channels},
                   {"muted", cur.muted}});
        if (onStatus)
            onStatus(cur);
    }
    void closeBackend() {
        if (backend && backendOpen)
            backend->close();
        backendOpen = false;
    }
    // Computes the state that follows from flags when no PCM is being written.
    static AudioOutputState passiveState(const AudioStatus& s, bool haveFactory, bool failed) {
        if (!s.remoteActive)
            return AudioOutputState::Idle;
        if (s.muted)
            return AudioOutputState::Muted;
        if (!haveFactory)
            return AudioOutputState::NotBuilt;
        return failed ? AudioOutputState::NoAudioServer : AudioOutputState::Playing;
    }

    void run() {
        std::uint64_t seenEpoch = 0;
        for (;;) {
            std::vector<std::uint8_t> chunk;
            AudioFormat fmt;
            bool muted = false, active = false;
            float volume = 1.0f;
            {
                std::unique_lock lk(mu);
                cv.wait(lk, [&] { return stop || !queue.empty() || openEpoch != seenEpoch; });
                if (stop)
                    break;
                if (openEpoch != seenEpoch) {
                    seenEpoch = openEpoch;
                    openFailed = false;
                    lastOpenAttempt = {};
                }
                if (!queue.empty()) {
                    chunk = std::move(queue.front());
                    queue.pop_front();
                    queuedBytes -= chunk.size();
                }
                fmt = st.format;
                muted = st.muted;
                active = st.remoteActive;
                volume = st.volume;
            }
            if (muted || !factory || !fmt.valid() || (!active && chunk.empty())) {
                // Release the audio server stream while we have nothing to play (follow-focus).
                closeBackend();
                if (!chunk.empty()) {
                    std::lock_guard lk(mu);
                    st.framesDropped += chunk.size() / std::max<std::uint32_t>(fmt.bytesPerFrame(), 1);
                }
                {
                    std::lock_guard lk(mu);
                    st.state = passiveState(st, static_cast<bool>(factory), false);
                    if (st.state != AudioOutputState::NoAudioServer)
                        st.detail.clear();
                }
                notify();
                continue;
            }
            if (backendOpen && !(backendFormat == fmt))
                closeBackend();
            if (!backendOpen) {
                const auto now = Clock::now();
                if (!openFailed || now - lastOpenAttempt >= std::chrono::milliseconds(cfg.retryOpenMs)) {
                    lastOpenAttempt = now;
                    if (!backend)
                        backend = factory();
                    Status os = backend ? backend->open(fmt) : fail(ErrorCode::Unavailable, "no audio backend");
                    if (os) {
                        backendOpen = true;
                        backendFormat = fmt;
                        openFailed = false;
                    } else {
                        openFailed = true;
                        std::lock_guard lk(mu);
                        st.detail = os.error().message.substr(0, 200);
                    }
                }
            }
            const std::uint64_t frames = chunk.size() / fmt.bytesPerFrame();
            if (!backendOpen) {
                {
                    std::lock_guard lk(mu);
                    st.framesDropped += frames;
                    st.state = AudioOutputState::NoAudioServer;
                }
                notify();
                continue;
            }
            if (chunk.empty()) {
                {
                    std::lock_guard lk(mu);
                    st.state = AudioOutputState::Playing;
                    st.detail.clear();
                }
                notify();
                continue;
            }
            applyGainS16(chunk, volume);
            const Status ws = backend->write(chunk);  // may block: dedicated thread
            bool drained = false;
            {
                std::lock_guard lk(mu);
                drained = !st.remoteActive && queue.empty();
                if (ws) {
                    st.framesPlayed += frames;
                    st.state = passiveState(st, true, false);
                    st.detail.clear();
                } else {
                    st.framesDropped += frames;
                    st.state = passiveState(st, true, true);
                    st.detail = ws.error().message.substr(0, 200);
                }
            }
            if (!ws) {
                closeBackend();
                openFailed = true;
                lastOpenAttempt = Clock::now();
            } else if (drained) {
                closeBackend();  // remote stopped and everything queued was played
            }
            notify();
        }
        closeBackend();
        backend.reset();
        std::lock_guard lk(mu);
        finished = true;
        finishedCv.notify_all();
    }
};

AudioPlayer::AudioPlayer(AudioBackendFactory factory, std::function<void(const AudioStatus&)> onStatus)
    : AudioPlayer(std::move(factory), std::move(onStatus), Config{}) {}

AudioPlayer::AudioPlayer(AudioBackendFactory factory, std::function<void(const AudioStatus&)> onStatus, Config config)
    : s_(std::make_shared<State>()) {
    s_->factory = std::move(factory);
    s_->onStatus = std::move(onStatus);
    s_->cfg = config;
    s_->thread = std::thread([s = s_] {
        try {
            s->run();
        } catch (...) {
            std::lock_guard lk(s->mu);
            s->finished = true;
            s->finishedCv.notify_all();
        }
    });
}

AudioPlayer::~AudioPlayer() {
    bool done;
    {
        std::unique_lock lk(s_->mu);
        s_->stop = true;
        s_->cv.notify_all();
        // A backend stuck in a blocking write must not hang the worker's shutdown: the thread
        // keeps the shared state alive and is abandoned (the process is about to exit).
        done = s_->finishedCv.wait_for(lk, std::chrono::milliseconds(1500), [&] { return s_->finished; });
    }
    if (done)
        s_->thread.join();
    else {
        log::warn(kLog, "audio.thread_abandoned");
        s_->onStatus = nullptr;  // best effort; the thread is blocked inside the backend
        s_->thread.detach();
    }
}

void AudioPlayer::setMuted(bool muted) {
    {
        std::lock_guard lk(s_->mu);
        if (s_->st.muted == muted)
            return;
        s_->st.muted = muted;
        if (muted) {  // drop what is queued: nothing may play after a mute request
            for (const auto& c : s_->queue)
                s_->st.framesDropped += c.size() / std::max<std::uint32_t>(s_->st.format.bytesPerFrame(), 1);
            s_->queue.clear();
            s_->queuedBytes = 0;
        }
        ++s_->openEpoch;
        s_->cv.notify_all();
    }
}

void AudioPlayer::setVolume(float volume) {
    if (!(volume >= 0.0f))
        volume = 0.0f;
    volume = std::min(volume, 1.0f);
    std::lock_guard lk(s_->mu);
    if (s_->st.volume == volume)
        return;
    s_->st.volume = volume;
    ++s_->openEpoch;
    s_->cv.notify_all();
}

AudioStatus AudioPlayer::status() const {
    std::lock_guard lk(s_->mu);
    return s_->st;
}

void AudioPlayer::reset() {
    std::lock_guard lk(s_->mu);
    s_->st.negotiated = false;
    s_->st.remoteActive = false;
    s_->queue.clear();
    s_->queuedBytes = 0;
    ++s_->openEpoch;
    s_->cv.notify_all();
}

void AudioPlayer::audioNegotiated() {
    std::lock_guard lk(s_->mu);
    if (s_->st.negotiated)
        return;
    s_->st.negotiated = true;
    ++s_->openEpoch;
    s_->cv.notify_all();
}

void AudioPlayer::audioOpen(const AudioFormat& format) {
    std::lock_guard lk(s_->mu);
    if (!format.valid())
        return;
    if (!(s_->st.format == format)) {
        s_->queue.clear();
        s_->queuedBytes = 0;
    }
    s_->st.format = format;
    s_->st.remoteActive = true;
    s_->st.negotiated = true;
    ++s_->openEpoch;
    s_->cv.notify_all();
}

std::uint32_t AudioPlayer::audioPlay(std::span<const std::uint8_t> pcm) {
    std::lock_guard lk(s_->mu);
    State& s = *s_;
    const std::uint32_t bpf = s.st.format.bytesPerFrame();
    if (!s.st.remoteActive || bpf == 0 || pcm.empty())
        return 0;
    const std::size_t usable = pcm.size() - pcm.size() % bpf;
    if (usable == 0)
        return 0;
    if (s.st.muted) {  // never queue muted audio
        s.st.framesDropped += usable / bpf;
        return 0;
    }
    const std::size_t cap = s.maxQueueBytes();
    while (!s.queue.empty() && s.queuedBytes + usable > cap) {  // overflow: drop the oldest audio
        s.st.framesDropped += s.queue.front().size() / bpf;
        s.queuedBytes -= s.queue.front().size();
        s.queue.pop_front();
    }
    if (usable > cap) {
        s.st.framesDropped += usable / bpf;
        return 0;
    }
    s.queue.emplace_back(pcm.begin(), pcm.begin() + static_cast<std::ptrdiff_t>(usable));
    s.queuedBytes += usable;
    s.cv.notify_all();
    const std::uint64_t bps = static_cast<std::uint64_t>(s.st.format.sampleRate) * bpf;
    return static_cast<std::uint32_t>(
        std::min<std::uint64_t>(s.queuedBytes * 1000ull / std::max<std::uint64_t>(bps, 1), 10000));
}

void AudioPlayer::audioClose() {
    std::lock_guard lk(s_->mu);
    if (!s_->st.remoteActive)
        return;
    s_->st.remoteActive = false;
    ++s_->openEpoch;
    s_->cv.notify_all();
}

}  // namespace remotewm::rdp
