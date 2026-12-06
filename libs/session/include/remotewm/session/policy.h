// Pure session policy decisions: visibility tier -> frame policy (§14.3, §33.4),
// controller-lock shielding (§14.6), persistence policies (§14.2) and frame
// freshness classification (§10.3).
#pragma once
#include <optional>
#include <string_view>

#include "remotewm/domain/model.h"
#include "remotewm/session/reconnect.h"
#include "remotewm/session/state_machine.h"

namespace remotewm::session {

// ---- frame policy ----------------------------------------------------------
struct FrameContext {
    int protocolMaxFps = 60;              // negotiated protocol maximum (<=0: unknown, use local cap)
    bool largeTile = true;                // Visible tier: large tile caps at 20, small at 10
    bool motionDemand = false;            // Visible large may exceed its cap when motion demands
    bool supportsSuppressOutput = false;  // capability: session.suppress_output
};

struct FramePolicy {
    int targetFps = 0;                // 0 = no frames requested
    bool suppressOutput = false;      // ask the protocol to stop sending (RDP suppress PDU)
    bool stopUpdateRequests = false;  // no suppress support: stop/slow incremental requests (VNC)
    bool damageDriven = true;         // render fewer frames when nothing changes
    bool showPixels = false;          // local pixels may be shown at all
    bool staleLabel = false;          // cached frame only, must be labelled stale
    bool audioAllowed = false;        // may play unless muted by audio policy (pinned still needs policy)
    bool audioOnlyIfPinned = false;
    bool inputPossible = false;        // tier permits input (still subject to inputAllowed())
    bool fullRefreshOnReveal = false;  // request a full refresh when leaving this tier
};

inline constexpr int kLocalFpsCap = 60;
inline constexpr int kVisibleLargeFps = 20;
inline constexpr int kVisibleSmallFps = 10;
inline constexpr int kThumbnailFps = 2;
inline constexpr int kMotionFps = 30;

FramePolicy framePolicyFor(domain::VisibilityTier, const FrameContext& = {}) noexcept;

// Tier from session state + presentation facts. Shield wins over everything
// while connected; no transport is always Disconnected.
struct TierInputs {
    SessionState state = SessionState::Offline;
    bool shielded = false;
    bool tileVisible = false;  // tile is in the active workspace and on screen
    bool overview = false;     // rendered as an overview thumbnail
};
domain::VisibilityTier tierFor(const TierInputs&) noexcept;

// ---- controller lock (§14.6) -----------------------------------------------
struct LockTraits {
    bool sensitiveProfile = false;  // production / sensitive profile
    domain::PersistencePolicy persistence = domain::PersistencePolicy::MaintainWhileControllerLoggedIn;
};

struct LockDecision {
    bool keepTransport = false;
    bool disconnect = false;
    bool wipeSessionSecrets = false;
    // The following hold for EVERY policy while the controller is locked.
    bool suppressFrames = true;
    bool muteAudio = true;
    bool disableClipboard = true;
    bool disableInput = true;
    bool hideCachedPixels = true;
};
LockDecision onControllerLock(domain::ControllerLockPolicy, const LockTraits&) noexcept;

// ---- persistence (§14.2) ---------------------------------------------------
struct PersistenceContext {
    bool appRunning = true;
    bool controllerLoggedIn = true;
    bool controllerLocked = false;
    bool vaultUnlocked = true;
    bool endpointNeeded = false;  // referenced by an active/pinned workspace
    bool tileVisible = false;
    bool workspaceActive = false;
    bool userRequestedConnect = false;  // explicit user action this session
    bool userDisconnected = false;      // explicit disconnect latched until next explicit connect
};

struct PersistenceDecision {
    bool wantConnected = false;       // transport should be (or stay) up
    bool autoConnect = false;         // may start a connection without user action
    bool autoReconnect = false;       // reconnect after transient failure
    bool suppressWhenHidden = false;  // suppress output while not visible
    bool disconnectOnLock = false;
    std::string_view reason;
};
PersistenceDecision decidePersistence(domain::PersistencePolicy, const PersistenceContext&) noexcept;

// ---- freshness (§10.3) -----------------------------------------------------
enum class Freshness {
    Live,             // frames arriving, connected
    QuietLive,        // connected, no recent framebuffer change; still valid
    Suppressed,       // connected, output intentionally suppressed; cached frame + marker
    Reconnecting,     // cached frame, visibly dimmed/stale
    Offline,          // cached frame only if enabled, timestamp + strong overlay
    IdentityBlocked,  // no remote image accepted
    Shielded,         // pixels hidden: controller locked
    NoFrame,          // nothing to show yet (connecting, never received a frame)
};
std::string_view toString(Freshness) noexcept;

// Coarse class for consumers that only need live / stale / cached.
enum class FreshnessClass { Live, Stale, Cached, Hidden };
FreshnessClass classOf(Freshness) noexcept;

struct FreshnessInputs {
    SessionState state = SessionState::Offline;
    bool shielded = false;
    std::optional<Millis> lastFrameAt;  // monotonic time of the last decoded frame
    Millis now{0};
    Millis quietAfter{2000};             // no frame for this long while connected => QuietLive
    bool showCachedWhenOffline = false;  // user preference (§10.3 Offline)
};

struct FreshnessResult {
    Freshness freshness = Freshness::NoFrame;
    bool showPixels = false;     // any remote pixels (live or cached) may be drawn
    bool dim = false;            // draw dimmed / stale treatment
    bool showTimestamp = false;  // overlay must include frame age
    bool looksLive = false;      // may be presented without a stale marker
    Millis age{0};               // now - lastFrameAt (0 when unknown)
};
FreshnessResult classifyFreshness(const FreshnessInputs&) noexcept;

}  // namespace remotewm::session
