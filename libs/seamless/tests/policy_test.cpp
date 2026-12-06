#include "remotewm/seamless/policy.h"

#include <gtest/gtest.h>

using namespace remotewm::seamless;

namespace {
SeamlessCapabilities fullCaps() {
    return SeamlessCapabilities::fromAgent(
        SeamlessMode::RegionCarved, {"window_list", "focus", "raise", "close", "move_resize", "minimise", "occlusion"},
        "test");
}
WindowState remote(bool focused, bool occluded = false) {
    WindowState s;
    s.focused = focused;
    s.occluded = occluded;
    return s;
}
}  // namespace

TEST(Policy, FocusAndRaiseBeforeInputIsForwarded) {
    GesturePolicy p(42, fullCaps());
    auto out = p.onLocalInput(0);  // click on an unfocused local window
    EXPECT_EQ(out.input, InputDecision::Hold);
    ASSERT_EQ(out.requests.size(), 2u);
    EXPECT_EQ(out.requests[0].kind, Request::Kind::Focus);
    EXPECT_EQ(out.requests[1].kind, Request::Kind::Raise);
    EXPECT_EQ(out.requests[0].window, 42u);
    EXPECT_NE(out.requests[0].req, out.requests[1].req);
    EXPECT_EQ(p.state(), GesturePolicy::State::FocusPending);

    out = p.onLocalInput(10);  // still pending: held, no duplicate requests
    EXPECT_EQ(out.input, InputDecision::Hold);
    EXPECT_TRUE(out.requests.empty());

    p.onRemoteState(remote(true, /*occluded=*/true));  // focused but still covered: not ready
    EXPECT_EQ(p.onLocalInput(20).input, InputDecision::Hold);
    p.onRemoteState(remote(true));
    EXPECT_EQ(p.state(), GesturePolicy::State::Focused);
    out = p.onLocalInput(30);
    EXPECT_EQ(out.input, InputDecision::Forward);
    EXPECT_TRUE(out.requests.empty());
}

TEST(Policy, RemoteFocusLossOrOcclusionBlocksInputAgain) {
    GesturePolicy p(1, fullCaps());
    p.onLocalFocusIn(0);
    p.onRemoteState(remote(true));
    ASSERT_EQ(p.onLocalInput(1).input, InputDecision::Forward);
    p.onRemoteState(remote(true, true));  // a remote dialog popped up on top
    auto out = p.onLocalInput(2);
    EXPECT_EQ(out.input, InputDecision::Hold);
    EXPECT_EQ(out.requests.size(), 2u);
    p.onRemoteState(remote(false));
    EXPECT_NE(p.onLocalInput(3).input, InputDecision::Forward);
}

TEST(Policy, AlreadyFocusedRemotelyNeedsNoRequest) {
    GesturePolicy p(1, fullCaps());
    p.onRemoteState(remote(true));
    EXPECT_TRUE(p.onLocalFocusIn(0).requests.empty());
    EXPECT_EQ(p.onLocalInput(1).input, InputDecision::Forward);
    p.onLocalFocusOut();
    EXPECT_EQ(p.state(), GesturePolicy::State::Unfocused);
}

TEST(Policy, FocusTimeoutAndRefusal) {
    GesturePolicy p(1, fullCaps());
    auto out = p.onLocalFocusIn(100);
    ASSERT_FALSE(out.requests.empty());
    EXPECT_EQ(p.onTick(1000).effect, LocalEffect::None);
    EXPECT_EQ(p.onTick(1600).effect, LocalEffect::NotifyFocusFailed);
    EXPECT_EQ(p.state(), GesturePolicy::State::Unfocused);

    out = p.onLocalFocusIn(2000);
    RequestResult refused{out.requests[0].req, false, "not_found"};
    EXPECT_EQ(p.onRequestResult(refused).effect, LocalEffect::NotifyFocusFailed);
    EXPECT_EQ(p.state(), GesturePolicy::State::Unfocused);
}

TEST(Policy, CloseIsPoliteNeverEscalatesAndWaitsForRemoteRemoval) {
    GesturePolicy p(7, fullCaps());
    auto out = p.onLocalClose(0);
    ASSERT_EQ(out.requests.size(), 1u);
    EXPECT_EQ(out.requests[0].kind, Request::Kind::Close);
    EXPECT_EQ(out.effect, LocalEffect::None);  // local window stays until the remote one is really gone
    EXPECT_TRUE(p.closePending());
    EXPECT_EQ(p.onTick(4000).effect, LocalEffect::None);
    EXPECT_EQ(p.onTick(5000).effect, LocalEffect::NotifyCloseUnresponsive);
    EXPECT_EQ(p.onTick(6000).effect, LocalEffect::None);  // reported once
    for (int i = 0; i < 20; ++i) {                        // user hammers the close button: still only polite closes
        out = p.onLocalClose(7000 + i);
        ASSERT_EQ(out.requests.size(), 1u);
        EXPECT_EQ(out.requests[0].kind, Request::Kind::Close);
    }
    EXPECT_EQ(p.closeAttempts(), 21u);
    EXPECT_EQ(p.onRemoteRemoved().effect, LocalEffect::DestroyLocalWindow);
    EXPECT_EQ(p.state(), GesturePolicy::State::Gone);
    EXPECT_TRUE(p.onLocalInput(9000).requests.empty());
    EXPECT_EQ(p.onLocalInput(9000).input, InputDecision::Drop);
    EXPECT_TRUE(p.onLocalMoveResizeFinished({0, 0, 10, 10}).requests.empty());
}

TEST(Policy, MoveResizeAndMinimise) {
    GesturePolicy p(7, fullCaps());
    auto out = p.onLocalMoveResizeFinished({10, 20, 300, 200});
    ASSERT_EQ(out.requests.size(), 1u);
    EXPECT_EQ(out.requests[0].kind, Request::Kind::MoveResize);
    EXPECT_EQ(out.requests[0].rect, (Rect{10, 20, 300, 200}));
    EXPECT_EQ(p.onRequestResult({out.requests[0].req, false, "refused"}).effect, LocalEffect::RevertGeometry);
    EXPECT_EQ(p.onLocalMoveResizeFinished({0, 0, 0, 0}).effect, LocalEffect::RevertGeometry);
    out = p.onLocalMinimise();
    ASSERT_EQ(out.requests.size(), 1u);
    EXPECT_EQ(out.requests[0].kind, Request::Kind::Minimise);
}

TEST(Policy, UnsupportedCapabilitiesNeverFakeSuccess) {
    auto caps = SeamlessCapabilities::fromAgent(SeamlessMode::RegionCarved, {"window_list"}, "listing-only");
    GesturePolicy p(7, caps);
    auto out = p.onLocalInput(0);
    EXPECT_EQ(out.input, InputDecision::Drop);
    EXPECT_TRUE(out.requests.empty());
    EXPECT_EQ(out.effect, LocalEffect::NotifyUnsupported);
    EXPECT_EQ(p.onLocalClose(0).effect, LocalEffect::NotifyUnsupported);
    EXPECT_FALSE(p.closePending());
    EXPECT_EQ(p.onLocalMoveResizeFinished({0, 0, 5, 5}).effect, LocalEffect::RevertGeometry);
    EXPECT_EQ(p.onLocalMinimise().effect, LocalEffect::NotifyUnsupported);
}

TEST(Policy, ViewOnlySendsNothing) {
    PolicyOptions o;
    o.viewOnly = true;
    GesturePolicy p(7, fullCaps(), o);
    p.onRemoteState(remote(true));
    EXPECT_EQ(p.onLocalInput(0).input, InputDecision::Drop);
    EXPECT_TRUE(p.onLocalFocusIn(0).requests.empty());
    EXPECT_TRUE(p.onLocalClose(0).requests.empty());
    EXPECT_TRUE(p.onLocalMinimise().requests.empty());
}

TEST(Capabilities, HonestDowngrades) {
    auto none = SeamlessCapabilities::unsupported("no agent");
    EXPECT_EQ(none.mode, SeamlessMode::Unsupported);
    EXPECT_FALSE(none.supports(SeamlessAction::Focus));
    auto st = none.require(SeamlessAction::Close);
    ASSERT_FALSE(st);
    EXPECT_EQ(st.error().code, remotewm::ErrorCode::Unsupported);

    auto pw =
        SeamlessCapabilities::fromAgent(SeamlessMode::PerWindowCapture, {"window_list", "per_window_pixels"}, "a");
    EXPECT_EQ(pw.mode, SeamlessMode::RegionCarved);  // controller cannot consume per-window streams yet
    EXPECT_FALSE(pw.perWindowPixels);
    EXPECT_FALSE(pw.limits.empty());
    EXPECT_EQ(pw.provenance, Provenance::AgentReported);
    auto pw2 = SeamlessCapabilities::fromAgent(SeamlessMode::PerWindowCapture, {"window_list", "per_window_pixels"},
                                               "a", true);
    EXPECT_EQ(pw2.mode, SeamlessMode::PerWindowCapture);
    auto rail = SeamlessCapabilities::fromAgent(SeamlessMode::RailNative, {"window_list"}, "liar");
    EXPECT_EQ(rail.mode, SeamlessMode::RegionCarved);
    auto nolist = SeamlessCapabilities::fromAgent(SeamlessMode::RegionCarved, {"focus", "close"}, "a");
    EXPECT_EQ(nolist.mode, SeamlessMode::Unsupported);
    EXPECT_FALSE(nolist.supports(SeamlessAction::Close));
}
