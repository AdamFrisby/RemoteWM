#include "remotewm/layout/stability.h"

#include <algorithm>
#include <cstdlib>

namespace remotewm::layout {

ResizeGovernor::ResizeGovernor(StabilityPolicy policy, PixelSize canonical, ResizeConfig cfg)
    : policy_(policy), cfg_(cfg), remote_(canonical) {}

PixelSize ResizeGovernor::sanitise(PixelSize s) const {
    const std::int32_t a = std::max(1, cfg_.align);
    s.w = std::clamp(s.w, cfg_.minSize.w, cfg_.maxSize.w) / a * a;
    s.h = std::clamp(s.h, cfg_.minSize.h, cfg_.maxSize.h) / a * a;
    return s;
}

void ResizeGovernor::onTileGeometry(Millis now, PixelSize tilePhysical, bool focused, bool animating) {
    if (!haveGeometry_ || tilePhysical != lastGeometry_ || focused != focused_ || animating != animating_ || animating)
        stableSince_ = now;
    haveGeometry_ = true;
    lastGeometry_ = tilePhysical;
    focused_ = focused;
    animating_ = animating;
}

void ResizeGovernor::onWorkspaceActivated(Millis, PixelSize savedCanonical) {
    if (policy_ != StabilityPolicy::WorkspaceBound)
        return;
    const PixelSize s = sanitise(savedCanonical);
    if (s != remote_)
        queued_ = ResizeRequest{s, ResizeCause::WorkspaceActivated};
}

bool ResizeGovernor::requestOneOff(PixelSize size) {
    // Explicit user action; allowed where the policy has a user-driven canvas (§11.7 Stable Canvas).
    if (policy_ != StabilityPolicy::StableCanvas && policy_ != StabilityPolicy::AdaptiveFocus)
        return false;
    queued_ = ResizeRequest{sanitise(size), ResizeCause::UserOneOff};
    return true;
}

void ResizeGovernor::proposeMultiMonitor(PixelSize size) {
    if (policy_ == StabilityPolicy::ExplicitMultiMonitor)
        proposed_ = sanitise(size);
}

void ResizeGovernor::confirmMultiMonitor(bool accepted) {
    if (accepted && proposed_)
        queued_ = ResizeRequest{*proposed_, ResizeCause::MultiMonitorConfirmed};
    proposed_.reset();
}

void ResizeGovernor::unfreeze(Millis now) {
    frozen_ = false;
    stableSince_ = now;
}

std::optional<Millis> ResizeGovernor::nextDeadline() const {
    if (policy_ != StabilityPolicy::AdaptiveFocus || !haveGeometry_ || !focused_ || animating_ || frozen_)
        return std::nullopt;
    return stableSince_ + cfg_.debounce;
}

std::optional<ResizeRequest> ResizeGovernor::poll(Millis now) {
    if (frozen_ || animating_)
        return std::nullopt;  // DISP-011, §27.4 step 1
    if (queued_) {
        auto r = *queued_;
        queued_.reset();
        if (r.size == remote_)
            return std::nullopt;
        remote_ = r.size;
        return r;
    }
    if (policy_ != StabilityPolicy::AdaptiveFocus || !haveGeometry_ || !focused_)
        return std::nullopt;
    if (now - stableSince_ < cfg_.debounce)
        return std::nullopt;
    const PixelSize target = sanitise(lastGeometry_);
    if (std::abs(target.w - remote_.w) < cfg_.minDelta && std::abs(target.h - remote_.h) < cfg_.minDelta)
        return std::nullopt;
    remote_ = target;
    return ResizeRequest{target, ResizeCause::AdaptiveFocus};
}

}  // namespace remotewm::layout
