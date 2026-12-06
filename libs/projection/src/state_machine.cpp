#include "remotewm/projection/state_machine.h"

namespace remotewm::projection {

const char* toString(ProjectionState s) noexcept {
    switch (s) {
        case ProjectionState::Unavailable:
            return "Unavailable";
        case ProjectionState::PermissionRequired:
            return "PermissionRequired";
        case ProjectionState::Ready:
            return "Ready";
        case ProjectionState::Starting:
            return "Starting";
        case ProjectionState::Live:
            return "Live";
        case ProjectionState::Error:
            return "Error";
        case ProjectionState::Unbound:
            return "Unbound";
        case ProjectionState::Suspended:
            return "Suspended";
        case ProjectionState::Stale:
            return "Stale";
        case ProjectionState::Stopped:
            return "Stopped";
        case ProjectionState::ReadyButInactive:
            return "ReadyButInactive";
    }
    return "Unknown";
}

namespace {
using enum ProjectionState;
constexpr ProjectionTransition kTable[] = {
    // ---- §8.13 diagram ----
    {Unavailable, PermissionRequired, true},
    {PermissionRequired, Ready, true},
    {Ready, Starting, true},
    {Starting, Live, true},
    {Ready, Error, true},
    {Ready, Unbound, true},
    {Starting, Error, true},
    {Starting, Unbound, true},
    {Live, Suspended, true},
    {Live, Stale, true},
    {Live, PermissionRequired, true},
    {Live, Unbound, true},
    {Live, Stopped, true},
    // ---- recovery / fail-safe edges required by §5.15 step 9 and §14.8 ----
    {Unavailable, Ready, false},  // provider appears with permission already granted
    {Unavailable, Unbound, false},
    {Unavailable, ReadyButInactive, false},
    {PermissionRequired, Unavailable, false},
    {PermissionRequired, Unbound, false},
    {PermissionRequired, Stopped, false},
    {PermissionRequired, ReadyButInactive, false},
    {Ready, Unavailable, false},
    {Ready, PermissionRequired, false},
    {Starting, PermissionRequired, false},
    {Starting, Stopped, false},
    {Starting, Unavailable, false},
    {Suspended, Live, false},
    {Suspended, Stale, false},
    {Suspended, Unbound, false},
    {Suspended, PermissionRequired, false},
    {Suspended, Stopped, false},
    {Stale, Ready, false},
    {Stale, ReadyButInactive, false},
    {Stale, Unbound, false},
    {Stale, PermissionRequired, false},
    {Stale, Stopped, false},
    {Stale, Unavailable, false},
    {Error, Ready, false},
    {Error, ReadyButInactive, false},
    {Error, Unavailable, false},
    {Error, Unbound, false},
    {Error, PermissionRequired, false},
    {Error, Stopped, false},
    {Unbound, Ready, false},
    {Unbound, ReadyButInactive, false},
    {Unbound, Unavailable, false},
    {Unbound, PermissionRequired, false},
    {Unbound, Stopped, false},
    {Stopped, Ready, false},
    {Stopped, ReadyButInactive, false},
    {Stopped, Unavailable, false},
    {Stopped, Unbound, false},
    {Stopped, PermissionRequired, false},
    {ReadyButInactive, Starting, false},  // only via explicit user activation
    {ReadyButInactive, Unbound, false},
    {ReadyButInactive, PermissionRequired, false},
    {ReadyButInactive, Unavailable, false},
    {ReadyButInactive, Stopped, false},
    {ReadyButInactive, Error, false},
};
}  // namespace

std::span<const ProjectionTransition> projectionTransitions() noexcept {
    return kTable;
}

bool canTransition(ProjectionState from, ProjectionState to) noexcept {
    for (const auto& t : kTable)
        if (t.from == from && t.to == to)
            return true;
    return false;
}

bool showsLivePixels(ProjectionState s) noexcept {
    return s == ProjectionState::Live;
}
bool acceptsInput(ProjectionState s) noexcept {
    return s == ProjectionState::Live;
}

Status ProjectionStateMachine::transitionTo(ProjectionState to, std::string reason) {
    if (to == state_) {
        reason_ = std::move(reason);
        return {};
    }
    if (!canTransition(state_, to))
        return fail(ErrorCode::InvalidArgument,
                    std::string("illegal projection transition ") + toString(state_) + " -> " + toString(to));
    history_.push_back(state_);
    state_ = to;
    reason_ = std::move(reason);
    return {};
}

}  // namespace remotewm::projection
