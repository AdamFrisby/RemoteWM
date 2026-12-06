// Policy state machine translating gestures on a LOCAL seamless window into polite remote requests
// (ADR 0009). One instance per seamless top-level window. Pure logic: the caller supplies time.
//
// Rules enforced here:
//  * Input is forwarded only while the remote window is confirmed focused (and, in RegionCarved mode,
//    not occluded) - otherwise a click would land on whatever covers it on the remote desktop.
//    Local focus-in triggers focus+raise first; input arriving meanwhile is held, not forwarded.
//  * Closing the local window sends a polite close (WM_DELETE_WINDOW via the remote WM). The local
//    window stays until the agent reports the remote window gone. There is no kill path, ever.
//  * Unsupported actions are reported as such (snap back / notice); success is never faked.
#pragma once
#include <cstdint>
#include <vector>

#include "remotewm/seamless/capabilities.h"
#include "remotewm/seamless/protocol.h"
#include "remotewm/seamless/types.h"

namespace remotewm::seamless {

struct PolicyOptions {
    std::uint64_t focusTimeoutMs = 1500;  // focus+raise not confirmed in time -> back to Unfocused
    std::uint64_t closeGraceMs = 5000;    // after this a pending close is reported as unresponsive
    bool viewOnly = false;                // e.g. view-only session: no input, no requests at all
};

enum class InputDecision {
    Forward,  // forward this input event to the remote session
    Hold,     // focus+raise in flight: caller may queue briefly (bounded) or drop
    Drop,     // not forwardable (view-only, closing-gone, focus unsupported)
};

enum class LocalEffect {
    None,
    DestroyLocalWindow,       // remote window is gone
    RevertGeometry,           // move/resize unsupported or refused: snap local window back to remote geometry
    NotifyUnsupported,        // action unavailable in this capability tier
    NotifyCloseUnresponsive,  // app did not close within the grace period (it may be asking to save)
    NotifyFocusFailed,        // remote refused/ignored focus; input stays blocked
};

struct PolicyOutput {
    std::vector<Request> requests;
    InputDecision input = InputDecision::Drop;  // meaningful for onLocalInput only
    LocalEffect effect = LocalEffect::None;
};

class GesturePolicy {
public:
    enum class State { Unfocused, FocusPending, Focused, Gone };

    GesturePolicy(RemoteWindowId window, SeamlessCapabilities caps, PolicyOptions options = {});

    State state() const noexcept { return state_; }
    bool closePending() const noexcept { return closePending_; }
    bool closeUnresponsive() const noexcept { return closeUnresponsive_; }
    std::uint32_t closeAttempts() const noexcept { return closeAttempts_; }

    // Local gestures.
    PolicyOutput onLocalFocusIn(std::uint64_t nowMs);
    PolicyOutput onLocalFocusOut();
    PolicyOutput onLocalInput(std::uint64_t nowMs);  // pointer button/motion/key aimed at the content area
    PolicyOutput onLocalMoveResizeFinished(const Rect& requestedRemoteRect);
    PolicyOutput onLocalMinimise();
    PolicyOutput onLocalClose(std::uint64_t nowMs);

    // Remote facts (from the tracker / agent).
    PolicyOutput onRemoteState(const WindowState& state);
    PolicyOutput onRemoteRemoved();
    PolicyOutput onRequestResult(const RequestResult& result);
    PolicyOutput onTick(std::uint64_t nowMs);

private:
    Request make(Request::Kind kind);
    PolicyOutput requestFocus(std::uint64_t nowMs);
    bool remoteReady() const noexcept;

    RemoteWindowId window_;
    SeamlessCapabilities caps_;
    PolicyOptions options_;
    State state_ = State::Unfocused;
    WindowState remote_{};
    std::uint64_t nextReq_ = 1;
    std::uint64_t focusDeadline_ = 0;
    std::uint64_t focusReq_ = 0, moveReq_ = 0;
    bool closePending_ = false, closeUnresponsive_ = false;
    std::uint64_t closeDeadline_ = 0;
    std::uint32_t closeAttempts_ = 0;
};

}  // namespace remotewm::seamless
