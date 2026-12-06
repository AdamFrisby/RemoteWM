// Projection lifecycle (design §8.13 diagram + §14.8 ReadyButInactive).
//
//   Unavailable → PermissionRequired → Ready → Starting → Live
//                                         ↘ Error / Unbound
//   Live → Suspended / Stale / PermissionRequired / Unbound / Stopped
//
// The diagram's edges are flagged `diagram=true`. The remaining edges are the recovery and
// fail-safe paths the prose requires (§5.15 step 9, §14.8); nothing else is permitted.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::projection {

enum class ProjectionState : std::uint8_t {
    Unavailable,
    PermissionRequired,
    Ready,
    Starting,
    Live,
    Error,
    Unbound,
    Suspended,
    Stale,
    Stopped,
    ReadyButInactive,  // §14.8: active-only projection reconnected, awaiting explicit activation
};
inline constexpr std::size_t kProjectionStateCount = 11;
const char* toString(ProjectionState) noexcept;

struct ProjectionTransition {
    ProjectionState from, to;
    bool diagram;  // true: edge drawn in §8.13
};
std::span<const ProjectionTransition> projectionTransitions() noexcept;
bool canTransition(ProjectionState from, ProjectionState to) noexcept;

// Pixels may be shown as live only in Live; input may be replayed only in Live.
bool showsLivePixels(ProjectionState) noexcept;
bool acceptsInput(ProjectionState) noexcept;

class ProjectionStateMachine {
public:
    explicit ProjectionStateMachine(ProjectionState initial = ProjectionState::Unavailable) : state_(initial) {}
    ProjectionState state() const noexcept { return state_; }
    const std::string& reason() const noexcept { return reason_; }
    // Same-state "transition" is a no-op success (reason updated). Illegal edges fail with
    // InvalidArgument and leave the state untouched.
    Status transitionTo(ProjectionState to, std::string reason = {});
    const std::vector<ProjectionState>& history() const noexcept { return history_; }

private:
    ProjectionState state_;
    std::string reason_;
    std::vector<ProjectionState> history_;
};

}  // namespace remotewm::projection
