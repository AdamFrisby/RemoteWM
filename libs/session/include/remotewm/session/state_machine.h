// Session lifecycle state machine (design §14.1). The transition table is
// explicit; anything not in it is rejected and leaves the state unchanged.
// Controller-lock shielding (§14.6) is an orthogonal flag that overrides
// everything: input is allowed only when fully ready AND not shielded (§7.8,
// fail closed).
#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>

#include "remotewm/base/result.h"
#include "remotewm/domain/model.h"

namespace remotewm::session {

enum class SessionState {
    Offline,
    Waking,
    Probing,
    Authenticating,
    AuthRequired,
    IdentityBlocked,
    Connecting,
    ConnectedFocused,
    ConnectedBackground,
    OutputSuppressed,
    Reconnecting,
    Disconnecting,
};
inline constexpr int kSessionStateCount = 12;

enum class SessionEvent {
    WakeRequested,         // Offline -> Waking
    WakePacketSent,        // Waking -> Probing
    ConnectRequested,      // Offline -> Probing
    EndpointReachable,     // Probing/Reconnecting -> Authenticating (transport up)
    ProbeTimeout,          // Probing -> Offline (wake timeout)
    CredentialsAccepted,   // Authenticating -> Connecting (auth ok)
    AuthNeeded,            // Authenticating -> AuthRequired (credential/MFA needed or rejected)
    IdentityMismatch,      // Authenticating -> IdentityBlocked
    ReadyFocused,          // Connecting -> ConnectedFocused
    ReadyBackground,       // Connecting -> ConnectedBackground
    FocusEntered,          // ConnectedBackground -> ConnectedFocused
    FocusLeft,             // ConnectedFocused -> ConnectedBackground
    OutputSuppress,        // ConnectedBackground -> OutputSuppressed (hidden/policy)
    OutputResume,          // OutputSuppressed -> ConnectedBackground (visible)
    TransportLost,         // connected states -> Reconnecting
    ReconnectExhausted,    // Reconnecting -> Offline
    UserResolvedAuth,      // AuthRequired -> Authenticating
    UserAcceptedIdentity,  // IdentityBlocked -> Authenticating
    DisconnectRequested,   // connected states -> Disconnecting (explicit/policy)
    Disconnected,          // Disconnecting -> Offline
    WorkerCrashed,         // supplementary: see transitionTable()
    Degraded,              // quality flag only; no state change
    Recovered,             // quality flag only; no state change
    Shield,                // controller locked: sets shield flag in ANY state
    Unshield,              // controller unlocked
};
inline constexpr int kSessionEventCount = 25;

std::string_view toString(SessionState) noexcept;
std::string_view toString(SessionEvent) noexcept;

struct Transition {
    SessionState from;
    SessionEvent event;
    SessionState to;
    bool diagram;  // true: edge is in the §14.1 diagram; false: supplementary edge
};

// Every legal state-changing transition. The `diagram` rows are exactly the
// §14.1 edges. Supplementary rows cover cases the diagram leaves implicit and
// only ever move toward less privilege:
//   - WorkerCrashed in a connected state behaves like TransportLost (SES-012);
//   - WorkerCrashed / TransportLost / DisconnectRequested (user cancel) in a
//     pre-connected or blocked state fall back to Offline;
//   - DisconnectRequested while Reconnecting stops retrying -> Offline.
std::span<const Transition> transitionTable() noexcept;

// Next state for (state, event), or nullopt when the transition is illegal.
// Flag-only events (Degraded/Recovered/Shield/Unshield) return nullopt here.
std::optional<SessionState> nextState(SessionState, SessionEvent) noexcept;

bool isConnected(SessionState) noexcept;  // ConnectedFocused / ConnectedBackground / OutputSuppressed
// §10.4 label for a state (shielded overrides nothing here; UI shows the shield separately).
domain::EndpointStatus statusFor(SessionState) noexcept;
// Fail-closed predicate usable without a machine instance.
constexpr bool inputAllowed(SessionState s, bool shielded) noexcept {
    return s == SessionState::ConnectedFocused && !shielded;
}

struct TransitionResult {
    SessionState from;
    SessionState to;
    bool stateChanged;
};

class SessionStateMachine {
public:
    using Observer = std::function<void(SessionState from, SessionEvent, SessionState to)>;

    explicit SessionStateMachine(SessionState initial = SessionState::Offline, bool shielded = false) noexcept
        : state_(initial), shielded_(shielded) {}

    SessionState state() const noexcept { return state_; }
    bool shielded() const noexcept { return shielded_; }
    bool degraded() const noexcept { return degraded_; }
    std::uint64_t generation() const noexcept { return generation_; }  // bumps on every accepted event

    // Applies an event. Illegal transitions return ErrorCode::InvalidArgument and
    // change nothing. Shield/Unshield are accepted in every state.
    Result<TransitionResult> apply(SessionEvent);
    bool canApply(SessionEvent) const noexcept;

    // Input may be routed to the remote only when this is true.
    bool inputAllowed() const noexcept { return session::inputAllowed(state_, shielded_); }
    // Remote pixels may be shown as live content.
    bool pixelsVisible() const noexcept { return isConnected(state_) && !shielded_; }
    // Effective visibility tier implied by state + shield (HiddenPersistent for OutputSuppressed).
    domain::VisibilityTier impliedTier() const noexcept;

    void setObserver(Observer o) { observer_ = std::move(o); }

private:
    SessionState state_;
    bool shielded_;
    bool degraded_ = false;
    std::uint64_t generation_ = 0;
    Observer observer_;
};

}  // namespace remotewm::session
