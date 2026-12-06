#include "remotewm/session/policy.h"

#include <algorithm>

namespace remotewm::session {
using domain::ControllerLockPolicy;
using domain::PersistencePolicy;
using domain::VisibilityTier;

FramePolicy framePolicyFor(VisibilityTier tier, const FrameContext& ctx) noexcept {
    FramePolicy p;
    const int protoMax = ctx.protocolMaxFps > 0 ? ctx.protocolMaxFps : kLocalFpsCap;
    const auto suppress = [&] {
        p.targetFps = 0;
        p.suppressOutput = ctx.supportsSuppressOutput;
        p.stopUpdateRequests = !ctx.supportsSuppressOutput;
        p.fullRefreshOnReveal = true;
    };
    switch (tier) {
        case VisibilityTier::Focused:
            p.targetFps = std::min(protoMax, kLocalFpsCap);
            p.showPixels = true;
            p.audioAllowed = true;
            p.inputPossible = true;
            break;
        case VisibilityTier::Visible: {
            int cap = ctx.largeTile ? kVisibleLargeFps : kVisibleSmallFps;
            if (ctx.largeTile && ctx.motionDemand)
                cap = kMotionFps;
            p.targetFps = std::min(protoMax, cap);
            p.showPixels = true;
            p.audioAllowed = true;
            p.audioOnlyIfPinned = true;
            break;
        }
        case VisibilityTier::Thumbnail:
            p.targetFps = std::min(protoMax, kThumbnailFps);
            p.showPixels = true;
            break;
        case VisibilityTier::HiddenPersistent:
            suppress();
            break;
        case VisibilityTier::Shielded:
            suppress();
            break;
        case VisibilityTier::Disconnected:
            p.targetFps = 0;
            p.showPixels = true;  // cached frame only, and only stale-labelled
            p.staleLabel = true;
            p.damageDriven = false;
            break;
    }
    return p;
}

VisibilityTier tierFor(const TierInputs& in) noexcept {
    if (!isConnected(in.state))
        return VisibilityTier::Disconnected;
    if (in.shielded)
        return VisibilityTier::Shielded;
    if (in.overview)
        return VisibilityTier::Thumbnail;
    if (!in.tileVisible || in.state == SessionState::OutputSuppressed)
        return VisibilityTier::HiddenPersistent;
    return in.state == SessionState::ConnectedFocused ? VisibilityTier::Focused : VisibilityTier::Visible;
}

LockDecision onControllerLock(ControllerLockPolicy policy, const LockTraits& t) noexcept {
    LockDecision d;  // shielding fields default to true for every policy
    const bool profileDemandsDisconnect = t.persistence == PersistencePolicy::SensitiveDisconnectOnLock;
    bool disconnect = profileDemandsDisconnect;
    switch (policy) {
        case ControllerLockPolicy::ShieldedPersistence:
            break;
        case ControllerLockPolicy::DisconnectSensitive:
            disconnect = disconnect || t.sensitiveProfile;
            break;
        case ControllerLockPolicy::DisconnectAll:
            disconnect = true;
            break;
    }
    d.disconnect = disconnect;
    d.keepTransport = !disconnect;
    d.wipeSessionSecrets = disconnect;
    return d;
}

PersistenceDecision decidePersistence(PersistencePolicy policy, const PersistenceContext& c) noexcept {
    PersistenceDecision d;
    if (!c.appRunning) {
        d.reason = "RemoteWM is exiting";
        return d;
    }
    if (!c.controllerLoggedIn) {
        d.reason = "controller user logged out";
        return d;
    }
    if (c.userDisconnected) {
        d.reason = "disconnected by user";
        return d;
    }
    const bool canAuto = c.vaultUnlocked && !c.controllerLocked;  // never replay credentials while locked
    switch (policy) {
        case PersistencePolicy::Manual:
        case PersistencePolicy::NeverAutoConnect:
            d.wantConnected = c.userRequestedConnect;
            d.autoReconnect = policy == PersistencePolicy::Manual && c.userRequestedConnect;
            d.reason = "manual connection only";
            break;
        case PersistencePolicy::WhileVisible:
            d.wantConnected = c.tileVisible || c.userRequestedConnect;
            d.autoConnect = canAuto && c.tileVisible;
            d.autoReconnect = d.wantConnected;
            d.reason = "connected while visible";
            break;
        case PersistencePolicy::WhileWorkspaceActive:
            d.wantConnected = c.workspaceActive || c.userRequestedConnect;
            d.autoConnect = canAuto && c.workspaceActive;
            d.autoReconnect = d.wantConnected;
            d.suppressWhenHidden = true;
            d.reason = "connected while workspace active";
            break;
        case PersistencePolicy::MaintainWhileControllerLoggedIn:
            d.wantConnected = c.endpointNeeded || c.userRequestedConnect;
            d.autoConnect = canAuto && c.endpointNeeded;
            d.autoReconnect = d.wantConnected;
            d.suppressWhenHidden = true;
            d.reason = "maintained while controller logged in";
            break;
        case PersistencePolicy::AlwaysConnectedWhileAppRuns:
            d.wantConnected = true;
            d.autoConnect = canAuto;
            d.autoReconnect = true;
            d.suppressWhenHidden = true;
            d.reason = "always connected while app runs";
            break;
        case PersistencePolicy::SensitiveDisconnectOnLock:
            d.disconnectOnLock = true;
            d.wantConnected = !c.controllerLocked && (c.endpointNeeded || c.userRequestedConnect);
            d.autoConnect = canAuto && c.endpointNeeded;
            d.autoReconnect = d.wantConnected;
            d.suppressWhenHidden = true;
            d.reason = c.controllerLocked ? "sensitive profile disconnects on lock" : "sensitive profile";
            break;
    }
    if (c.controllerLocked)
        d.autoReconnect = d.autoReconnect && d.wantConnected && c.vaultUnlocked;
    return d;
}

std::string_view toString(Freshness f) noexcept {
    switch (f) {
        case Freshness::Live:
            return "live";
        case Freshness::QuietLive:
            return "quiet_live";
        case Freshness::Suppressed:
            return "suppressed";
        case Freshness::Reconnecting:
            return "reconnecting";
        case Freshness::Offline:
            return "offline";
        case Freshness::IdentityBlocked:
            return "identity_blocked";
        case Freshness::Shielded:
            return "shielded";
        case Freshness::NoFrame:
            break;
    }
    return "no_frame";
}

FreshnessClass classOf(Freshness f) noexcept {
    switch (f) {
        case Freshness::Live:
        case Freshness::QuietLive:
            return FreshnessClass::Live;
        case Freshness::Suppressed:
        case Freshness::Reconnecting:
            return FreshnessClass::Stale;
        case Freshness::Offline:
            return FreshnessClass::Cached;
        default:
            return FreshnessClass::Hidden;
    }
}

FreshnessResult classifyFreshness(const FreshnessInputs& in) noexcept {
    FreshnessResult r;
    const bool haveFrame = in.lastFrameAt.has_value();
    if (haveFrame && in.now > *in.lastFrameAt)
        r.age = in.now - *in.lastFrameAt;

    // Order matters: lock and identity block hide pixels before anything else.
    if (in.shielded) {
        r.freshness = Freshness::Shielded;
        return r;
    }
    if (in.state == SessionState::IdentityBlocked) {
        r.freshness = Freshness::IdentityBlocked;
        return r;
    }
    switch (in.state) {
        case SessionState::ConnectedFocused:
        case SessionState::ConnectedBackground:
            if (!haveFrame) {
                r.freshness = Freshness::NoFrame;
                return r;
            }
            r.freshness = r.age >= in.quietAfter ? Freshness::QuietLive : Freshness::Live;
            r.showPixels = true;
            r.looksLive = true;
            return r;
        case SessionState::OutputSuppressed:
            r.freshness = Freshness::Suppressed;
            r.showPixels = haveFrame;
            r.dim = true;
            r.showTimestamp = haveFrame;
            return r;
        case SessionState::Reconnecting:
            r.freshness = Freshness::Reconnecting;
            r.showPixels = haveFrame;
            r.dim = true;
            r.showTimestamp = haveFrame;
            return r;
        default:
            // Offline and every not-yet-connected state: never looks live.
            r.freshness = haveFrame ? Freshness::Offline : Freshness::NoFrame;
            r.showPixels = haveFrame && in.showCachedWhenOffline;
            r.dim = r.showPixels;
            r.showTimestamp = r.showPixels;
            return r;
    }
}

}  // namespace remotewm::session
