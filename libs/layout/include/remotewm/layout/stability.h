// Remote display stability policy decisions (design §11.7, DISP-010/011, §38.3).
// Pure decision engine: caller passes `now`; never requests a resize during animation or hotplug freeze.
#pragma once

#include <optional>

#include "remotewm/layout/geometry.h"
#include "remotewm/layout/solver.h"
#include "remotewm/layout/topology.h"

namespace remotewm::layout {

struct ResizeConfig {
    Millis debounce{750};        // geometry must be stable this long (Adaptive Focus)
    std::int32_t minDelta = 16;  // ignore smaller changes
    PixelSize minSize{640, 480};
    PixelSize maxSize{8192, 8192};
    std::int32_t align = 2;      // round down to multiple
};

enum class ResizeCause { AdaptiveFocus, WorkspaceActivated, UserOneOff, MultiMonitorConfirmed };
struct ResizeRequest {
    PixelSize size;
    ResizeCause cause;
};

class ResizeGovernor {
public:
    ResizeGovernor(StabilityPolicy policy, PixelSize canonical, ResizeConfig cfg = {});

    // Inputs
    void onTileGeometry(Millis now, PixelSize tilePhysical, bool focused, bool animating);
    void onWorkspaceActivated(Millis now, PixelSize savedCanonical);  // WorkspaceBound: the only trigger
    bool requestOneOff(PixelSize size);  // explicit user request; false under WorkspaceBound / ExplicitMultiMonitor
    // ExplicitMultiMonitor: a change is proposed, and only applied after confirmMultiMonitor().
    void proposeMultiMonitor(PixelSize size);
    bool needsConfirmation() const { return proposed_.has_value(); }
    void confirmMultiMonitor(bool accepted);
    void freeze() { frozen_ = true; }  // hotplug (§27.4 step 1)
    void unfreeze(Millis now);         // restarts the debounce window
    void onRemoteResized(PixelSize actual) { remote_ = actual; }

    // Output: at most one request when due. Stable Canvas only ever returns explicit one-off requests.
    std::optional<ResizeRequest> poll(Millis now);
    std::optional<Millis> nextDeadline() const;

    PixelSize remoteSize() const { return remote_; }
    StabilityPolicy policy() const { return policy_; }
    PixelSize sanitise(PixelSize) const;

private:
    StabilityPolicy policy_;
    ResizeConfig cfg_;
    PixelSize remote_;
    PixelSize lastGeometry_{};
    Millis stableSince_{0};
    bool focused_ = false, animating_ = false, frozen_ = false, haveGeometry_ = false;
    std::optional<ResizeRequest> queued_;
    std::optional<PixelSize> proposed_;
};

}  // namespace remotewm::layout
