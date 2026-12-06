#include "remotewm/session/state_machine.h"

#include <gtest/gtest.h>

#include <map>
#include <utility>
#include <vector>

using namespace remotewm;
using namespace remotewm::session;
using S = SessionState;
using E = SessionEvent;

namespace {
struct Edge {
    S from;
    E event;
    S to;
};
// Independent transcription of the §14.1 mermaid diagram.
const std::vector<Edge> kDiagram = {
    {S::Offline, E::WakeRequested, S::Waking},
    {S::Waking, E::WakePacketSent, S::Probing},
    {S::Offline, E::ConnectRequested, S::Probing},
    {S::Probing, E::EndpointReachable, S::Authenticating},
    {S::Probing, E::ProbeTimeout, S::Offline},
    {S::Authenticating, E::CredentialsAccepted, S::Connecting},
    {S::Authenticating, E::AuthNeeded, S::AuthRequired},
    {S::Authenticating, E::IdentityMismatch, S::IdentityBlocked},
    {S::Connecting, E::ReadyFocused, S::ConnectedFocused},
    {S::Connecting, E::ReadyBackground, S::ConnectedBackground},
    {S::ConnectedFocused, E::FocusLeft, S::ConnectedBackground},
    {S::ConnectedBackground, E::FocusEntered, S::ConnectedFocused},
    {S::ConnectedBackground, E::OutputSuppress, S::OutputSuppressed},
    {S::OutputSuppressed, E::OutputResume, S::ConnectedBackground},
    {S::ConnectedFocused, E::TransportLost, S::Reconnecting},
    {S::ConnectedBackground, E::TransportLost, S::Reconnecting},
    {S::OutputSuppressed, E::TransportLost, S::Reconnecting},
    {S::Reconnecting, E::EndpointReachable, S::Authenticating},
    {S::Reconnecting, E::ReconnectExhausted, S::Offline},
    {S::AuthRequired, E::UserResolvedAuth, S::Authenticating},
    {S::IdentityBlocked, E::UserAcceptedIdentity, S::Authenticating},
    {S::ConnectedFocused, E::DisconnectRequested, S::Disconnecting},
    {S::ConnectedBackground, E::DisconnectRequested, S::Disconnecting},
    {S::OutputSuppressed, E::DisconnectRequested, S::Disconnecting},
    {S::Disconnecting, E::Disconnected, S::Offline},
};

SessionStateMachine at(S s, bool shielded = false) {
    return SessionStateMachine(s, shielded);
}
bool flagOnly(E e) {
    return e == E::Shield || e == E::Unshield || e == E::Degraded || e == E::Recovered;
}
}  // namespace

TEST(SessionStateMachine, DiagramEdgesMatchTableExactly) {
    std::map<std::pair<S, E>, S> diagramRows;
    for (const auto& t : transitionTable())
        if (t.diagram)
            diagramRows[{t.from, t.event}] = t.to;
    EXPECT_EQ(diagramRows.size(), kDiagram.size());
    for (const auto& e : kDiagram) {
        auto it = diagramRows.find({e.from, e.event});
        ASSERT_NE(it, diagramRows.end()) << toString(e.from) << " + " << toString(e.event);
        EXPECT_EQ(it->second, e.to);
        auto m = at(e.from);
        auto r = m.apply(e.event);
        ASSERT_TRUE(r) << toString(e.from) << " + " << toString(e.event);
        EXPECT_EQ(r->from, e.from);
        EXPECT_EQ(r->to, e.to);
        EXPECT_EQ(m.state(), e.to);
    }
}

TEST(SessionStateMachine, TableIsDeterministicAndEverythingElseRejected) {
    std::map<std::pair<S, E>, S> table;
    for (const auto& t : transitionTable()) {
        EXPECT_TRUE(table.emplace(std::make_pair(t.from, t.event), t.to).second)
            << "duplicate row " << toString(t.from) << " + " << toString(t.event);
        EXPECT_NE(t.from, t.to);
        // Supplementary edges only ever reduce privilege.
        if (!t.diagram) {
            EXPECT_TRUE(t.to == S::Offline || t.to == S::Reconnecting);
        }
    }
    int rejected = 0;
    for (int s = 0; s < kSessionStateCount; ++s) {
        for (int e = 0; e < kSessionEventCount; ++e) {
            const auto state = static_cast<S>(s);
            const auto event = static_cast<E>(e);
            if (flagOnly(event))
                continue;
            auto m = at(state);
            const auto gen = m.generation();
            auto r = m.apply(event);
            auto it = table.find({state, event});
            if (it != table.end()) {
                ASSERT_TRUE(r);
                EXPECT_EQ(m.state(), it->second);
                EXPECT_TRUE(at(state).canApply(event));
            } else {
                ++rejected;
                ASSERT_FALSE(r) << toString(state) << " + " << toString(event);
                EXPECT_EQ(r.error().code, ErrorCode::InvalidArgument);
                EXPECT_EQ(m.state(), state);  // unchanged
                EXPECT_EQ(m.generation(), gen);
                EXPECT_FALSE(at(state).canApply(event));
                EXPECT_FALSE(nextState(state, event));
            }
        }
    }
    EXPECT_GT(rejected, 150);
}

TEST(SessionStateMachine, NoShortcutsAroundAuthOrIdentity) {
    // Nothing reaches a connected state except through Connecting.
    for (const auto& t : transitionTable())
        if (isConnected(t.to) && !isConnected(t.from)) {
            EXPECT_EQ(t.from, S::Connecting);
        }
    // Connecting is only reachable from Authenticating with accepted credentials.
    for (const auto& t : transitionTable())
        if (t.to == S::Connecting) {
            EXPECT_EQ(t.from, S::Authenticating);
            EXPECT_EQ(t.event, E::CredentialsAccepted);
        }
    // IdentityBlocked leaves only by explicit user acceptance or going Offline.
    for (const auto& t : transitionTable())
        if (t.from == S::IdentityBlocked) {
            EXPECT_TRUE(t.event == E::UserAcceptedIdentity || t.to == S::Offline);
        }
    EXPECT_FALSE(at(S::IdentityBlocked).apply(E::CredentialsAccepted));
    EXPECT_FALSE(at(S::IdentityBlocked).apply(E::EndpointReachable));
    EXPECT_FALSE(at(S::AuthRequired).apply(E::CredentialsAccepted));
    EXPECT_FALSE(at(S::Offline).apply(E::ReadyFocused));
    EXPECT_FALSE(at(S::Reconnecting).apply(E::ReadyFocused));
}

TEST(SessionStateMachine, InputEligibilityFailsClosed) {
    for (int s = 0; s < kSessionStateCount; ++s) {
        const auto state = static_cast<S>(s);
        EXPECT_EQ(at(state).inputAllowed(), state == S::ConnectedFocused) << toString(state);
        EXPECT_FALSE(at(state, true).inputAllowed()) << toString(state);
        EXPECT_FALSE(at(state, true).pixelsVisible());
        EXPECT_EQ(inputAllowed(state, false), state == S::ConnectedFocused);
    }
}

TEST(SessionStateMachine, ShieldIsOrthogonalAndAlwaysAccepted) {
    for (int s = 0; s < kSessionStateCount; ++s) {
        auto m = at(static_cast<S>(s));
        auto r = m.apply(E::Shield);
        ASSERT_TRUE(r);
        EXPECT_FALSE(r->stateChanged);
        EXPECT_TRUE(m.shielded());
        EXPECT_FALSE(m.inputAllowed());
    }
    auto m = at(S::ConnectedFocused);
    ASSERT_TRUE(m.apply(E::Shield));
    EXPECT_EQ(m.impliedTier(), domain::VisibilityTier::Shielded);
    // Transport events still flow while shielded; shield survives them.
    ASSERT_TRUE(m.apply(E::TransportLost));
    ASSERT_TRUE(m.apply(E::EndpointReachable));
    ASSERT_TRUE(m.apply(E::CredentialsAccepted));
    ASSERT_TRUE(m.apply(E::ReadyFocused));
    EXPECT_EQ(m.state(), S::ConnectedFocused);
    EXPECT_TRUE(m.shielded());
    EXPECT_FALSE(m.inputAllowed());  // ready but locked: no input
    ASSERT_TRUE(m.apply(E::Unshield));
    EXPECT_TRUE(m.inputAllowed());
    EXPECT_EQ(m.impliedTier(), domain::VisibilityTier::Focused);
}

TEST(SessionStateMachine, FullLifecycleWithObserverAndDegraded) {
    SessionStateMachine m;
    std::vector<std::pair<S, S>> seen;
    m.setObserver([&](S from, E, S to) { seen.emplace_back(from, to); });
    for (E e :
         {E::WakeRequested, E::WakePacketSent, E::EndpointReachable, E::AuthNeeded, E::UserResolvedAuth,
          E::IdentityMismatch, E::UserAcceptedIdentity, E::CredentialsAccepted, E::ReadyBackground, E::FocusEntered})
        ASSERT_TRUE(m.apply(e)) << toString(e);
    EXPECT_EQ(m.state(), S::ConnectedFocused);
    EXPECT_EQ(seen.size(), 10u);
    EXPECT_EQ(statusFor(m.state()), domain::EndpointStatus::Live);

    ASSERT_TRUE(m.apply(E::Degraded));
    EXPECT_TRUE(m.degraded());
    EXPECT_TRUE(m.inputAllowed());  // degraded quality does not revoke input
    ASSERT_TRUE(m.apply(E::WorkerCrashed));
    EXPECT_EQ(m.state(), S::Reconnecting);
    EXPECT_FALSE(m.degraded());
    EXPECT_FALSE(m.inputAllowed());
    EXPECT_FALSE(m.apply(E::Degraded));  // not connected
    EXPECT_EQ(m.impliedTier(), domain::VisibilityTier::Disconnected);
    ASSERT_TRUE(m.apply(E::DisconnectRequested));
    EXPECT_EQ(m.state(), S::Offline);

    EXPECT_EQ(statusFor(S::IdentityBlocked), domain::EndpointStatus::IdentityChanged);
    EXPECT_EQ(statusFor(S::OutputSuppressed), domain::EndpointStatus::OutputPaused);
    EXPECT_EQ(at(S::OutputSuppressed).impliedTier(), domain::VisibilityTier::HiddenPersistent);
    EXPECT_EQ(toString(S::AuthRequired), "AuthRequired");
}
