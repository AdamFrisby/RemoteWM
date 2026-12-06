#include <gtest/gtest.h>

#include "remotewm/audio/policy.h"

using namespace remotewm;
using namespace remotewm::audio;

namespace {
struct Fixture : ::testing::Test {
    AudioPolicyCoordinator c;
    SessionId rdpA = SessionId::generate(), rdpB = SessionId::generate(), vnc = SessionId::generate();
    void SetUp() override {
        c.addSession(rdpA, SessionAudioCapability::rdp(true));
        c.addSession(rdpB, SessionAudioCapability::rdp());
        c.addSession(vnc, SessionAudioCapability::vnc());
    }
    AudioAction act(SessionId s) const { return c.directive(s)->action; }
    AudioReason why(SessionId s) const { return c.directive(s)->reason; }
};
}  // namespace

TEST_F(Fixture, AUD001_DefaultIsFollowFocus) {
    EXPECT_EQ(c.mode(), AudioMode::FollowFocus);
    EXPECT_EQ(act(rdpA), AudioAction::Mute);  // nothing focused yet
    c.setFocus(rdpA);
    EXPECT_EQ(act(rdpA), AudioAction::Play);
    EXPECT_EQ(why(rdpA), AudioReason::Focused);
    EXPECT_FLOAT_EQ(c.directive(rdpA)->volume, 1.0f);
}

TEST_F(Fixture, Epic28_AudioMovesAmongTwoRdpEndpoints) {
    c.setFocus(rdpA);
    auto changed = c.setFocus(rdpB);
    ASSERT_EQ(changed.size(), 2u);  // exactly the two RDP sessions change
    EXPECT_EQ(act(rdpA), AudioAction::Mute);
    EXPECT_EQ(why(rdpA), AudioReason::Background);  // AUD-002
    EXPECT_EQ(act(rdpB), AudioAction::Play);
    changed = c.setFocus(rdpA);
    EXPECT_EQ(changed.size(), 2u);
    EXPECT_EQ(act(rdpA), AudioAction::Play);
    EXPECT_EQ(act(rdpB), AudioAction::Mute);
    EXPECT_TRUE(c.setFocus(rdpA).empty());  // no spurious directives
}

TEST_F(Fixture, Epic28_AUD004_VncShowsUnsupported) {
    c.setFocus(vnc);
    auto d = *c.directive(vnc);
    EXPECT_EQ(d.action, AudioAction::Unavailable);
    EXPECT_EQ(d.reason, AudioReason::Unsupported);
    EXPECT_EQ(d.support, AudioSupport::Unsupported);
    EXPECT_EQ(d.detail, "Audio unavailable in this connection mode.");
    EXPECT_FLOAT_EQ(d.volume, 0.0f);
    c.setPinned(vnc, true);
    c.setMode(AudioMode::Mix);
    c.setMixed(vnc, true);
    EXPECT_EQ(act(vnc), AudioAction::Unavailable);  // never faked as playing
    // focusing a VNC session does not leave the previous RDP session playing
    EXPECT_EQ(act(rdpA), AudioAction::Mute);
}

TEST_F(Fixture, AUD002_PinnedBackgroundKeepsPlaying) {
    c.setFocus(rdpA);
    c.setPinned(rdpB, true);
    EXPECT_EQ(act(rdpB), AudioAction::Play);
    EXPECT_EQ(why(rdpB), AudioReason::Pinned);
    EXPECT_TRUE(c.directive(rdpB)->pinned);
    c.setPinned(rdpB, false);
    EXPECT_EQ(act(rdpB), AudioAction::Mute);
}

TEST_F(Fixture, PolicyTable) {
    struct Row {
        AudioMode mode;
        bool focusA, pinA, mixA, mutedA, locked;
        AudioAction expect;
        AudioReason reason;
    };
    const Row rows[] = {
        {AudioMode::FollowFocus, true, false, false, false, false, AudioAction::Play, AudioReason::Focused},
        {AudioMode::FollowFocus, false, false, false, false, false, AudioAction::Mute, AudioReason::Background},
        {AudioMode::FollowFocus, false, true, false, false, false, AudioAction::Play, AudioReason::Pinned},
        {AudioMode::FollowFocus, false, false, true, false, false, AudioAction::Mute, AudioReason::Background},
        {AudioMode::FollowFocus, true, false, false, true, false, AudioAction::Mute, AudioReason::UserMuted},
        {AudioMode::FollowFocus, true, true, false, false, true, AudioAction::Mute, AudioReason::ControllerLocked},
        {AudioMode::Mix, false, false, true, false, false, AudioAction::Play, AudioReason::Mixed},
        {AudioMode::Mix, true, false, false, false, false, AudioAction::Mute, AudioReason::Background},
        {AudioMode::Mix, false, true, false, false, false, AudioAction::Play, AudioReason::Pinned},
        {AudioMode::Mix, false, false, true, false, true, AudioAction::Mute, AudioReason::ControllerLocked},
        {AudioMode::MuteAll, true, true, true, false, false, AudioAction::Mute, AudioReason::MuteAll},
    };
    int i = 0;
    for (const auto& r : rows) {
        AudioPolicyCoordinator p;
        SessionId a = SessionId::generate(), b = SessionId::generate();
        p.addSession(a, SessionAudioCapability::rdp());
        p.addSession(b, SessionAudioCapability::rdp());
        p.setMode(r.mode);
        p.setFocus(r.focusA ? a : b);
        p.setPinned(a, r.pinA);
        p.setMixed(a, r.mixA);
        p.setSessionMuted(a, r.mutedA);
        p.setControllerLocked(r.locked);
        EXPECT_EQ(p.directive(a)->action, r.expect) << "row " << i;
        EXPECT_EQ(p.directive(a)->reason, r.reason) << "row " << i;
        ++i;
    }
}

TEST_F(Fixture, AUD003_ControllerLockMutesEverythingAndUnlockRestores) {
    c.setFocus(rdpA);
    c.setPinned(rdpB, true);
    auto changed = c.setControllerLocked(true);
    EXPECT_EQ(changed.size(), 2u);
    for (const auto& d : c.directives()) {
        EXPECT_NE(d.action, AudioAction::Play);
        EXPECT_FLOAT_EQ(d.volume, 0.0f);
    }
    EXPECT_EQ(why(rdpA), AudioReason::ControllerLocked);
    c.setFocus(rdpB);  // focus changes while locked still play nothing
    EXPECT_EQ(act(rdpB), AudioAction::Mute);
    c.setControllerLocked(false);
    EXPECT_EQ(act(rdpB), AudioAction::Play);
    EXPECT_EQ(act(rdpA), AudioAction::Mute);
}

TEST_F(Fixture, MixModeAndGainAndDuck) {
    c.setMode(AudioMode::Mix);
    c.setMixed(rdpA, true);
    c.setMixed(rdpB, true);
    c.setSessionGain(rdpB, 0.25f);
    EXPECT_EQ(act(rdpA), AudioAction::Play);
    EXPECT_FLOAT_EQ(c.directive(rdpB)->volume, 0.25f);
    c.setSessionGain(rdpB, 7.0f);
    EXPECT_FLOAT_EQ(c.directive(rdpB)->volume, 1.0f);
    c.setMode(AudioMode::FollowFocus);
    c.setFocus(rdpA);
    c.setDuckBackground(0.2f);
    EXPECT_EQ(why(rdpB), AudioReason::Ducked);
    EXPECT_FLOAT_EQ(c.directive(rdpB)->volume, 0.2f);
    EXPECT_EQ(act(vnc), AudioAction::Unavailable);
    c.setMode(AudioMode::MuteAll);
    EXPECT_EQ(act(rdpA), AudioAction::Mute);
    EXPECT_EQ(act(rdpB), AudioAction::Mute);
}

TEST_F(Fixture, AUD005_MicrophoneOffUnlessExplicit) {
    c.setFocus(rdpA);
    for (const auto& d : c.directives())
        EXPECT_FALSE(d.microphoneEnabled);
    EXPECT_FALSE(c.anyMicrophoneActive());
    EXPECT_EQ(c.enableMicrophone(rdpA, false).error().code, ErrorCode::PermissionDenied);
    EXPECT_EQ(c.enableMicrophone(rdpA, true, false).error().code, ErrorCode::PermissionDenied);
    EXPECT_EQ(c.enableMicrophone(rdpB, true).error().code, ErrorCode::Unsupported);
    EXPECT_EQ(c.enableMicrophone(vnc, true).error().code, ErrorCode::Unsupported);
    ASSERT_TRUE(c.enableMicrophone(rdpA, true));
    EXPECT_TRUE(c.directive(rdpA)->microphoneEnabled);
    EXPECT_TRUE(c.anyMicrophoneActive());
    c.setFocus(rdpB);  // mic does not follow focus
    EXPECT_FALSE(c.directive(rdpB)->microphoneEnabled);
    c.setControllerLocked(true);
    EXPECT_FALSE(c.anyMicrophoneActive());
    EXPECT_EQ(c.enableMicrophone(rdpA, true).error().code, ErrorCode::Locked);
    c.setControllerLocked(false);
    EXPECT_FALSE(c.directive(rdpA)->microphoneEnabled);  // not re-enabled automatically
}

TEST_F(Fixture, RemoveAndReconnect) {
    c.setFocus(rdpA);
    c.removeSession(rdpA);
    EXPECT_FALSE(c.directive(rdpA));
    EXPECT_FALSE(c.focus());
    c.updateCapability(rdpB, SessionAudioCapability::vnc());
    c.setFocus(rdpB);
    EXPECT_EQ(act(rdpB), AudioAction::Unavailable);
    c.updateCapability(rdpB, SessionAudioCapability::rdp());
    EXPECT_EQ(act(rdpB), AudioAction::Play);
}
