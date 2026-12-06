// Audio playback path of the RDP worker (design §17.2, §25.8). Qt-free, FreeRDP-free.
//
//   FreeRDP rdpsnd  --PCM S16LE-->  IAudioSink (AudioPlayer: bounded queue, never blocks)
//                                        |  dedicated audio thread
//                                        v
//                                   IAudioBackend (PulseAudio / PipeWire-pulse; fake in tests)
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

#include "remotewm/base/result.h"
#include "remotewm/rdp/types.h"

namespace remotewm::rdp {

// Receives decoded PCM from the engine. Called on a FreeRDP thread (the engine thread or
// FreeRDP's rdpsnd thread), never concurrently. Implementations MUST NOT block.
class IAudioSink {
public:
    virtual ~IAudioSink() = default;
    // The server announced its formats: the rdpsnd channel is really negotiated.
    virtual void audioNegotiated() = 0;
    // The remote started a stream in `format` (16-bit signed LE PCM, interleaved).
    virtual void audioOpen(const AudioFormat& format) = 0;
    // Returns the current queue depth in milliseconds (reported to the server as latency).
    virtual std::uint32_t audioPlay(std::span<const std::uint8_t> pcm) = 0;
    virtual void audioClose() = 0;
};

// A local audio output. Used only from the AudioPlayer's thread; write() may block.
class IAudioBackend {
public:
    virtual ~IAudioBackend() = default;
    virtual Status open(const AudioFormat& format) = 0;  // Unavailable => no audio server reachable
    virtual Status write(std::span<const std::uint8_t> pcm) = 0;
    virtual void close() = 0;
};
using AudioBackendFactory = std::function<std::unique_ptr<IAudioBackend>()>;

enum class AudioOutputState {
    Idle,           // nothing is being played by the remote
    Playing,        // PCM is being written to the audio server
    Muted,          // remote is playing; discarded by policy
    NoAudioServer,  // remote is playing; no local audio server reachable (non-fatal)
    NotBuilt,       // no backend compiled in / configured
};
const char* toString(AudioOutputState) noexcept;

struct AudioStatus {
    AudioOutputState state = AudioOutputState::Idle;
    bool negotiated = false;    // the server announced formats
    bool remoteActive = false;  // between audioOpen and audioClose
    AudioFormat format;         // last opened format
    bool muted = true;
    float volume = 1.0f;
    std::string detail;  // why the backend is unavailable (non-secret)
    std::uint64_t framesPlayed = 0, framesDropped = 0;
    // Equality ignores the counters (used to decide whether to notify).
    bool sameAs(const AudioStatus& o) const {
        return state == o.state && negotiated == o.negotiated && remoteActive == o.remoteActive && format == o.format &&
               muted == o.muted && volume == o.volume && detail == o.detail;
    }
};

// Bounded-queue player with per-session gain and mute. Thread-safe.
class AudioPlayer : public IAudioSink {
public:
    struct Config {
        std::uint32_t maxQueueMs = 400;    // overflow => oldest audio dropped
        std::uint32_t retryOpenMs = 2000;  // how often a missing audio server is retried while audio flows
    };
    // factory == nullptr => AudioOutputState::NotBuilt whenever the remote plays.
    // onStatus is invoked on the audio thread (or the caller's thread for setMuted/setVolume
    // changes) whenever the status changes materially; it must not call back into the player.
    AudioPlayer(AudioBackendFactory factory, std::function<void(const AudioStatus&)> onStatus);
    AudioPlayer(AudioBackendFactory factory, std::function<void(const AudioStatus&)> onStatus, Config config);
    ~AudioPlayer() override;
    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    void setMuted(bool muted);     // starts muted
    void setVolume(float volume);  // clamped to 0..1
    AudioStatus status() const;
    void reset();  // connection ended: forget negotiation, close the backend

    void audioNegotiated() override;
    void audioOpen(const AudioFormat& format) override;
    std::uint32_t audioPlay(std::span<const std::uint8_t> pcm) override;
    void audioClose() override;

    struct State;

private:
    std::shared_ptr<State> s_;
};

// In-place gain on interleaved S16LE samples (saturating). gain is clamped to 0..1.
void applyGainS16(std::span<std::uint8_t> pcm, float gain) noexcept;

// PulseAudio / PipeWire-pulse backend (libpulse-simple). pulseBackendBuilt() is false when the
// library was not available at build time; makePulseBackendFactory() then returns nullptr.
// On Windows (ADR 0016) both name the WASAPI backend (makeWasapiBackendFactory), the platform's playback path.
bool pulseBackendBuilt() noexcept;
AudioBackendFactory makePulseBackendFactory(std::string applicationName, std::string streamName);
#ifdef _WIN32
AudioBackendFactory makeWasapiBackendFactory();
#endif

}  // namespace remotewm::rdp
