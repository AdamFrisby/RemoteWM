#include "remotewm/seamless/policy.h"

namespace remotewm::seamless {

GesturePolicy::GesturePolicy(RemoteWindowId window, SeamlessCapabilities caps, PolicyOptions options)
    : window_(window), caps_(std::move(caps)), options_(options) {}

Request GesturePolicy::make(Request::Kind kind) {
    Request r;
    r.kind = kind;
    r.req = nextReq_++;
    r.window = window_;
    return r;
}

bool GesturePolicy::remoteReady() const noexcept {
    if (!remote_.focused || remote_.minimised || !remote_.mapped)
        return false;
    // With per-window pixels the picture is right regardless of stacking, but input still goes to the
    // remote desktop position, so an occluded window is not ready in any mode that injects desktop input.
    return !remote_.occluded;
}

PolicyOutput GesturePolicy::requestFocus(std::uint64_t nowMs) {
    PolicyOutput out;
    out.input = InputDecision::Drop;
    if (state_ == State::Gone || options_.viewOnly)
        return out;
    if (!caps_.supports(SeamlessAction::Focus)) {
        out.effect = LocalEffect::NotifyUnsupported;
        return out;
    }
    Request f = make(Request::Kind::Focus);
    focusReq_ = f.req;
    out.requests.push_back(f);
    if (caps_.supports(SeamlessAction::Raise))
        out.requests.push_back(make(Request::Kind::Raise));
    state_ = State::FocusPending;
    focusDeadline_ = nowMs + options_.focusTimeoutMs;
    out.input = InputDecision::Hold;
    return out;
}

PolicyOutput GesturePolicy::onLocalFocusIn(std::uint64_t nowMs) {
    if (state_ == State::Focused && remoteReady())
        return {};
    if (state_ == State::FocusPending)
        return {};
    if (state_ == State::Unfocused && remoteReady() && !options_.viewOnly) {
        state_ = State::Focused;  // already focused and on top remotely: nothing to ask for
        return {};
    }
    return requestFocus(nowMs);
}

PolicyOutput GesturePolicy::onLocalFocusOut() {
    // Do not touch remote focus: another seamless window of the same host will request its own.
    if (state_ != State::Gone)
        state_ = State::Unfocused;
    return {};
}

PolicyOutput GesturePolicy::onLocalInput(std::uint64_t nowMs) {
    PolicyOutput out;
    if (state_ == State::Gone || options_.viewOnly)
        return out;
    if (state_ == State::Focused) {
        if (remoteReady()) {
            out.input = InputDecision::Forward;
            return out;
        }
        return requestFocus(nowMs);  // lost focus or got covered remotely: re-assert first
    }
    if (state_ == State::FocusPending) {
        out.input = InputDecision::Hold;
        return out;
    }
    return requestFocus(nowMs);
}

PolicyOutput GesturePolicy::onLocalMoveResizeFinished(const Rect& rect) {
    PolicyOutput out;
    if (state_ == State::Gone)
        return out;
    if (options_.viewOnly || !caps_.supports(SeamlessAction::MoveResize) || rect.empty()) {
        out.effect = LocalEffect::RevertGeometry;
        return out;
    }
    Request r = make(Request::Kind::MoveResize);
    r.rect = rect;
    moveReq_ = r.req;
    out.requests.push_back(r);
    return out;
}

PolicyOutput GesturePolicy::onLocalMinimise() {
    PolicyOutput out;
    if (state_ == State::Gone)
        return out;
    if (options_.viewOnly || !caps_.supports(SeamlessAction::Minimise)) {
        out.effect = LocalEffect::NotifyUnsupported;
        return out;
    }
    out.requests.push_back(make(Request::Kind::Minimise));
    state_ = State::Unfocused;
    return out;
}

PolicyOutput GesturePolicy::onLocalClose(std::uint64_t nowMs) {
    PolicyOutput out;
    if (state_ == State::Gone) {
        out.effect = LocalEffect::DestroyLocalWindow;
        return out;
    }
    if (options_.viewOnly || !caps_.supports(SeamlessAction::Close)) {
        out.effect = LocalEffect::NotifyUnsupported;
        return out;
    }
    // Always the polite request, also on repeated attempts. No escalation exists.
    out.requests.push_back(make(Request::Kind::Close));
    closePending_ = true;
    closeUnresponsive_ = false;
    closeDeadline_ = nowMs + options_.closeGraceMs;
    ++closeAttempts_;
    return out;
}

PolicyOutput GesturePolicy::onRemoteState(const WindowState& state) {
    remote_ = state;
    if (state_ == State::FocusPending && remoteReady())
        state_ = State::Focused;
    else if (state_ == State::Focused && !remoteReady())
        state_ = State::Unfocused;
    return {};
}

PolicyOutput GesturePolicy::onRemoteRemoved() {
    PolicyOutput out;
    state_ = State::Gone;
    closePending_ = false;
    closeUnresponsive_ = false;
    out.effect = LocalEffect::DestroyLocalWindow;
    return out;
}

PolicyOutput GesturePolicy::onRequestResult(const RequestResult& result) {
    PolicyOutput out;
    if (result.ok || state_ == State::Gone)
        return out;
    if (result.req == focusReq_ && state_ == State::FocusPending) {
        state_ = State::Unfocused;
        out.effect = LocalEffect::NotifyFocusFailed;
    } else if (result.req == moveReq_) {
        out.effect = LocalEffect::RevertGeometry;
    }
    return out;
}

PolicyOutput GesturePolicy::onTick(std::uint64_t nowMs) {
    PolicyOutput out;
    if (state_ == State::FocusPending && nowMs >= focusDeadline_) {
        state_ = State::Unfocused;
        out.effect = LocalEffect::NotifyFocusFailed;
        return out;
    }
    if (closePending_ && !closeUnresponsive_ && nowMs >= closeDeadline_) {
        closeUnresponsive_ = true;
        out.effect = LocalEffect::NotifyCloseUnresponsive;
    }
    return out;
}

}  // namespace remotewm::seamless
