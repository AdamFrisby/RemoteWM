#include "core.h"
#include "remotewm/frame/frame_ring.h"
#include "remotewm/rdp/audio.h"
#include "remotewm/seamless/agent_client.h"

namespace remotewm::core {
namespace {
using Packet = seamless::DesktopPacket;
bool acceptsRemote(const v1::ClipboardPolicy& policy) {
    return policy.direction() == v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL ||
           policy.direction() == v1::CLIPBOARD_DIRECTION_FROM_REMOTE;
}
bool allows(const v1::ClipboardPolicy& policy, int format) {
    return (format == Packet::Text && policy.allow_text()) || (format == Packet::Html && policy.allow_html()) ||
           (format == Packet::Png && policy.allow_images());
}
}  // namespace

bool Core::webLinksAllowed(const SessionRt& s) const {
    const auto zone = zoneOf(s.endpointKey);
    return s.webLinks && zone != clipboard::TrustZone::Production && zone != clipboard::TrustZone::Untrusted &&
           (s.remoteConsole.empty() || s.remoteConsole == "user");
}

void Core::openWebLink(const v1::OpenWebLinkRequest& request) {
    if (shieldActive())
        return;
    auto* s = sessionByKey(request.session_id());
    if (!s || !s->agent || !s->desktopChannel || !webLinksAllowed(*s) || !(s->desktopAllowed & Packet::webLinks) ||
        !windowGate(*s) || !validWebLink(request.url()) ||
        !s->agent->sendDesktop({Packet::OpenWebLink, 0, {}, request.url()}))
        notify("warning", "Web link not sent. Check the connection and the Host sharing menu.", {});
}

bool Core::microphoneAllowed(const SessionRt& s) const {
    const auto zone = zoneOf(s.endpointKey);
    return s.microphoneSink && zone != clipboard::TrustZone::Production && zone != clipboard::TrustZone::Untrusted &&
           (s.remoteConsole.empty() || s.remoteConsole == "user");
}

void Core::routeMicrophone(const v1::MicrophoneSamples& samples) {
    auto* s = sessionByKey(samples.session_id());
    if (!s || !s->agent || !s->desktopChannel || !microphoneAllowed(*s) || !(s->desktopAllowed & Packet::microphone) ||
        !windowGate(*s) || samples.pcm().size() > 1920)
        return;
    const auto now = frame::monotonicNowNs();
    if (samples.sampled_at_ns() > now || now - samples.sampled_at_ns() > 150000000)
        return;
    if (!s->agent->sendDesktop({Packet::Microphone, 0, {}, samples.pcm()}))
        count("host_microphone_dropped");
}

void Core::syncDesktopChannel(SessionRt& s) {
    if (!s.agent || !s.desktopChannel || shieldActive() || !session::isConnected(s.sm.state())) {
        if (s.agent && s.desktopSubscription > 0)
            s.agent->sendDesktop({Packet::Subscribe, 0, {}, {}});
        s.desktopAudio.reset();
        s.desktopSubscription = -1;
        s.desktopAllowed = 0;
        s.desktopReads.clear();
        s.pasteToken.clear();
        return;
    }
    const auto& policy = s.profile.clipboard_policy();
    std::uint8_t flags = policy.direction() == v1::CLIPBOARD_DIRECTION_DISABLED ? 0 : Packet::clipboard;
    // Query the sink grant only. Capture lives in the visible shell and never starts from an offer.
    if (webLinksAllowed(s))
        flags |= Packet::webLinks;
    if (microphoneAllowed(s))
        flags |= Packet::microphone;
    if (rdp::pulseBackendBuilt() && s.audio.action() == "play")
        flags |= Packet::sound;
    if (s.desktopSubscription != flags && s.agent->sendDesktop({Packet::Subscribe, flags, {}, {}})) {
        s.desktopSubscription = flags;
        s.desktopAllowed &= flags;
    }
    if (!(flags & Packet::sound))
        s.desktopAudio.reset();
    if (s.desktopAudio)
        s.desktopAudio->setVolume(s.audio.volume());
}

void Core::onDesktopPacket(SessionRt& s, const Packet& packet) {
    if (!s.desktopChannel || !s.agent || shieldActive() || s.desktopSubscription < 0)
        return;
    if (packet.kind == Packet::Permissions) {
        s.desktopAllowed = static_cast<std::uint8_t>(packet.flags & s.desktopSubscription);
        if (!(s.desktopAllowed & Packet::clipboard))
            s.desktopReads.clear();
        if (!(s.desktopAllowed & Packet::sound))
            s.desktopAudio.reset();
        publishSession(s);
        return;
    }
    if (packet.kind == Packet::WebLinkResult) {
        if (s.webLinks && !packet.flags)
            notify("warning", "The Host could not open the link. Check sharing and the default browser.",
                   s.endpointKey);
        return;
    }
    if (packet.kind == Packet::PlaybackSelected) {
        if (!s.processPlayback || packet.data != std::to_string(s.playbackWindow))
            return;
        s.playbackPending = false;
        s.playbackFailed = !packet.flags;
        if (s.playbackFailed) {
            s.desktopAudio.reset();
            notify("warning", "The selected sound source is unavailable. Choose another app.", s.endpointKey);
        }
        publishSession(s);
        return;
    }
    if (packet.kind == Packet::Playback) {
        if (s.playbackPending || s.playbackFailed || (s.processPlaybackOnly && !s.playbackWindow))
            return;
        if (!(s.desktopAllowed & Packet::sound) || s.audio.action() != "play")
            return;
        if (!s.desktopAudio) {
            s.desktopAudio = std::make_shared<rdp::AudioPlayer>(
                rdp::makePulseBackendFactory("RemoteWM", "Host desktop"), nullptr, rdp::AudioPlayer::Config{120, 2000});
            s.desktopAudio->audioNegotiated();
            s.desktopAudio->setVolume(s.audio.volume());
            s.desktopAudio->setMuted(false);
            s.desktopAudio->audioOpen({48000, 2, 16});
        }
        s.desktopAudio->audioPlay({reinterpret_cast<const std::uint8_t*>(packet.data.data()), packet.data.size()});
        return;
    }
    if (!(s.desktopAllowed & Packet::clipboard))
        return;
    if (packet.kind == Packet::Written) {
        if (const auto it = deliveries_.find(packet.token);
            it != deliveries_.end() && it->second.targetSession == s.key) {
            deliveries_.erase(it);
            // Auto-paste only a user-initiated, immediate local copy. Never replay a shortcut
            // after a focus change, another keystroke, a disconnection or a confirmation prompt.
            const auto target = s.windows.find(s.pasteWindow);
            const bool paste = s.pasteToken == packet.token && uptime_.elapsed() <= s.pasteDeadline &&
                               focused_ == s.key && inputEligible(s) && target != s.windows.end() &&
                               (target->second.state_flags() & v1::WINDOW_STATE_FLAG_FOCUSED);
            s.pasteToken.clear();
            if (paste) {
                const auto down = s.agent->sendKey(s.pasteWindow, {'v', true, seamless::kModControl, 55});
                const auto up = s.agent->sendKey(s.pasteWindow, {'v', false, 0, 55});
                if (down && up)
                    return;
            }
            notify("info", "Copied to the Host clipboard. Paste in the destination application.", s.endpointKey);
        }
        return;
    }
    if (packet.kind == Packet::Refused && deliveries_.contains(packet.token) &&
        deliveries_.at(packet.token).targetSession == s.key) {
        deliveries_.erase(packet.token);
        notify("warning", "The Host could not update its clipboard. Check sharing and try again.", s.endpointKey);
        return;
    }
    auto policy = s.profile.clipboard_policy();
    applyZoneClipboardPolicy(s, &policy);
    if (!acceptsRemote(policy) || !allows(policy, packet.flags))
        return;
    if (packet.kind == Packet::Offer) {
        v1::ClipboardOffer offer;
        offer.set_offer_id(packet.token);
        offer.add_formats()->set_format(static_cast<v1::ClipboardFormat>(packet.flags));
        onWorkerClipboardOffer(s, offer);
    } else if (packet.kind == Packet::Data || packet.kind == Packet::Refused) {
        if (!s.desktopReads.erase({packet.token, packet.flags}))
            return;
        v1::ClipboardData data;
        data.set_offer_id(packet.token);
        data.set_format(static_cast<v1::ClipboardFormat>(packet.flags));
        if (packet.kind == Packet::Data)
            data.set_data(packet.data);
        else
            data.mutable_error()->set_code(v1::ERROR_CODE_UNAVAILABLE);
        onWorkerClipboardData(s, data);
    }
}

// The same broker and pending-delivery map authorize both worker and Host traffic.
bool Core::sendClipboard(SessionRt& s, v1::CoreToWorker& msg, bool sensitive) {
    if (!s.desktopChannel)
        return sendToWorker(s, msg, sensitive);
    if (!s.agent || shieldActive() || !(s.desktopAllowed & Packet::clipboard))
        return false;
    auto policy = s.profile.clipboard_policy();
    applyZoneClipboardPolicy(s, &policy);
    if (msg.has_clipboard_request()) {
        const auto& req = msg.clipboard_request();
        const auto fmt = static_cast<std::uint8_t>(req.format());
        if (!acceptsRemote(policy) || !allows(policy, fmt) || s.desktopReads.size() >= 32 ||
            !s.agent->sendDesktop({Packet::Read, fmt, req.offer_id(), {}}))
            return false;
        s.desktopReads.emplace(req.offer_id(), fmt);
        return true;
    }
    if (policy.direction() != v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL &&
        policy.direction() != v1::CLIPBOARD_DIRECTION_TO_REMOTE)
        return false;
    if (msg.has_offer_clipboard()) {
        const auto& offer = msg.offer_clipboard();
        for (const auto& f : offer.formats()) {
            if (!allows(policy, f.format()))
                continue;
            v1::ClipboardRequest request;
            request.set_offer_id(offer.offer_id());
            request.set_format(f.format());
            request.set_max_bytes(Packet::maxData);
            onWorkerClipboardRequest(s, request);
            return true;
        }
        return false;
    }
    if (!msg.has_clipboard_data())
        return false;
    const auto& d = msg.clipboard_data();
    if (!allows(policy, d.format()) || d.has_error() ||
        !s.agent->sendDesktop({Packet::Write, static_cast<std::uint8_t>(d.format()), d.offer_id(), d.data()})) {
        notify("warning", "Could not send this clipboard item. Host items must fit in 1 MiB.", s.endpointKey);
        return false;
    }
    return true;
}
}  // namespace remotewm::core
