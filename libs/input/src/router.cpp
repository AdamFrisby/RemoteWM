#include "remotewm/input/router.h"

#include <iterator>
#include <utility>

namespace remotewm::input {

const char* toString(Ownership o) noexcept {
    switch (o) {
        case Ownership::LocalCommand:
            return "LocalCommand";
        case Ownership::RemoteFocused:
            return "RemoteFocused";
        case Ownership::RemoteExclusive:
            return "RemoteExclusive";
        case Ownership::NoTarget:
            return "NoTarget";
        case Ownership::Shielded:
            return "Shielded";
    }
    return "?";
}

const char* toString(KeyDisposition d) noexcept {
    switch (d) {
        case KeyDisposition::ConsumedLocally:
            return "ConsumedLocally";
        case KeyDisposition::Forwarded:
            return "Forwarded";
        case KeyDisposition::NotRouted:
            return "NotRouted";
    }
    return "?";
}

InputRouter::InputRouter(RouterConfig config)
    : config_(std::move(config)), leader_(config_.leader, config_.keymap), hover_(config_.hover) {}

std::optional<SessionId> InputRouter::activeTarget() const {
    if (target_ && eligible_.contains(*target_))
        return target_;
    return std::nullopt;
}

OwnershipState InputRouter::ownership() const {
    if (shielded_)
        return {Ownership::Shielded, std::nullopt};
    if (localUi_ || leader_.pending())
        return {Ownership::LocalCommand, std::nullopt};
    if (auto t = activeTarget())
        return {exclusive_ ? Ownership::RemoteExclusive : Ownership::RemoteFocused, t};
    return {Ownership::NoTarget, std::nullopt};
}

bool InputRouter::canSend() const {
    const auto o = ownership().state;
    return o == Ownership::RemoteFocused || o == Ownership::RemoteExclusive;
}

const ModifierProfile& InputRouter::profileFor(const SessionId& s) const {
    static const ModifierProfile identity;
    auto it = profiles_.find(s);
    return it == profiles_.end() ? identity : it->second;
}

void InputRouter::setModifierProfile(const SessionId& session, ModifierProfile profile) {
    profiles_[session] = profile;
}

void InputRouter::syncOwnership(Actions& out) {
    const auto now = ownership();
    if (now != reported_) {
        reported_ = now;
        out.push_back(OwnershipChanged{now});
    }
}

void InputRouter::releaseTarget(Actions& out, std::uint64_t nowNs) {
    if (!target_)
        return;
    if (!tracker_.anyDown(*target_))
        return;
    auto rel = tracker_.releaseAll(*target_, nowNs);
    for (const auto& up : rel.keyUps)
        out.push_back(SendKey{*target_, up, true});
    for (auto b : rel.buttonUps) {
        PointerEvent pe;
        pe.kind = PointerEvent::Kind::Button;
        pe.button = b;
        pe.pressed = false;
        pe.x = lastX_;
        pe.y = lastY_;
        pe.over = target_;
        pe.timeNs = nowNs;
        out.push_back(SendPointer{*target_, pe, true});
    }
    out.push_back(ReleaseAll{*target_, rel.generation});
}

void InputRouter::doExitExclusive(Actions& out) {
    if (!exclusive_ && !pointerMode_.captured())
        return;
    exclusive_ = false;
    pointerMode_.release();
    out.push_back(PointerCaptureChanged{false, PointerMode::Absolute, target_});
}

void InputRouter::switchTarget(Actions& out, std::optional<SessionId> target, std::uint64_t nowNs) {
    if (target == target_)
        return;
    // §12.5: 1 stop accepting (synchronous), 2+3 release keys/buttons on the old session, 4 clear tracking,
    // 5 set the new target, 6 confirmation, 7 forwarding resumes with *new* events only.
    releaseTarget(out, nowNs);
    doExitExclusive(out);
    hover_.cancel();
    const auto previous = target_;
    target_ = target;
    out.push_back(TargetChanged{previous, target_});
}

Actions InputRouter::requestTarget(std::optional<SessionId> target, std::uint64_t nowNs) {
    Actions out;
    switchTarget(out, target, nowNs);
    syncOwnership(out);
    return out;
}

Actions InputRouter::setSessionEligible(const SessionId& session, bool eligible, std::uint64_t nowNs) {
    Actions out;
    if (eligible) {
        eligible_.insert(session);
    } else {
        if (target_ == session) {
            releaseTarget(out, nowNs);  // still deliverable: session merely became ineligible
            doExitExclusive(out);
        }
        eligible_.erase(session);
    }
    syncOwnership(out);
    return out;
}

Actions InputRouter::sessionDisconnecting(const SessionId& session, std::uint64_t nowNs) {
    Actions out;
    if (tracker_.anyDown(session)) {
        auto rel = tracker_.releaseAll(session, nowNs);
        for (const auto& up : rel.keyUps)
            out.push_back(SendKey{session, up, true});
        for (auto b : rel.buttonUps) {
            PointerEvent pe;
            pe.kind = PointerEvent::Kind::Button;
            pe.button = b;
            pe.x = lastX_;
            pe.y = lastY_;
            pe.timeNs = nowNs;
            out.push_back(SendPointer{session, pe, true});
        }
        out.push_back(ReleaseAll{session, rel.generation});
    }
    auto rest = sessionLost(session);
    out.insert(out.end(), rest.begin(), rest.end());
    return out;
}

Actions InputRouter::sessionLost(const SessionId& session) {
    Actions out;
    tracker_.forget(session);
    eligible_.erase(session);
    profiles_.erase(session);
    if (target_ == session)
        switchTarget(out, std::nullopt, 0);
    syncOwnership(out);
    return out;
}

Actions InputRouter::setLocalUiActive(bool active, std::uint64_t nowNs) {
    Actions out;
    if (active && !localUi_)
        releaseTarget(out, nowNs);
    localUi_ = active;
    syncOwnership(out);
    return out;
}

Actions InputRouter::setShielded(bool shielded, std::uint64_t nowNs) {
    Actions out;
    if (shielded && !shielded_) {
        releaseTarget(out, nowNs);
        doExitExclusive(out);
        leader_.hardReset();
        hover_.cancel();
    }
    shielded_ = shielded;
    syncOwnership(out);
    return out;
}

Actions InputRouter::appDeactivated(std::uint64_t nowNs) {
    Actions out;
    releaseTarget(out, nowNs);
    doExitExclusive(out);
    leader_.hardReset();
    hover_.cancel();
    syncOwnership(out);
    return out;
}

Result<Actions> InputRouter::enterExclusive(bool relativePointer, bool targetSupportsRelative) {
    if (ownership().state != Ownership::RemoteFocused)
        return fail(ErrorCode::InvalidArgument, "exclusive input requires a focused, eligible remote target");
    if (auto st = pointerMode_.enterCapture(relativePointer, targetSupportsRelative); !st)
        return std::unexpected(st.error());
    exclusive_ = true;
    hover_.cancel();
    Actions out;
    out.push_back(PointerCaptureChanged{true, pointerMode_.mode(), target_});
    syncOwnership(out);
    return out;
}

Actions InputRouter::exitExclusive(std::uint64_t nowNs) {
    Actions out;
    if (exclusive_)
        releaseTarget(out, nowNs);  // §28.3 "escape capture": release then clear
    doExitExclusive(out);
    syncOwnership(out);
    return out;
}

Actions InputRouter::sendKeyStrokes(const std::vector<KeyStroke>& strokes, std::uint64_t nowNs) {
    Actions out;
    const auto t = activeTarget();
    if (!t || shielded_)
        return out;
    // Balance check: refuse sequences that would leave a key down.
    std::unordered_set<Usage> down;
    for (const auto& s : strokes) {
        if (s.pressed)
            down.insert(s.usage);
        else if (down.erase(s.usage) == 0)
            return out;
    }
    if (!down.empty())
        return out;
    releaseTarget(out, nowNs);  // start from a clean modifier state on the remote
    for (const auto& ev : strokesToKeyEvents(strokes, nowNs))
        out.push_back(SendKey{*t, ev, true});
    return out;
}

void InputRouter::pollHover(Actions& out, std::uint64_t nowNs) {
    if (shielded_ || localUi_ || leader_.pending() || exclusive_)
        return;
    if (auto s = hover_.poll(nowNs)) {
        if (eligible_.contains(*s) && !(target_ && tracker_.buttons(*target_)))
            switchTarget(out, s, nowNs);
    }
}

Actions InputRouter::tick(std::uint64_t nowNs) {
    Actions out;
    leader_.tick(nowNs);
    pollHover(out, nowNs);
    syncOwnership(out);
    return out;
}

KeyOutcome InputRouter::routeKey(const KeyEvent& ev) {
    KeyOutcome res;
    Actions& out = res.actions;
    const std::uint64_t now = ev.timeNs;
    if (shielded_)
        return res;  // no endpoint input, no commands

    const LeaderOutput lo = leader_.onKey(ev, now);
    res.leaderActivated = lo.activated;
    res.leaderCancelled = lo.cancelled;
    if (lo.activated)
        releaseTarget(out, now);  // also takes the chord's own modifiers off the remote
    if (lo.command) {
        if (lo.command->id == cmd::SecurityInputRelease) {
            if (exclusive_)
                releaseTarget(out, now);
            doExitExclusive(out);
        }
        out.push_back(InvokeCommand{*lo.command});
    }
    syncOwnership(out);
    if (lo.sendLeaderToRemote && canSend()) {
        const KeyChord chord = leader_.config().leader;
        std::vector<KeyStroke> strokes;
        static constexpr std::pair<std::uint32_t, Usage> mods[] = {{ModCtrl, key::LeftCtrl},
                                                                   {ModShift, key::LeftShift},
                                                                   {ModAlt, key::LeftAlt},
                                                                   {ModSuper, key::LeftGui},
                                                                   {ModAltGr, key::RightAlt}};
        for (auto [bit, u] : mods)
            if (chord.mods & bit)
                strokes.push_back({u, true});
        strokes.push_back({chord.key, true});
        strokes.push_back({chord.key, false});
        for (auto it = std::rbegin(mods); it != std::rend(mods); ++it)
            if (chord.mods & it->first)
                strokes.push_back({it->second, false});
        const auto& profile = profileFor(*target_);
        for (const auto& k : strokesToKeyEvents(strokes, now))
            out.push_back(SendKey{*target_, profile.translate(k), true});
        res.leaderSentToRemote = true;
    }
    if (lo.consumed) {
        res.disposition = KeyDisposition::ConsumedLocally;
        return res;
    }
    if (!canSend())
        return res;
    res.disposition = KeyDisposition::Forwarded;

    const SessionId& t = *target_;
    if (ev.usage == kNoUsage) {  // committed text: stateless tap, encoder emits down+up
        if (ev.pressed && ev.unicode != 0)
            out.push_back(SendKey{t, profileFor(t).translate(ev), false});
        return res;
    }
    if (ev.pressed && !ev.repeat) {
        const KeyEvent sent = profileFor(t).translate(ev);
        if (tracker_.keyDown(t, ev.usage, sent))
            out.push_back(SendKey{t, sent, false});
    } else if (ev.pressed) {
        // Auto-repeat only for keys whose press this target actually received.
        if (const KeyEvent* sent = tracker_.sentFor(t, ev.usage)) {
            KeyEvent rep = *sent;
            rep.repeat = true;
            rep.timeNs = now;
            out.push_back(SendKey{t, rep, false});
        }
    } else if (auto up = tracker_.keyUp(t, ev.usage, now)) {
        out.push_back(SendKey{t, *up, false});
    }  // else: key-up without key-down on this target -> dropped (Appendix B.2)
    return res;
}

Actions InputRouter::onPointer(const PointerEvent& ev) {
    Actions out;
    const std::uint64_t now = ev.timeNs;
    if (shielded_ || localUi_ || leader_.pending())
        return out;

    if (exclusive_) {
        if (auto t = activeTarget()) {
            if (ev.kind == PointerEvent::Kind::Button) {
                const bool ok = ev.pressed ? tracker_.buttonDown(*t, ev.button) : tracker_.buttonUp(*t, ev.button);
                if (!ok)
                    return out;
            }
            lastX_ = ev.x;
            lastY_ = ev.y;
            out.push_back(SendPointer{*t, ev, false});
        }
        return out;
    }

    auto t = activeTarget();
    const bool dragging = t && tracker_.buttons(*t) != 0;
    hover_.onPointer(ev.over, t, dragging || (ev.kind == PointerEvent::Kind::Button && ev.pressed), false, now);

    switch (ev.kind) {
        case PointerEvent::Kind::Button:
            if (!ev.pressed) {
                if (t && tracker_.buttonUp(*t, ev.button))
                    out.push_back(SendPointer{*t, ev, false});
                break;  // release without press on this target: dropped
            }
            if (!ev.over || !ev.insideContent)
                break;  // local chrome is never forwarded (§13.1)
            if (ev.over != t) {
                if (dragging || !eligible_.contains(*ev.over))
                    break;
                switchTarget(out, ev.over, now);  // click-to-focus
                syncOwnership(out);
                t = activeTarget();
                if (!config_.clickFocusPassesClick || !t)
                    break;
            }
            if (tracker_.buttonDown(*t, ev.button)) {
                lastX_ = ev.x;
                lastY_ = ev.y;
                out.push_back(SendPointer{*t, ev, false});
            }
            break;
        case PointerEvent::Kind::Move:
            if (t && (dragging || (ev.over == t && ev.insideContent))) {
                lastX_ = ev.x;
                lastY_ = ev.y;
                out.push_back(SendPointer{*t, ev, false});
            }
            break;
        case PointerEvent::Kind::Wheel:
            if (t && ev.over == t && ev.insideContent)
                out.push_back(SendPointer{*t, ev, false});
            break;
    }
    pollHover(out, now);
    syncOwnership(out);
    return out;
}

}  // namespace remotewm::input
