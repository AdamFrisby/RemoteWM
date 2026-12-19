#include "microphone.h"

#include <array>
#ifdef _WIN32
#include <windows.h>
// MinGW's multimedia declarations require the Windows base types above.
#include <mmsystem.h>
#elif defined(REMOTEWM_SHELL_HAVE_PULSE)
#include <pulse/pulseaudio.h>
#endif

namespace {
#ifdef _WIN32
class Recorder final : public Microphone {
    struct Block {
        WAVEHDR header{};
        std::array<char, 640> bytes{};
    };
    HWAVEIN input_{};
    std::array<Block, 4> ring_{};
    std::size_t next_ = 0;

public:
    bool start() {
        WAVEFORMATEX format{WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0};
        if (::waveInOpen(&input_, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR)
            return false;
        for (auto& b : ring_) {
            b.header.lpData = b.bytes.data();
            b.header.dwBufferLength = static_cast<DWORD>(b.bytes.size());
            if (::waveInPrepareHeader(input_, &b.header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR ||
                ::waveInAddBuffer(input_, &b.header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR)
                return false;
        }
        return ::waveInStart(input_) == MMSYSERR_NOERROR;
    }
    ~Recorder() override {
        if (!input_)
            return;
        ::waveInReset(input_);
        for (auto& b : ring_)
            if (b.header.dwFlags & WHDR_PREPARED)
                ::waveInUnprepareHeader(input_, &b.header, sizeof(WAVEHDR));
        ::waveInClose(input_);
    }
    bool poll(QByteArray& pcm) override {
        for (std::size_t i = 0; i < ring_.size(); ++i) {
            auto& b = ring_[next_];
            if (!(b.header.dwFlags & WHDR_DONE))
                break;
            if (b.header.dwBytesRecorded > b.bytes.size())
                return false;
            if (pcm.size() >= 1920)
                pcm.clear();
            pcm.append(b.bytes.data(), b.header.dwBytesRecorded);
            if (::waveInAddBuffer(input_, &b.header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR)
                return false;
            next_ = (next_ + 1) % ring_.size();
        }
        return true;
    }
};
#elif defined(REMOTEWM_SHELL_HAVE_PULSE)
// Nonblocking mainloop. Do not let a stalled audio server block stop, shield or disconnect.
class Recorder final : public Microphone {
    pa_mainloop* loop_ = nullptr;
    pa_context* context_ = nullptr;
    pa_stream* stream_ = nullptr;

public:
    bool start() {
        loop_ = pa_mainloop_new();
        if (!loop_)
            return false;
        context_ = pa_context_new(pa_mainloop_get_api(loop_), "RemoteWM microphone");
        return context_ && pa_context_connect(context_, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) == 0;
    }
    ~Recorder() override {
        if (stream_) {
            pa_stream_disconnect(stream_);
            pa_stream_unref(stream_);
        }
        if (context_) {
            pa_context_disconnect(context_);
            pa_context_unref(context_);
        }
        if (loop_)
            pa_mainloop_free(loop_);
    }
    bool poll(QByteArray& pcm) override {
        for (int i = 0; i < 8; ++i) {
            const auto n = pa_mainloop_iterate(loop_, 0, nullptr);
            if (n < 0)
                return false;
            if (!n)
                break;
        }
        const auto state = pa_context_get_state(context_);
        if (state != PA_CONTEXT_READY)
            return PA_CONTEXT_IS_GOOD(state);
        if (!stream_) {
            const pa_sample_spec spec{PA_SAMPLE_S16LE, 16000, 1};
            stream_ = pa_stream_new(context_, "RemoteWM microphone", &spec, nullptr);
            const pa_buffer_attr attr{1920, UINT32_MAX, UINT32_MAX, UINT32_MAX, 640};
            return stream_ && pa_stream_connect_record(stream_, nullptr, &attr, PA_STREAM_ADJUST_LATENCY) == 0;
        }
        const auto streamState = pa_stream_get_state(stream_);
        if (streamState != PA_STREAM_READY)
            return PA_STREAM_IS_GOOD(streamState);
        for (int i = 0; i < 4 && pa_stream_readable_size(stream_); ++i) {
            const void* data = nullptr;
            std::size_t size = 0;
            if (pa_stream_peek(stream_, &data, &size) < 0)
                return false;
            if (!size)
                break;
            if (data && size <= 1920) {
                if (pcm.size() + size > 1920)
                    pcm.clear();
                pcm.append(static_cast<const char*>(data), static_cast<qsizetype>(size));
            }
            if (pa_stream_drop(stream_) < 0)
                return false;
        }
        return true;
    }
};
#endif
}  // namespace

bool Microphone::supported() {
#if defined(_WIN32) || defined(REMOTEWM_SHELL_HAVE_PULSE)
    return true;
#else
    return false;
#endif
}

std::unique_ptr<Microphone> Microphone::open() {
#if defined(_WIN32) || defined(REMOTEWM_SHELL_HAVE_PULSE)
    auto recorder = std::make_unique<Recorder>();
    if (recorder->start())
        return recorder;
#endif
    return {};
}
