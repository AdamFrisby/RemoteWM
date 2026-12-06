// Audio policy coordinator (design §17, AUD-001..005, Epic 2.8). Pure state machine: given
// focus, pins, mix set, lock state and per-session capability it produces one directive per
// session. No device I/O happens here; the audio service applies directives off the UI thread.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"

namespace remotewm::audio {

enum class AudioMode : std::uint8_t {
    FollowFocus,  // default (AUD-001): focused session plays, pinned sessions also play
    Mix,          // sessions in the mix set play regardless of focus
    MuteAll,
};
const char* toString(AudioMode) noexcept;

// What the session's connection can actually do (§17.1 UI distinctions).
enum class AudioSupport : std::uint8_t {
    Unsupported,     // e.g. generic RFB/VNC without companion (AUD-004)
    ProtocolAudio,   // e.g. negotiated RDP audio redirection
    CompanionAudio,  // P1 companion stream
};
const char* toString(AudioSupport) noexcept;

struct SessionAudioCapability {
    AudioSupport playback = AudioSupport::Unsupported;
    bool microphone = false;            // redirection technically available
    std::string unsupportedReason;      // shown verbatim when playback is Unsupported
    static SessionAudioCapability vnc();          // "Audio unavailable in this connection mode."
    static SessionAudioCapability rdp(bool micCapable = false);
};

enum class AudioAction : std::uint8_t { Play, Mute, Unavailable };
const char* toString(AudioAction) noexcept;

enum class AudioReason : std::uint8_t {
    Focused, Pinned, Mixed, Ducked,                       // why it plays
    Background, UserMuted, MuteAll, ControllerLocked,     // why it is muted
    Unsupported,                                          // why it is unavailable
};
const char* toString(AudioReason) noexcept;

struct AudioDirective {
    SessionId session;
    AudioAction action = AudioAction::Mute;
    float volume = 0.0f;              // effective linear gain 0..1 (0 unless Play)
    AudioReason reason = AudioReason::Background;
    AudioSupport support = AudioSupport::Unsupported;   // for honest UI state
    bool pinned = false;
    bool microphoneEnabled = false;   // true only after explicit activation (§17.4)
    std::string detail;               // e.g. the unsupported reason
    bool operator==(const AudioDirective&) const = default;
};

struct AudioPolicyConfig {
    AudioMode mode = AudioMode::FollowFocus;
    bool muteOnControllerLock = true;            // AUD-003: MUST stay true in shipping policy
    std::optional<float> duckBackgroundVolume;   // optional "duck background" instead of mute
};

class AudioPolicyCoordinator {
public:
    explicit AudioPolicyCoordinator(AudioPolicyConfig config = {});

    // Every mutator returns the directives that changed (including newly added sessions).
    std::vector<AudioDirective> addSession(SessionId, SessionAudioCapability);
    std::vector<AudioDirective> updateCapability(SessionId, SessionAudioCapability);  // e.g. reconnect
    std::vector<AudioDirective> removeSession(SessionId);
    std::vector<AudioDirective> setFocus(std::optional<SessionId>);
    std::vector<AudioDirective> setMode(AudioMode);
    std::vector<AudioDirective> setPinned(SessionId, bool pinned);
    std::vector<AudioDirective> setMixed(SessionId, bool inMix);
    std::vector<AudioDirective> setSessionMuted(SessionId, bool muted);
    std::vector<AudioDirective> setSessionGain(SessionId, float gain);   // clamped to 0..1
    std::vector<AudioDirective> setDuckBackground(std::optional<float> volume);
    std::vector<AudioDirective> setControllerLocked(bool locked);

    // Microphone: off unless explicitly enabled per session; refused when unsupported,
    // when denied by trust policy (allowedByTrustPolicy=false) or while locked. Lock and
    // capability loss revoke it; it is never re-enabled automatically.
    Result<std::vector<AudioDirective>> enableMicrophone(SessionId, bool explicitUserAction,
                                                         bool allowedByTrustPolicy = true);
    std::vector<AudioDirective> disableMicrophone(SessionId);
    bool anyMicrophoneActive() const noexcept;   // drives the persistent indicator

    AudioMode mode() const noexcept { return config_.mode; }
    bool locked() const noexcept { return locked_; }
    std::optional<SessionId> focus() const noexcept { return focus_; }
    std::vector<AudioDirective> directives() const;                  // registration order
    std::optional<AudioDirective> directive(SessionId) const;

private:
    struct Session {
        SessionId id;
        SessionAudioCapability cap;
        bool pinned = false, mixed = false, muted = false, mic = false;
        float gain = 1.0f;
    };
    Session* find(SessionId);
    AudioDirective compute(const Session&) const;
    std::vector<AudioDirective> commit();

    AudioPolicyConfig config_;
    std::vector<Session> sessions_;
    std::optional<SessionId> focus_;
    bool locked_ = false;
    std::vector<AudioDirective> last_;
};

}  // namespace remotewm::audio
