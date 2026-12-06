#include "remotewm/audio/policy.h"

#include <algorithm>
#include <cmath>

namespace remotewm::audio {

const char* toString(AudioMode m) noexcept {
    switch (m) {
        case AudioMode::FollowFocus:
            return "follow_focus";
        case AudioMode::Mix:
            return "mix";
        case AudioMode::MuteAll:
            return "mute_all";
    }
    return "unknown";
}
const char* toString(AudioSupport s) noexcept {
    switch (s) {
        case AudioSupport::Unsupported:
            return "unsupported";
        case AudioSupport::ProtocolAudio:
            return "protocol";
        case AudioSupport::CompanionAudio:
            return "companion";
    }
    return "unknown";
}
const char* toString(AudioAction a) noexcept {
    switch (a) {
        case AudioAction::Play:
            return "play";
        case AudioAction::Mute:
            return "mute";
        case AudioAction::Unavailable:
            return "unavailable";
    }
    return "unknown";
}
const char* toString(AudioReason r) noexcept {
    switch (r) {
        case AudioReason::Focused:
            return "focused";
        case AudioReason::Pinned:
            return "pinned";
        case AudioReason::Mixed:
            return "mixed";
        case AudioReason::Ducked:
            return "ducked";
        case AudioReason::Background:
            return "background";
        case AudioReason::UserMuted:
            return "user_muted";
        case AudioReason::MuteAll:
            return "mute_all";
        case AudioReason::ControllerLocked:
            return "controller_locked";
        case AudioReason::Unsupported:
            return "unsupported";
    }
    return "unknown";
}

SessionAudioCapability SessionAudioCapability::vnc() {
    return {AudioSupport::Unsupported, false, "Audio unavailable in this connection mode."};
}
SessionAudioCapability SessionAudioCapability::rdp(bool mic) {
    return {AudioSupport::ProtocolAudio, mic, {}};
}

AudioPolicyCoordinator::AudioPolicyCoordinator(AudioPolicyConfig config) : config_(config) {}

AudioPolicyCoordinator::Session* AudioPolicyCoordinator::find(SessionId id) {
    for (auto& s : sessions_)
        if (s.id == id)
            return &s;
    return nullptr;
}

AudioDirective AudioPolicyCoordinator::compute(const Session& s) const {
    AudioDirective d;
    d.session = s.id;
    d.support = s.cap.playback;
    d.pinned = s.pinned;
    const bool lockMute = locked_ && config_.muteOnControllerLock;
    d.microphoneEnabled = s.mic && s.cap.microphone && !locked_;
    auto mute = [&d](AudioReason r) {
        d.action = AudioAction::Mute;
        d.volume = 0.0f;
        d.reason = r;
    };
    auto play = [&d, &s](AudioReason r, float scale = 1.0f) {
        d.action = AudioAction::Play;
        d.volume = std::clamp(s.gain * scale, 0.0f, 1.0f);
        d.reason = r;
    };
    if (s.cap.playback == AudioSupport::Unsupported) {
        d.action = AudioAction::Unavailable;
        d.volume = 0.0f;
        d.reason = AudioReason::Unsupported;
        d.detail = s.cap.unsupportedReason.empty() ? "Audio unsupported" : s.cap.unsupportedReason;
        d.microphoneEnabled = d.microphoneEnabled && s.cap.microphone;
        return d;
    }
    if (lockMute) {
        mute(AudioReason::ControllerLocked);
        return d;
    }
    if (config_.mode == AudioMode::MuteAll) {
        mute(AudioReason::MuteAll);
        return d;
    }
    if (s.muted) {
        mute(AudioReason::UserMuted);
        return d;
    }
    const bool focused = focus_ && *focus_ == s.id;
    if (config_.mode == AudioMode::Mix) {
        if (s.mixed) {
            play(AudioReason::Mixed);
            return d;
        }
        if (s.pinned) {
            play(AudioReason::Pinned);
            return d;
        }
    } else {
        if (focused) {
            play(AudioReason::Focused);
            return d;
        }
        if (s.pinned) {
            play(AudioReason::Pinned);
            return d;
        }
    }
    if (config_.duckBackgroundVolume && *config_.duckBackgroundVolume > 0.0f) {
        play(AudioReason::Ducked, std::clamp(*config_.duckBackgroundVolume, 0.0f, 1.0f));
        return d;
    }
    mute(AudioReason::Background);  // AUD-002
    return d;
}

std::vector<AudioDirective> AudioPolicyCoordinator::directives() const {
    std::vector<AudioDirective> v;
    v.reserve(sessions_.size());
    for (const auto& s : sessions_)
        v.push_back(compute(s));
    return v;
}

std::optional<AudioDirective> AudioPolicyCoordinator::directive(SessionId id) const {
    for (const auto& s : sessions_)
        if (s.id == id)
            return compute(s);
    return std::nullopt;
}

std::vector<AudioDirective> AudioPolicyCoordinator::commit() {
    auto now = directives();
    std::vector<AudioDirective> changed;
    for (const auto& d : now) {
        auto it =
            std::find_if(last_.begin(), last_.end(), [&d](const AudioDirective& o) { return o.session == d.session; });
        if (it == last_.end() || !(*it == d))
            changed.push_back(d);
    }
    last_ = std::move(now);
    return changed;
}

std::vector<AudioDirective> AudioPolicyCoordinator::addSession(SessionId id, SessionAudioCapability cap) {
    if (Session* s = find(id))
        s->cap = std::move(cap);
    else
        sessions_.push_back(Session{id, std::move(cap)});
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::updateCapability(SessionId id, SessionAudioCapability cap) {
    if (Session* s = find(id)) {
        s->cap = std::move(cap);
        if (!s->cap.microphone)
            s->mic = false;  // capability loss revokes; never auto re-enabled
    }
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::removeSession(SessionId id) {
    std::erase_if(sessions_, [id](const Session& s) { return s.id == id; });
    if (focus_ && *focus_ == id)
        focus_.reset();
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::setFocus(std::optional<SessionId> id) {
    focus_ = id;
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::setMode(AudioMode m) {
    config_.mode = m;
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::setPinned(SessionId id, bool v) {
    if (Session* s = find(id))
        s->pinned = v;
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::setMixed(SessionId id, bool v) {
    if (Session* s = find(id))
        s->mixed = v;
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::setSessionMuted(SessionId id, bool v) {
    if (Session* s = find(id))
        s->muted = v;
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::setSessionGain(SessionId id, float g) {
    if (Session* s = find(id))
        s->gain = std::isfinite(g) ? std::clamp(g, 0.0f, 1.0f) : 0.0f;
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::setDuckBackground(std::optional<float> v) {
    config_.duckBackgroundVolume = v;
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::setControllerLocked(bool locked) {
    locked_ = locked;
    if (locked)
        for (auto& s : sessions_)
            s.mic = false;  // revoked; needs a fresh explicit action
    return commit();
}

Result<std::vector<AudioDirective>> AudioPolicyCoordinator::enableMicrophone(SessionId id, bool explicitUserAction,
                                                                             bool allowedByTrustPolicy) {
    Session* s = find(id);
    if (!s)
        return fail(ErrorCode::NotFound, "unknown session");
    if (!explicitUserAction)
        return fail(ErrorCode::PermissionDenied, "microphone requires explicit user activation");
    if (!allowedByTrustPolicy)
        return fail(ErrorCode::PermissionDenied, "microphone denied by trust-zone policy");
    if (locked_)
        return fail(ErrorCode::Locked, "controller is locked");
    if (!s->cap.microphone)
        return fail(ErrorCode::Unsupported, "microphone redirection unavailable for this session");
    s->mic = true;
    return commit();
}
std::vector<AudioDirective> AudioPolicyCoordinator::disableMicrophone(SessionId id) {
    if (Session* s = find(id))
        s->mic = false;
    return commit();
}
bool AudioPolicyCoordinator::anyMicrophoneActive() const noexcept {
    return std::any_of(sessions_.begin(), sessions_.end(),
                       [this](const Session& s) { return s.mic && s.cap.microphone && !locked_; });
}

}  // namespace remotewm::audio
