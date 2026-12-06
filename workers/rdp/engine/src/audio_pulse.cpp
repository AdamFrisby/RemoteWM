// PulseAudio / PipeWire-pulse playback backend (libpulse-simple). Compiled to a stub when the
// library is not available (REMOTEWM_RDP_HAVE_PULSE undefined): audio then reports "not built".
#include "remotewm/rdp/audio.h"

#ifdef REMOTEWM_RDP_HAVE_PULSE
#include <pulse/error.h>
#include <pulse/simple.h>
#endif

namespace remotewm::rdp {

#ifdef REMOTEWM_RDP_HAVE_PULSE
namespace {
class PulseBackend final : public IAudioBackend {
public:
    PulseBackend(std::string app, std::string stream) : app_(std::move(app)), stream_(std::move(stream)) {}
    ~PulseBackend() override { close(); }

    Status open(const AudioFormat& f) override {
        close();
        if (!f.valid() || f.channels > PA_CHANNELS_MAX)
            return fail(ErrorCode::InvalidArgument, "unsupported PCM format");
        pa_sample_spec ss{};
        ss.format = PA_SAMPLE_S16LE;
        ss.rate = f.sampleRate;
        ss.channels = static_cast<std::uint8_t>(f.channels);
        pa_buffer_attr attr{};
        const auto bytesPerSec = static_cast<std::uint32_t>(f.sampleRate * f.bytesPerFrame());
        attr.maxlength = static_cast<std::uint32_t>(-1);
        attr.tlength = bytesPerSec / 10;  // ~100 ms target latency
        attr.prebuf = static_cast<std::uint32_t>(-1);
        attr.minreq = static_cast<std::uint32_t>(-1);
        attr.fragsize = static_cast<std::uint32_t>(-1);
        int err = 0;
        pa_ = pa_simple_new(nullptr, app_.c_str(), PA_STREAM_PLAYBACK, nullptr, stream_.c_str(), &ss, nullptr, &attr,
                            &err);
        if (!pa_)
            return fail(ErrorCode::Unavailable, std::string("audio server unreachable: ") + pa_strerror(err));
        return {};
    }
    Status write(std::span<const std::uint8_t> pcm) override {
        if (!pa_)
            return fail(ErrorCode::Unavailable, "audio stream not open");
        int err = 0;
        if (pa_simple_write(pa_, pcm.data(), pcm.size(), &err) < 0)
            return fail(ErrorCode::IoError, std::string("audio write failed: ") + pa_strerror(err));
        return {};
    }
    void close() override {
        if (pa_) {
            pa_simple_free(pa_);  // no drain: closing must not block (mute / shutdown)
            pa_ = nullptr;
        }
    }

private:
    std::string app_, stream_;
    pa_simple* pa_ = nullptr;
};
}  // namespace

bool pulseBackendBuilt() noexcept {
    return true;
}
AudioBackendFactory makePulseBackendFactory(std::string applicationName, std::string streamName) {
    return [app = std::move(applicationName), stream = std::move(streamName)]() -> std::unique_ptr<IAudioBackend> {
        return std::make_unique<PulseBackend>(app, stream);
    };
}
#elif defined(_WIN32)
bool pulseBackendBuilt() noexcept {
    return true;  // WASAPI (audio_wasapi.cpp)
}
AudioBackendFactory makePulseBackendFactory(std::string, std::string) {
    return makeWasapiBackendFactory();
}
#else
bool pulseBackendBuilt() noexcept {
    return false;
}
AudioBackendFactory makePulseBackendFactory(std::string, std::string) {
    return nullptr;
}
#endif

}  // namespace remotewm::rdp
