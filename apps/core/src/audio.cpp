// Audio policy (design §17, AUD-001..004): libs/audio's AudioPolicyCoordinator decides, core
// turns each directive into a SetAudioPolicy for the session's worker and publishes the
// honest per-session state (play / mute / unavailable + why).
#include "remotewm/rdp/audio.h"

#include <charconv>

#include "core.h"
#include "remotewm/base/log.h"
#include "remotewm/seamless/agent_client.h"

namespace remotewm::core {

namespace {
const char* kLog = "core.audio";
}

audio::SessionAudioCapability Core::audioCapability(const SessionRt& s) const {
    if (s.desktopChannel && rdp::pulseBackendBuilt())
        return audio::SessionAudioCapability::rdp(false);
    if (s.haveCaps && s.caps.audio().playback())
        return audio::SessionAudioCapability::rdp(s.caps.audio().capture());
    const v1::Protocol proto =
        s.haveCaps && s.caps.protocol() != v1::PROTOCOL_UNSPECIFIED ? s.caps.protocol() : s.profile.protocol();
    if (proto == v1::PROTOCOL_VNC || proto == v1::PROTOCOL_COMPANION_RFB)
        return audio::SessionAudioCapability::vnc();
    audio::SessionAudioCapability cap;  // Unsupported
    cap.unsupportedReason = "Audio was not negotiated for this session.";
    return cap;
}

void Core::audioSessionUp(SessionRt& s) {
    if (s.audioRegistered) {
        (void)audio_.updateCapability(s.id, audioCapability(s));
    } else {
        (void)audio_.addSession(s.id, audioCapability(s));
        s.audioRegistered = true;
        // A tile of the active workspace may pin this endpoint's audio.
        if (auto wit = workspaces_.find(activeWorkspace_); wit != workspaces_.end())
            for (const auto& t : wit->second.tiles())
                if (t.endpoint_id() == s.endpointKey && t.audio_pinned())
                    (void)audio_.setPinned(s.id, true);
    }
    if (focused_ == s.key && !shieldActive())
        (void)audio_.setFocus(s.id);
    syncAudio();
}

void Core::audioSessionDown(SessionRt& s) {
    if (!s.audioRegistered)
        return;
    (void)audio_.removeSession(s.id);  // pins do not survive the transport (capability must be re-proved)
    s.audioRegistered = false;
    audioMix_.erase(s.key);
    s.audio.Clear();
    s.audioSent.clear();
    syncAudio();
}

// Sends every directive that differs from what its worker last received.
void Core::syncAudio() {
    for (const auto& d : audio_.directives()) {
        SessionRt* s = sessionByKey(d.session.value.toBytes());
        if (!s)
            continue;
        v1::AudioPolicy p;
        switch (d.action) {
            case audio::AudioAction::Play:
                p.set_mode(d.reason == audio::AudioReason::Pinned ? v1::AUDIO_MODE_PINNED
                                                                  : v1::AUDIO_MODE_FOLLOW_FOCUS);
                p.set_playback_enabled(true);
                p.set_volume(d.volume * static_cast<float>(s->playbackPercent) / 100.0f);
                break;
            case audio::AudioAction::Mute:
                p.set_mode(v1::AUDIO_MODE_MUTED);
                break;
            case audio::AudioAction::Unavailable:
                p.set_mode(v1::AUDIO_MODE_DISABLED);
                break;
        }
        p.set_capture_enabled(d.microphoneEnabled);
        v1::SessionAudioState st;
        st.set_action(d.action == audio::AudioAction::Play   ? "play"
                      : d.action == audio::AudioAction::Mute ? "mute"
                                                             : "unavailable");
        st.set_reason(audio::toString(d.reason));
        st.set_support(audio::toString(d.support));
        st.set_pinned(d.pinned);
        st.set_volume(p.volume());
        st.set_playback_percent(s->playbackPercent);
        st.set_in_audio_mix(audioMix_.contains(s->key));
        st.set_detail(d.detail);
        const bool stateChanged = st.SerializeAsString() != s->audio.SerializeAsString();
        s->audio = st;
        // The marker byte keeps "sent an all-defaults policy" distinct from "nothing sent yet".
        const std::string wire = "p" + p.SerializeAsString();
        if (wire != s->audioSent && session::isConnected(s->sm.state())) {
            v1::CoreToWorker m;
            *m.mutable_set_audio_policy()->mutable_policy() = p;
            if (s->desktopChannel) {
                syncDesktopChannel(*s);
                s->audioSent = wire;
            } else if (sendToWorker(*s, m)) {
                s->audioSent = wire;
                count("audio_directives_sent");
            }
        }
        if (stateChanged)
            publishSession(*s);
    }
}

void Core::registerAudioCommands() {
    using domain::CommandCategory;
    auto target = [this](const Args& a) -> Result<SessionRt*> {
        auto it = a.find("endpoint");
        SessionRt* s = nullptr;
        if (it == a.end() || it->second.empty()) {
            s = sessionByKey(focused_);
            if (!s)
                return fail(ErrorCode::Unavailable, "no focused session (name one with endpoint=...)");
        } else {
            const auto* e = resolveEndpoint(it->second);
            if (!e)
                return fail(ErrorCode::NotFound, "endpoint not found (or ambiguous)");
            s = sessionForEndpoint(e->id());
        }
        if (!s || !s->audioRegistered)
            return fail(ErrorCode::Unavailable, "that endpoint has no connected session");
        // Capability-aware and honest (AUD-004): never pretend a VNC session can play audio.
        const auto d = audio_.directive(s->id);
        if (d && d->support == audio::AudioSupport::Unsupported)
            return fail(ErrorCode::Unsupported,
                        d->detail.empty() ? "Audio unavailable in this connection mode." : d->detail);
        return s;
    };
    auto report = [this](ResultMap* r) {
        (*r)["mode"] = audio::toString(audio_.mode());
        int playing = 0, pinned = 0, unavailable = 0;
        for (const auto& d : audio_.directives()) {
            playing += d.action == audio::AudioAction::Play;
            pinned += d.pinned;
            unavailable += d.action == audio::AudioAction::Unavailable;
        }
        (*r)["playing"] = std::to_string(playing);
        (*r)["pinned_sessions"] = std::to_string(pinned);
        (*r)["unavailable"] = std::to_string(unavailable);
    };
    handlers_["audio.follow_focus"] = [this, report](const Args&, ResultMap* r) -> Status {
        for (const auto& d : audio_.directives()) {
            if (d.pinned)
                (void)audio_.setPinned(d.session, false);
            (void)audio_.setMixed(d.session, false);
        }
        audioMix_.clear();
        (void)audio_.setMode(audio::AudioMode::FollowFocus);
        syncAudio();
        report(r);
        return {};
    };
    handlers_["audio.mute_all"] = [this, report](const Args& a, ResultMap* r) -> Status {
        auto it = a.find("state");
        const std::string state = it == a.end() ? "toggle" : it->second;
        const bool muted = audio_.mode() == audio::AudioMode::MuteAll;
        const bool want = state == "on" ? true : state == "off" ? false : !muted;
        if (want && !muted) {
            audioModeBeforeMute_ = audio_.mode();
            (void)audio_.setMode(audio::AudioMode::MuteAll);
        } else if (!want && muted) {
            (void)audio_.setMode(audioModeBeforeMute_);
        }
        syncAudio();
        (*r)["muted"] = want ? "true" : "false";
        report(r);
        return {};
    };
    handlers_["audio.pin.toggle"] = [this, target, report](const Args& a, ResultMap* r) -> Status {
        auto s = target(a);
        if (!s)
            return std::unexpected(s.error());
        const auto d = audio_.directive((*s)->id);
        const bool pin = !(d && d->pinned);
        (void)audio_.setPinned((*s)->id, pin);
        syncAudio();
        (*r)["pinned"] = pin ? "true" : "false";
        (*r)["session"] = (*s)->id.toString();
        report(r);
        log::info(kLog, "audio.pin", {{"session", (*s)->id.toString()}, {"pinned", pin}});
        return {};
    };
    registerCommand("audio.source", "Listen to one application or the desktop", CommandCategory::Audio,
                    {"endpoint", "window"}, [this, target](const Args& args, ResultMap*) -> Status {
                        auto session = target(args);
                        if (!session)
                            return std::unexpected(session.error());
                        auto& s = **session;
                        if (auto gate = windowGate(s); !gate)
                            return gate;
                        using P = seamless::DesktopPacket;
                        if (!s.agent || !s.processPlayback || !(s.desktopAllowed & P::sound))
                            return fail(ErrorCode::Unavailable,
                                        "Enable Host sound and pin this machine or give it focus first.");
                        auto it = args.find("window");
                        if (it == args.end())
                            return fail(ErrorCode::InvalidArgument, "select a window or use 0 for desktop audio");
                        std::uint64_t id{};
                        const auto& value = it->second;
                        const auto end = value.data() + value.size();
                        const auto parsed = std::from_chars(value.data(), end, id);
                        if (parsed.ec != std::errc{} || parsed.ptr != end || (id && !s.windows.contains(id)))
                            return fail(ErrorCode::InvalidArgument, "select a current window on this machine");
                        if (!s.agent->sendDesktop({P::SelectPlayback, 0, {}, std::to_string(id)}))
                            return fail(ErrorCode::Unavailable, "could not select playback source");
                        s.desktopAudio.reset();
                        s.playbackWindow = id;
                        s.playbackPending = true;
                        publishSession(s);
                        return {};
                    });
    registerCommand("audio.volume", "Controller playback volume", CommandCategory::Audio, {"endpoint", "percent"},
                    [this, target](const Args& a, ResultMap* r) -> Status {
                        auto s = target(a);
                        if (!s)
                            return std::unexpected(s.error());
                        const auto it = a.find("percent");
                        if (it == a.end())
                            return fail(ErrorCode::InvalidArgument, "supply percent=0..100");
                        const auto& value = it->second;
                        int percent = 0;
                        const auto end = value.data() + value.size();
                        const auto parsed = std::from_chars(value.data(), end, percent);
                        if (parsed.ec != std::errc{} || parsed.ptr != end || percent < 0 || percent > 100)
                            return fail(ErrorCode::InvalidArgument, "volume must be an integer from 0 to 100");
                        (*s)->playbackPercent = percent;
                        syncAudio();
                        (*r)["percent"] = std::to_string(percent);
                        return {};
                    });
    registerCommand("audio.mix.toggle", "Toggle endpoint in the audio mix", CommandCategory::Audio, {"endpoint"},
                    [this, target, report](const Args& a, ResultMap* r) -> Status {
                        auto s = target(a);
                        if (!s)
                            return std::unexpected(s.error());
                        const bool wasMixed = audioMix_.count((*s)->key) > 0;
                        if (wasMixed)
                            audioMix_.erase((*s)->key);
                        else
                            audioMix_.insert((*s)->key);
                        (void)audio_.setMode(audio::AudioMode::Mix);
                        (void)audio_.setMixed((*s)->id, !wasMixed);
                        if (audioMix_.empty())
                            (void)audio_.setMode(audio::AudioMode::FollowFocus);  // empty mix: back to the default
                        syncAudio();
                        (*r)["mixed"] = wasMixed ? "false" : "true";
                        report(r);
                        return {};
                    });
    registerCommand("audio.status", "Audio policy status", CommandCategory::Audio, {},
                    [report](const Args&, ResultMap* r) -> Status {
                        report(r);
                        return {};
                    });
}

}  // namespace remotewm::core
