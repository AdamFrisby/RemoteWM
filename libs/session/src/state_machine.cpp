#include "remotewm/session/state_machine.h"

#include <array>
#include <string>

namespace remotewm::session {
namespace {
using S = SessionState;
using E = SessionEvent;

constexpr Transition kTable[] = {
    // ---- §14.1 diagram edges ----
    {S::Offline, E::WakeRequested, S::Waking, true},
    {S::Waking, E::WakePacketSent, S::Probing, true},
    {S::Offline, E::ConnectRequested, S::Probing, true},
    {S::Probing, E::EndpointReachable, S::Authenticating, true},
    {S::Probing, E::ProbeTimeout, S::Offline, true},
    {S::Authenticating, E::CredentialsAccepted, S::Connecting, true},
    {S::Authenticating, E::AuthNeeded, S::AuthRequired, true},
    {S::Authenticating, E::IdentityMismatch, S::IdentityBlocked, true},
    {S::Connecting, E::ReadyFocused, S::ConnectedFocused, true},
    {S::Connecting, E::ReadyBackground, S::ConnectedBackground, true},
    {S::ConnectedFocused, E::FocusLeft, S::ConnectedBackground, true},
    {S::ConnectedBackground, E::FocusEntered, S::ConnectedFocused, true},
    {S::ConnectedBackground, E::OutputSuppress, S::OutputSuppressed, true},
    {S::OutputSuppressed, E::OutputResume, S::ConnectedBackground, true},
    {S::ConnectedFocused, E::TransportLost, S::Reconnecting, true},
    {S::ConnectedBackground, E::TransportLost, S::Reconnecting, true},
    {S::OutputSuppressed, E::TransportLost, S::Reconnecting, true},
    {S::Reconnecting, E::EndpointReachable, S::Authenticating, true},
    {S::Reconnecting, E::ReconnectExhausted, S::Offline, true},
    {S::AuthRequired, E::UserResolvedAuth, S::Authenticating, true},
    {S::IdentityBlocked, E::UserAcceptedIdentity, S::Authenticating, true},
    {S::ConnectedFocused, E::DisconnectRequested, S::Disconnecting, true},
    {S::ConnectedBackground, E::DisconnectRequested, S::Disconnecting, true},
    {S::OutputSuppressed, E::DisconnectRequested, S::Disconnecting, true},
    {S::Disconnecting, E::Disconnected, S::Offline, true},
    // ---- supplementary edges (only ever toward less privilege) ----
    {S::ConnectedFocused, E::WorkerCrashed, S::Reconnecting, false},
    {S::ConnectedBackground, E::WorkerCrashed, S::Reconnecting, false},
    {S::OutputSuppressed, E::WorkerCrashed, S::Reconnecting, false},
    {S::Waking, E::WorkerCrashed, S::Offline, false},
    {S::Probing, E::WorkerCrashed, S::Offline, false},
    {S::Authenticating, E::WorkerCrashed, S::Offline, false},
    {S::Connecting, E::WorkerCrashed, S::Offline, false},
    {S::AuthRequired, E::WorkerCrashed, S::Offline, false},
    {S::IdentityBlocked, E::WorkerCrashed, S::Offline, false},
    {S::Disconnecting, E::WorkerCrashed, S::Offline, false},
    {S::Authenticating, E::TransportLost, S::Offline, false},
    {S::Connecting, E::TransportLost, S::Offline, false},
    {S::AuthRequired, E::TransportLost, S::Offline, false},
    {S::IdentityBlocked, E::TransportLost, S::Offline, false},
    {S::Disconnecting, E::TransportLost, S::Offline, false},
    {S::Waking, E::DisconnectRequested, S::Offline, false},
    {S::Probing, E::DisconnectRequested, S::Offline, false},
    {S::Authenticating, E::DisconnectRequested, S::Offline, false},
    {S::Connecting, E::DisconnectRequested, S::Offline, false},
    {S::AuthRequired, E::DisconnectRequested, S::Offline, false},
    {S::IdentityBlocked, E::DisconnectRequested, S::Offline, false},
    {S::Reconnecting, E::DisconnectRequested, S::Offline, false},
};
}  // namespace

std::span<const Transition> transitionTable() noexcept {
    return kTable;
}

std::string_view toString(SessionState s) noexcept {
    switch (s) {
        case S::Offline:
            return "Offline";
        case S::Waking:
            return "Waking";
        case S::Probing:
            return "Probing";
        case S::Authenticating:
            return "Authenticating";
        case S::AuthRequired:
            return "AuthRequired";
        case S::IdentityBlocked:
            return "IdentityBlocked";
        case S::Connecting:
            return "Connecting";
        case S::ConnectedFocused:
            return "ConnectedFocused";
        case S::ConnectedBackground:
            return "ConnectedBackground";
        case S::OutputSuppressed:
            return "OutputSuppressed";
        case S::Reconnecting:
            return "Reconnecting";
        case S::Disconnecting:
            return "Disconnecting";
    }
    return "Unknown";
}

std::string_view toString(SessionEvent e) noexcept {
    switch (e) {
        case E::WakeRequested:
            return "WakeRequested";
        case E::WakePacketSent:
            return "WakePacketSent";
        case E::ConnectRequested:
            return "ConnectRequested";
        case E::EndpointReachable:
            return "EndpointReachable";
        case E::ProbeTimeout:
            return "ProbeTimeout";
        case E::CredentialsAccepted:
            return "CredentialsAccepted";
        case E::AuthNeeded:
            return "AuthNeeded";
        case E::IdentityMismatch:
            return "IdentityMismatch";
        case E::ReadyFocused:
            return "ReadyFocused";
        case E::ReadyBackground:
            return "ReadyBackground";
        case E::FocusEntered:
            return "FocusEntered";
        case E::FocusLeft:
            return "FocusLeft";
        case E::OutputSuppress:
            return "OutputSuppress";
        case E::OutputResume:
            return "OutputResume";
        case E::TransportLost:
            return "TransportLost";
        case E::ReconnectExhausted:
            return "ReconnectExhausted";
        case E::UserResolvedAuth:
            return "UserResolvedAuth";
        case E::UserAcceptedIdentity:
            return "UserAcceptedIdentity";
        case E::DisconnectRequested:
            return "DisconnectRequested";
        case E::Disconnected:
            return "Disconnected";
        case E::WorkerCrashed:
            return "WorkerCrashed";
        case E::Degraded:
            return "Degraded";
        case E::Recovered:
            return "Recovered";
        case E::Shield:
            return "Shield";
        case E::Unshield:
            return "Unshield";
    }
    return "Unknown";
}

std::optional<SessionState> nextState(SessionState s, SessionEvent e) noexcept {
    for (const auto& t : kTable)
        if (t.from == s && t.event == e)
            return t.to;
    return std::nullopt;
}

bool isConnected(SessionState s) noexcept {
    return s == S::ConnectedFocused || s == S::ConnectedBackground || s == S::OutputSuppressed;
}

domain::EndpointStatus statusFor(SessionState s) noexcept {
    using D = domain::EndpointStatus;
    switch (s) {
        case S::Offline:
            return D::Offline;
        case S::Waking:
            return D::Waking;
        case S::Probing:
            return D::Probing;
        case S::Authenticating:
            return D::Authenticating;
        case S::AuthRequired:
            return D::AuthRequired;
        case S::IdentityBlocked:
            return D::IdentityChanged;
        case S::Connecting:
            return D::Connecting;
        case S::ConnectedFocused:
            return D::Live;
        case S::ConnectedBackground:
            return D::Background;
        case S::OutputSuppressed:
            return D::OutputPaused;
        case S::Reconnecting:
            return D::Reconnecting;
        case S::Disconnecting:
            return D::Offline;
    }
    return D::Error;
}

bool SessionStateMachine::canApply(SessionEvent e) const noexcept {
    switch (e) {
        case E::Shield:
        case E::Unshield:
            return true;
        case E::Degraded:
        case E::Recovered:
            return isConnected(state_);
        default:
            return nextState(state_, e).has_value();
    }
}

Result<TransitionResult> SessionStateMachine::apply(SessionEvent e) {
    const SessionState from = state_;
    SessionState to = from;
    switch (e) {
        case E::Shield:
            shielded_ = true;
            break;
        case E::Unshield:
            shielded_ = false;
            break;
        case E::Degraded:
        case E::Recovered:
            if (!isConnected(state_))
                return fail(ErrorCode::InvalidArgument, std::string("illegal session transition: ") +
                                                            std::string(toString(e)) + " in state " +
                                                            std::string(toString(from)));
            degraded_ = (e == E::Degraded);
            break;
        default: {
            const auto next = nextState(from, e);
            if (!next)
                return fail(ErrorCode::InvalidArgument, std::string("illegal session transition: ") +
                                                            std::string(toString(e)) + " in state " +
                                                            std::string(toString(from)));
            to = *next;
            state_ = to;
            if (!isConnected(to))
                degraded_ = false;
        }
    }
    ++generation_;
    if (observer_)
        observer_(from, e, to);
    return TransitionResult{from, to, from != to};
}

domain::VisibilityTier SessionStateMachine::impliedTier() const noexcept {
    using T = domain::VisibilityTier;
    if (!isConnected(state_))
        return T::Disconnected;
    if (shielded_)
        return T::Shielded;
    switch (state_) {
        case S::ConnectedFocused:
            return T::Focused;
        case S::ConnectedBackground:
            return T::Visible;
        default:
            return T::HiddenPersistent;
    }
}

}  // namespace remotewm::session
