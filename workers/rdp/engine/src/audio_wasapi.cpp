// WASAPI shared-mode playback backend for the Windows controller (ADR 0016), the counterpart of audio_pulse.cpp.
// PCM S16LE at the server's rate / channel count; the audio engine converts to the mix format
// (AUTOCONVERTPCM | SRC_DEFAULT_QUALITY). write() is called on AudioPlayer's own thread and may wait for room in the
// endpoint buffer (~100 ms), which is what the player expects from a blocking sink.
#include <windows.h>
// after windows.h
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "remotewm/rdp/audio.h"

namespace remotewm::rdp {

namespace {
template <typename T>
void release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

class WasapiBackend final : public IAudioBackend {
public:
    ~WasapiBackend() override { close(); }

    Status open(const AudioFormat& f) override {
        close();
        if (!f.valid())
            return fail(ErrorCode::InvalidArgument, "unsupported PCM format");
        const HRESULT init = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        comInit_ = SUCCEEDED(init);
        IMMDeviceEnumerator* en = nullptr;
        IMMDevice* dev = nullptr;
        HRESULT hr = ::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en));
        if (SUCCEEDED(hr))
            hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
        if (SUCCEEDED(hr))
            hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client_));
        release(dev);
        release(en);
        if (FAILED(hr) || !client_) {
            close();
            return fail(ErrorCode::Unavailable, "no audio output device (WASAPI " + hex(hr) + ")");
        }
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = f.channels;
        wf.nSamplesPerSec = f.sampleRate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = static_cast<WORD>(f.bytesPerFrame());
        wf.nAvgBytesPerSec = f.sampleRate * wf.nBlockAlign;
        const REFERENCE_TIME bufferDuration = 1'000'000;  // 100 ms in 100 ns units
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 bufferDuration, 0, &wf, nullptr);
        if (SUCCEEDED(hr))
            hr = client_->GetBufferSize(&bufferFrames_);
        if (SUCCEEDED(hr))
            hr = client_->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render_));
        if (FAILED(hr)) {
            close();
            return fail(ErrorCode::Unavailable, "audio stream could not be opened (WASAPI " + hex(hr) + ")");
        }
        frameBytes_ = f.bytesPerFrame();
        started_ = false;
        return {};
    }

    Status write(std::span<const std::uint8_t> pcm) override {
        if (!client_ || !render_)
            return fail(ErrorCode::Unavailable, "audio stream not open");
        std::size_t off = 0;
        int idle = 0;
        while (off + frameBytes_ <= pcm.size()) {
            UINT32 padding = 0;
            if (FAILED(client_->GetCurrentPadding(&padding)))
                return fail(ErrorCode::IoError, "audio device lost");
            const UINT32 room = bufferFrames_ - std::min(padding, bufferFrames_);
            if (room == 0) {
                if (!started_)
                    start();
                if (++idle > 400)  // ~2 s without progress: the device is stuck
                    return fail(ErrorCode::IoError, "audio device stalled");
                ::Sleep(5);
                continue;
            }
            idle = 0;
            const UINT32 frames = std::min<UINT32>(room, static_cast<UINT32>((pcm.size() - off) / frameBytes_));
            BYTE* dst = nullptr;
            if (FAILED(render_->GetBuffer(frames, &dst)))
                return fail(ErrorCode::IoError, "audio write failed");
            std::memcpy(dst, pcm.data() + off, std::size_t{frames} * frameBytes_);
            render_->ReleaseBuffer(frames, 0);
            off += std::size_t{frames} * frameBytes_;
        }
        if (!started_)
            start();
        return {};
    }

    void close() override {
        if (client_ && started_)
            client_->Stop();  // no drain: closing must not block (mute / shutdown)
        started_ = false;
        release(render_);
        release(client_);
        if (comInit_) {
            ::CoUninitialize();
            comInit_ = false;
        }
    }

private:
    static std::string hex(HRESULT hr) {
        char buf[16];
        std::snprintf(buf, sizeof buf, "0x%08lx", static_cast<unsigned long>(hr));
        return buf;
    }
    void start() {
        if (client_ && SUCCEEDED(client_->Start()))
            started_ = true;
    }

    IAudioClient* client_ = nullptr;
    IAudioRenderClient* render_ = nullptr;
    UINT32 bufferFrames_ = 0;
    std::uint32_t frameBytes_ = 4;
    bool started_ = false;
    bool comInit_ = false;
};
}  // namespace

AudioBackendFactory makeWasapiBackendFactory() {
    return []() -> std::unique_ptr<IAudioBackend> { return std::make_unique<WasapiBackend>(); };
}

}  // namespace remotewm::rdp
