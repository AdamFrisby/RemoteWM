#include "remotewm/session/policy.h"

#include <gtest/gtest.h>

using namespace remotewm::session;
using remotewm::domain::ControllerLockPolicy;
using remotewm::domain::PersistencePolicy;
using remotewm::domain::VisibilityTier;
using S = SessionState;

TEST(FramePolicy, TierTable) {
    struct Row {
        VisibilityTier tier;
        FrameContext ctx;
        int fps;
        bool pixels, input, suppress;
    };
    const FrameContext def{};
    const FrameContext small{
        .protocolMaxFps = 60, .largeTile = false, .motionDemand = false, .supportsSuppressOutput = false};
    const FrameContext motion{
        .protocolMaxFps = 60, .largeTile = true, .motionDemand = true, .supportsSuppressOutput = false};
    const FrameContext slowProto{
        .protocolMaxFps = 15, .largeTile = true, .motionDemand = false, .supportsSuppressOutput = false};
    const FrameContext fastProto{
        .protocolMaxFps = 144, .largeTile = true, .motionDemand = false, .supportsSuppressOutput = true};
    const Row rows[] = {
        {VisibilityTier::Focused, def, 60, true, true, false},
        {VisibilityTier::Focused, fastProto, 60, true, true, false},  // local cap 60
        {VisibilityTier::Focused, slowProto, 15, true, true, false},
        {VisibilityTier::Visible, def, 20, true, false, false},
        {VisibilityTier::Visible, small, 10, true, false, false},
        {VisibilityTier::Visible, motion, 30, true, false, false},
        {VisibilityTier::Visible, slowProto, 15, true, false, false},
        {VisibilityTier::Thumbnail, def, 2, true, false, false},
        {VisibilityTier::HiddenPersistent, fastProto, 0, false, false, true},
        {VisibilityTier::HiddenPersistent, def, 0, false, false, false},
        {VisibilityTier::Shielded, fastProto, 0, false, false, true},
        {VisibilityTier::Disconnected, def, 0, true, false, false},
    };
    for (const auto& r : rows) {
        const auto p = framePolicyFor(r.tier, r.ctx);
        EXPECT_EQ(p.targetFps, r.fps) << toString(r.tier);
        EXPECT_EQ(p.showPixels, r.pixels) << toString(r.tier);
        EXPECT_EQ(p.inputPossible, r.input) << toString(r.tier);
        EXPECT_EQ(p.suppressOutput, r.suppress) << toString(r.tier);
    }
    // No suppress capability (VNC): stop update requests and refresh on reveal.
    auto hidden = framePolicyFor(VisibilityTier::HiddenPersistent, def);
    EXPECT_TRUE(hidden.stopUpdateRequests);
    EXPECT_TRUE(hidden.fullRefreshOnReveal);
    EXPECT_FALSE(hidden.audioAllowed);
    auto shielded = framePolicyFor(VisibilityTier::Shielded, def);
    EXPECT_FALSE(shielded.showPixels);
    EXPECT_FALSE(shielded.audioAllowed);
    EXPECT_FALSE(shielded.inputPossible);
    EXPECT_TRUE(framePolicyFor(VisibilityTier::Disconnected).staleLabel);
    EXPECT_TRUE(framePolicyFor(VisibilityTier::Visible).audioOnlyIfPinned);
    EXPECT_FALSE(framePolicyFor(VisibilityTier::Thumbnail).audioAllowed);
    // Only Focused ever permits input.
    for (auto t : {VisibilityTier::Visible, VisibilityTier::Thumbnail, VisibilityTier::HiddenPersistent,
                   VisibilityTier::Shielded, VisibilityTier::Disconnected})
        EXPECT_FALSE(framePolicyFor(t).inputPossible);
}

TEST(FramePolicy, TierFor) {
    EXPECT_EQ(tierFor({S::ConnectedFocused, false, true, false}), VisibilityTier::Focused);
    EXPECT_EQ(tierFor({S::ConnectedBackground, false, true, false}), VisibilityTier::Visible);
    EXPECT_EQ(tierFor({S::ConnectedBackground, false, true, true}), VisibilityTier::Thumbnail);
    EXPECT_EQ(tierFor({S::ConnectedBackground, false, false, false}), VisibilityTier::HiddenPersistent);
    EXPECT_EQ(tierFor({S::OutputSuppressed, false, true, false}), VisibilityTier::HiddenPersistent);
    EXPECT_EQ(tierFor({S::ConnectedFocused, true, true, false}), VisibilityTier::Shielded);  // lock wins
    EXPECT_EQ(tierFor({S::Reconnecting, true, true, false}), VisibilityTier::Disconnected);
    EXPECT_EQ(tierFor({S::Offline, false, true, false}), VisibilityTier::Disconnected);
    EXPECT_EQ(tierFor({S::Authenticating, false, true, false}), VisibilityTier::Disconnected);
}

TEST(ControllerLock, Policies) {
    const LockTraits ordinary{};
    const LockTraits sensitive{.sensitiveProfile = true,
                               .persistence = PersistencePolicy::MaintainWhileControllerLoggedIn};
    const LockTraits profileDisconnect{.sensitiveProfile = false,
                                       .persistence = PersistencePolicy::SensitiveDisconnectOnLock};
    struct Row {
        ControllerLockPolicy policy;
        LockTraits traits;
        bool disconnect;
    };
    const Row rows[] = {
        {ControllerLockPolicy::ShieldedPersistence, ordinary, false},
        {ControllerLockPolicy::ShieldedPersistence, sensitive, false},
        {ControllerLockPolicy::ShieldedPersistence, profileDisconnect, true},  // SES-010
        {ControllerLockPolicy::DisconnectSensitive, ordinary, false},
        {ControllerLockPolicy::DisconnectSensitive, sensitive, true},
        {ControllerLockPolicy::DisconnectSensitive, profileDisconnect, true},
        {ControllerLockPolicy::DisconnectAll, ordinary, true},
        {ControllerLockPolicy::DisconnectAll, sensitive, true},
    };
    for (const auto& r : rows) {
        const auto d = onControllerLock(r.policy, r.traits);
        EXPECT_EQ(d.disconnect, r.disconnect);
        EXPECT_EQ(d.keepTransport, !r.disconnect);
        EXPECT_EQ(d.wipeSessionSecrets, r.disconnect);
        // Shielding holds under every policy (SES-008/009).
        EXPECT_TRUE(d.suppressFrames);
        EXPECT_TRUE(d.muteAudio);
        EXPECT_TRUE(d.disableClipboard);
        EXPECT_TRUE(d.disableInput);
        EXPECT_TRUE(d.hideCachedPixels);
    }
}

TEST(Persistence, Policies) {
    PersistenceContext needed;
    needed.endpointNeeded = true;
    // Default policy: auto connect when needed, stay connected hidden, suppress, reconnect.
    auto d = decidePersistence(PersistencePolicy::MaintainWhileControllerLoggedIn, needed);
    EXPECT_TRUE(d.wantConnected);
    EXPECT_TRUE(d.autoConnect);
    EXPECT_TRUE(d.autoReconnect);
    EXPECT_TRUE(d.suppressWhenHidden);
    EXPECT_FALSE(d.disconnectOnLock);
    // Locked controller: shield, stay connected, but no new automatic connects.
    auto locked = needed;
    locked.controllerLocked = true;
    d = decidePersistence(PersistencePolicy::MaintainWhileControllerLoggedIn, locked);
    EXPECT_TRUE(d.wantConnected);
    EXPECT_FALSE(d.autoConnect);
    // Vault locked: no automatic connect (credentials unavailable).
    auto noVault = needed;
    noVault.vaultUnlocked = false;
    EXPECT_FALSE(decidePersistence(PersistencePolicy::MaintainWhileControllerLoggedIn, noVault).autoConnect);
    // Not needed -> not connected.
    EXPECT_FALSE(decidePersistence(PersistencePolicy::MaintainWhileControllerLoggedIn, {}).wantConnected);

    // Logout / exit / explicit disconnect end every policy.
    for (auto p : {PersistencePolicy::Manual, PersistencePolicy::WhileVisible, PersistencePolicy::WhileWorkspaceActive,
                   PersistencePolicy::MaintainWhileControllerLoggedIn, PersistencePolicy::AlwaysConnectedWhileAppRuns,
                   PersistencePolicy::SensitiveDisconnectOnLock, PersistencePolicy::NeverAutoConnect}) {
        auto c = needed;
        c.tileVisible = c.workspaceActive = c.userRequestedConnect = true;
        c.controllerLoggedIn = false;
        EXPECT_FALSE(decidePersistence(p, c).wantConnected);
        c.controllerLoggedIn = true;
        c.appRunning = false;
        EXPECT_FALSE(decidePersistence(p, c).wantConnected);
        c.appRunning = true;
        c.userDisconnected = true;
        EXPECT_FALSE(decidePersistence(p, c).wantConnected);
        EXPECT_FALSE(decidePersistence(p, c).autoConnect);
    }

    // Manual / NeverAutoConnect never auto connect.
    PersistenceContext all = needed;
    all.tileVisible = all.workspaceActive = true;
    EXPECT_FALSE(decidePersistence(PersistencePolicy::Manual, all).autoConnect);
    EXPECT_FALSE(decidePersistence(PersistencePolicy::Manual, all).wantConnected);
    EXPECT_FALSE(decidePersistence(PersistencePolicy::NeverAutoConnect, all).autoConnect);
    all.userRequestedConnect = true;
    EXPECT_TRUE(decidePersistence(PersistencePolicy::Manual, all).wantConnected);
    EXPECT_TRUE(decidePersistence(PersistencePolicy::Manual, all).autoReconnect);
    EXPECT_TRUE(decidePersistence(PersistencePolicy::NeverAutoConnect, all).wantConnected);
    EXPECT_FALSE(decidePersistence(PersistencePolicy::NeverAutoConnect, all).autoReconnect);

    PersistenceContext visible;
    visible.tileVisible = true;
    EXPECT_TRUE(decidePersistence(PersistencePolicy::WhileVisible, visible).wantConnected);
    EXPECT_FALSE(decidePersistence(PersistencePolicy::WhileVisible, {}).wantConnected);
    EXPECT_FALSE(decidePersistence(PersistencePolicy::WhileWorkspaceActive, visible).wantConnected);
    visible.workspaceActive = true;
    EXPECT_TRUE(decidePersistence(PersistencePolicy::WhileWorkspaceActive, visible).autoConnect);
    EXPECT_TRUE(decidePersistence(PersistencePolicy::AlwaysConnectedWhileAppRuns, {}).wantConnected);

    d = decidePersistence(PersistencePolicy::SensitiveDisconnectOnLock, needed);
    EXPECT_TRUE(d.wantConnected);
    EXPECT_TRUE(d.disconnectOnLock);
    d = decidePersistence(PersistencePolicy::SensitiveDisconnectOnLock, locked);
    EXPECT_FALSE(d.wantConnected);
    EXPECT_FALSE(d.autoConnect);
    EXPECT_FALSE(d.autoReconnect);
}

TEST(Freshness, Classification) {
    FreshnessInputs in;
    in.state = S::ConnectedFocused;
    in.now = Millis{10000};
    in.lastFrameAt = Millis{9900};
    auto r = classifyFreshness(in);
    EXPECT_EQ(r.freshness, Freshness::Live);
    EXPECT_TRUE(r.showPixels);
    EXPECT_TRUE(r.looksLive);
    EXPECT_EQ(r.age.count(), 100);
    EXPECT_EQ(classOf(r.freshness), FreshnessClass::Live);

    in.lastFrameAt = Millis{1000};  // quiet: still valid, not stale
    r = classifyFreshness(in);
    EXPECT_EQ(r.freshness, Freshness::QuietLive);
    EXPECT_TRUE(r.looksLive);
    EXPECT_FALSE(r.dim);

    in.state = S::OutputSuppressed;
    r = classifyFreshness(in);
    EXPECT_EQ(r.freshness, Freshness::Suppressed);
    EXPECT_TRUE(r.showPixels);
    EXPECT_FALSE(r.looksLive);
    EXPECT_EQ(classOf(r.freshness), FreshnessClass::Stale);

    in.state = S::Reconnecting;
    r = classifyFreshness(in);
    EXPECT_EQ(r.freshness, Freshness::Reconnecting);
    EXPECT_TRUE(r.dim);
    EXPECT_TRUE(r.showTimestamp);
    EXPECT_FALSE(r.looksLive);

    in.state = S::Offline;
    r = classifyFreshness(in);
    EXPECT_EQ(r.freshness, Freshness::Offline);
    EXPECT_FALSE(r.showPixels);  // cached frame only if the user enabled it
    EXPECT_EQ(classOf(r.freshness), FreshnessClass::Cached);
    in.showCachedWhenOffline = true;
    r = classifyFreshness(in);
    EXPECT_TRUE(r.showPixels);
    EXPECT_TRUE(r.dim);
    EXPECT_TRUE(r.showTimestamp);
    EXPECT_FALSE(r.looksLive);

    in.state = S::IdentityBlocked;
    r = classifyFreshness(in);
    EXPECT_EQ(r.freshness, Freshness::IdentityBlocked);
    EXPECT_FALSE(r.showPixels);
    EXPECT_EQ(classOf(r.freshness), FreshnessClass::Hidden);

    in.state = S::ConnectedFocused;
    in.lastFrameAt.reset();
    EXPECT_EQ(classifyFreshness(in).freshness, Freshness::NoFrame);
    EXPECT_FALSE(classifyFreshness(in).showPixels);

    // A disconnected session never looks live, and shield hides pixels in every state.
    for (int s = 0; s < kSessionStateCount; ++s) {
        FreshnessInputs x;
        x.state = static_cast<S>(s);
        x.now = Millis{5000};
        x.lastFrameAt = Millis{4999};
        x.showCachedWhenOffline = true;
        const bool live = x.state == S::ConnectedFocused || x.state == S::ConnectedBackground;
        EXPECT_EQ(classifyFreshness(x).looksLive, live) << toString(x.state);
        x.shielded = true;
        auto sh = classifyFreshness(x);
        EXPECT_EQ(sh.freshness, Freshness::Shielded);
        EXPECT_FALSE(sh.showPixels);
        EXPECT_FALSE(sh.looksLive);
    }
    EXPECT_EQ(toString(Freshness::QuietLive), "quiet_live");
}
