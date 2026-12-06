#include <gtest/gtest.h>

#include "remotewm/projection/fake_provider.h"
#include "remotewm/projection/manager.h"
#include "remotewm/projection/platform_stubs.h"

using namespace remotewm;
using namespace remotewm::projection;
using enum remotewm::projection::ProjectionState;
using Mode = DesktopProjectionMode;

// ---------- state machine (§8.13) ----------

TEST(ProjectionStateMachine, DiagramEdgesExactlyAsDrawn) {
    const std::pair<ProjectionState, ProjectionState> diagram[] = {
        {Unavailable, PermissionRequired},
        {PermissionRequired, Ready},
        {Ready, Starting},
        {Starting, Live},
        {Ready, ProjectionState::Error},
        {Ready, Unbound},
        {Starting, ProjectionState::Error},
        {Starting, Unbound},
        {Live, Suspended},
        {Live, Stale},
        {Live, PermissionRequired},
        {Live, Unbound},
        {Live, Stopped},
    };
    std::size_t flagged = 0;
    for (const auto& t : projectionTransitions())
        flagged += t.diagram ? 1 : 0;
    EXPECT_EQ(flagged, std::size(diagram));
    for (const auto& [from, to] : diagram) {
        bool found = false;
        for (const auto& t : projectionTransitions())
            found |= t.from == from && t.to == to && t.diagram;
        EXPECT_TRUE(found) << toString(from) << " -> " << toString(to);
    }
}

TEST(ProjectionStateMachine, ForbiddenTransitionsTable) {
    const std::pair<ProjectionState, ProjectionState> forbidden[] = {
        {Unavailable, Live},
        {Unavailable, Starting},
        {PermissionRequired, Live},
        {PermissionRequired, Starting},
        {Ready, Live},  // must pass through Starting (fresh frame)
        {Unbound, Live},
        {Unbound, Starting},  // never silently recover an unbound source
        {Stale, Live},
        {Stale, Starting},  // reconnect must revalidate first
        {Stopped, Live},
        {Stopped, Starting},
        {ProjectionState::Error, Live},
        {ProjectionState::Error, Starting},
        {ReadyButInactive, Live},  // explicit activation goes through Starting
        {Live, Ready},
        {Live, Starting},
        {Live, Unavailable},
        {Suspended, Starting},
        {Suspended, Ready},
    };
    for (const auto& [from, to] : forbidden)
        EXPECT_FALSE(canTransition(from, to)) << toString(from) << " -> " << toString(to);
    for (std::size_t i = 0; i < kProjectionStateCount; ++i) {
        const auto s = static_cast<ProjectionState>(i);
        EXPECT_FALSE(canTransition(s, s));
        EXPECT_EQ(showsLivePixels(s), s == Live);
        EXPECT_EQ(acceptsInput(s), s == Live);
    }
}

TEST(ProjectionStateMachine, WalkHappyPathAndRejectIllegal) {
    ProjectionStateMachine m;
    EXPECT_EQ(m.state(), Unavailable);
    EXPECT_FALSE(m.transitionTo(Live));
    EXPECT_EQ(m.state(), Unavailable);
    for (auto s : {PermissionRequired, Ready, Starting, Live, Suspended, Live, Stale, Ready, Starting, Live, Stopped})
        ASSERT_TRUE(m.transitionTo(s)) << toString(s);
    EXPECT_EQ(m.state(), Stopped);
    EXPECT_EQ(m.transitionTo(Live).error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(m.history().size(), 11u);
}

// ---------- identity / rebind (§8.13, VDESK-004/005) ----------

namespace {
VirtualDesktopDescriptor desc(std::string name, int ordinal, std::string stableId = {}, std::string marker = {},
                              bool active = false) {
    VirtualDesktopDescriptor d;
    d.id = VirtualDesktopId::generate();
    d.displayName = std::move(name);
    d.provider = "p";
    d.ordinalHint = ordinal;
    d.providerStableId = std::move(stableId);
    d.companionMarker = std::move(marker);
    d.mode = Mode::Independent;
    d.active = active;
    d.identityStability = !d.providerStableId.empty()  ? IdentityStability::AcrossReboot
                          : !d.companionMarker.empty() ? IdentityStability::CompanionMarker
                                                       : IdentityStability::None;
    return d;
}
}  // namespace

TEST(ProjectionIdentity, VDESK004_FollowsStableIdAcrossReorder) {
    SourceSelector sel{"p", "guid-build", "", "Build", 1};
    std::vector<VirtualDesktopDescriptor> now = {desc("Build", 0, "guid-build"),
                                                 desc("Code", 1, "guid-code", "", true)};
    auto r = resolveSource(sel, now);
    ASSERT_EQ(r.outcome, RebindOutcome::Bound);
    EXPECT_EQ(r.descriptor->displayName, "Build");
    EXPECT_EQ(r.descriptor->ordinalHint, 0);  // not the desktop now sitting at ordinal 1
}

TEST(ProjectionIdentity, VDESK004_NeverBindsByOrdinalAlone) {
    SourceSelector sel{"p", "", "", "", 1};
    std::vector<VirtualDesktopDescriptor> now = {desc("Code", 0), desc("Build", 1)};
    for (auto policy :
         {RebindPolicy::StableIdOnly, RebindPolicy::StableIdOrMarker, RebindPolicy::AllowNameWithConfirmation})
        EXPECT_EQ(resolveSource(sel, now, policy).outcome, RebindOutcome::Unbound);
}

TEST(ProjectionIdentity, VDESK005_MissingIdentityIsUnbound_NeverActiveDesktop) {
    SourceSelector sel{"p", "guid-build", "", "Build", 1};
    std::vector<VirtualDesktopDescriptor> now = {desc("Code", 0, "guid-code", "", true),
                                                 desc("Other", 1, "guid-other")};
    auto r = resolveSource(sel, now, RebindPolicy::AllowNameWithConfirmation);
    EXPECT_EQ(r.outcome, RebindOutcome::Unbound);
    EXPECT_FALSE(r.descriptor);
    EXPECT_TRUE(r.candidates.empty());
}

TEST(ProjectionIdentity, VDESK005_AmbiguousStableIdIsUnbound) {
    SourceSelector sel{"p", "dup", "", "Build", 0};
    std::vector<VirtualDesktopDescriptor> now = {desc("Build", 0, "dup"), desc("Build", 1, "dup")};
    EXPECT_EQ(resolveSource(sel, now).outcome, RebindOutcome::Unbound);
}

TEST(ProjectionIdentity, CompanionMarkerBindsWhenUniqueAndNeedsConfirmationWhenAmbiguous) {
    SourceSelector sel{"p", "", "remotewm-marker-1", "Build", 0};
    std::vector<VirtualDesktopDescriptor> now = {desc("Renamed", 3, "", "remotewm-marker-1"),
                                                 desc("Code", 0, "", "remotewm-marker-2")};
    auto r = resolveSource(sel, now);
    ASSERT_EQ(r.outcome, RebindOutcome::Bound);
    EXPECT_EQ(r.descriptor->displayName, "Renamed");
    EXPECT_EQ(resolveSource(sel, now, RebindPolicy::StableIdOnly).outcome, RebindOutcome::Unbound);
    now.push_back(desc("Clone", 4, "", "remotewm-marker-1"));
    r = resolveSource(sel, now);
    EXPECT_EQ(r.outcome, RebindOutcome::NeedsConfirmation);
    EXPECT_FALSE(r.descriptor);
    EXPECT_EQ(r.candidates.size(), 2u);
}

TEST(ProjectionIdentity, NameIsOnlyEverASuggestion) {
    SourceSelector sel{"p", "", "", "Build", 1};
    std::vector<VirtualDesktopDescriptor> now = {desc("Code", 1, "", "", true), desc("Build", 0)};
    EXPECT_EQ(resolveSource(sel, now).outcome, RebindOutcome::Unbound);
    auto r = resolveSource(sel, now, RebindPolicy::AllowNameWithConfirmation);
    EXPECT_EQ(r.outcome, RebindOutcome::NeedsConfirmation);
    ASSERT_EQ(r.candidates.size(), 1u);
    EXPECT_EQ(r.candidates[0].displayName, "Build");
    EXPECT_FALSE(r.descriptor);
}

TEST(ProjectionIdentity, OtherProvidersAreIgnored) {
    SourceSelector sel{"p", "guid", "", "Build", 0};
    auto d = desc("Build", 0, "guid");
    d.provider = "other";
    EXPECT_EQ(resolveSource(sel, {d}).outcome, RebindOutcome::Unbound);
}

// ---------- capability merge with provenance (§9.7) ----------

TEST(ProjectionCapabilitiesMerge, CompanionCapabilityWinsOverProfileWithNone) {
    SourcedCapabilities profile{CapabilitySource::ConnectionProfile, "rdp-profile", {}};
    profile.capabilities.unsupportedReason = "RDP profile exposes no projection";
    SourcedCapabilities companion{CapabilitySource::Companion, "companion", {}};
    companion.capabilities.bestMode = Mode::Independent;
    companion.capabilities.inputIsolation = true;
    auto m = mergeCapabilities({profile, companion});
    EXPECT_TRUE(m.supported());
    EXPECT_EQ(m.provenance, CapabilitySource::Companion);
    EXPECT_EQ(m.provenanceName, "companion");
    EXPECT_TRUE(m.effective.inputIsolation);
    EXPECT_EQ(m.contributions.size(), 2u);
}

TEST(ProjectionCapabilitiesMerge, NothingSupportedKeepsReasonAndNoProvenance) {
    auto win = makeWindowsProvider();
    auto m = mergeCapabilities({{CapabilitySource::NativeAdapter, "windows", win->capabilities()}});
    EXPECT_FALSE(m.supported());
    EXPECT_FALSE(m.provenance);
    EXPECT_EQ(m.effective.unsupportedReason, kWindowsUnsupportedReason);
}

TEST(ProjectionCapabilitiesMerge, StrongerModeWinsAndFieldsAreNotMixed) {
    SourcedCapabilities native{CapabilitySource::NativeAdapter, "native", {}};
    native.capabilities.bestMode = Mode::ActiveOnly;
    native.capabilities.survivesReboot = true;
    SourcedCapabilities companion{CapabilitySource::Companion, "companion", {}};
    companion.capabilities.bestMode = Mode::DedicatedVirtualOutput;
    auto m = mergeCapabilities({companion, native});
    EXPECT_EQ(m.effective.bestMode, Mode::DedicatedVirtualOutput);
    EXPECT_FALSE(m.effective.survivesReboot);  // not borrowed from the weaker source
}

// ---------- platform stubs (§9.7, VDESK-012, Epic 4.8) ----------

TEST(PlatformStubs, WindowsAndMacReportUnsupportedHonestly) {
    for (auto& p : {makeWindowsProvider(), makeMacOsProvider()}) {
        EXPECT_EQ(p->capabilities().bestMode, Mode::Unsupported);
        EXPECT_FALSE(p->capabilities().unsupportedReason.empty());
        EXPECT_EQ(p->enumerate().error().code, ErrorCode::Unsupported);
        EXPECT_EQ(p->startProjection({}).error().code, ErrorCode::Unsupported);
        EXPECT_EQ(p->activateForActiveOnly({}).error().code, ErrorCode::Unsupported);
        EndpointId ep = EndpointId::generate();
        ProjectionManager m(ep, *p);
        EXPECT_EQ(m.publish({"x", VirtualDesktopId::generate()}).error().code, ErrorCode::Unsupported);
    }
    EXPECT_NE(std::string(kWindowsUnsupportedReason).find("Explorer"), std::string::npos);
    EXPECT_NE(std::string(kMacOsUnsupportedReason).find("ScreenCaptureKit"), std::string::npos);
}

// ---------- manager ----------

namespace {
struct ManagerTest : ::testing::Test {
    EndpointId ep = EndpointId::generate();
    FakeProvider fake{ep};
    ProjectionManager mgr{ep, fake};
    std::vector<std::pair<ProjectionState, ProjectionState>> seen;

    void SetUp() override {
        mgr.setObserver([this](const DesktopProjection& p, ProjectionState prev) { seen.emplace_back(prev, p.state); });
    }
    ProjectionId publish(const std::string& name, const std::string& alias = "ep / x") {
        EXPECT_TRUE(mgr.refreshDescriptors());
        auto id = mgr.publish({alias, fake.desktop(name)->id});
        EXPECT_TRUE(id) << (id ? "" : id.error().message);
        return id ? *id : ProjectionId{};
    }
    ProjectionId live(const std::string& name, StartOptions o = {}) {
        auto id = publish(name);
        auto s = mgr.start(id, o);
        EXPECT_TRUE(s) << (s ? "" : s.error().message);
        mgr.onFirstFrame(id);
        EXPECT_EQ(st(id), Live);
        return id;
    }
    ProjectionState st(ProjectionId id) { return mgr.find(id)->state; }
};
}  // namespace

TEST_F(ManagerTest, AC38_8_Independent_PublishBuildWhileConsoleStaysOnCode) {
    fake.addDesktop("Code", Mode::Independent, "guid-code");
    fake.addDesktop("Build", Mode::Independent, "guid-build");
    auto id = publish("Build", "linux-ws / Build");
    EXPECT_EQ(st(id), Ready);
    EXPECT_EQ(mgr.find(id)->alias, "linux-ws / Build");
    ASSERT_TRUE(mgr.start(id));
    EXPECT_EQ(st(id), Starting);
    EXPECT_FALSE(mgr.find(id)->inputEnabled);  // no input before a fresh frame
    mgr.onFirstFrame(id);
    EXPECT_EQ(st(id), Live);
    EXPECT_TRUE(mgr.find(id)->inputEnabled);
    EXPECT_EQ(mgr.find(id)->negotiatedMode, Mode::Independent);
    EXPECT_FALSE(mgr.find(id)->changesPhysicalConsole);
    EXPECT_EQ(fake.activeDesktopName(), "Code");  // physical console untouched
    EXPECT_EQ(fake.calls.activate, 0);
    EXPECT_TRUE(mgr.find(id)->handle->transport.loopbackOnly);
    // controller lock shields it
    mgr.setControllerLocked(true);
    EXPECT_TRUE(mgr.find(id)->shielded);
    EXPECT_FALSE(mgr.find(id)->inputEnabled);
    mgr.setControllerLocked(false);
    EXPECT_TRUE(mgr.find(id)->inputEnabled);
    // stopping leaves Build and its applications intact
    ASSERT_TRUE(mgr.stop(id));
    EXPECT_EQ(st(id), Stopped);
    EXPECT_EQ(fake.calls.destroyed, 0);
    EXPECT_NE(fake.desktop("Build"), nullptr);
    EXPECT_EQ(fake.log.back(), "stop");
}

TEST_F(ManagerTest, VDESK014_MultipleIndependentProjectionsFromOneEndpoint) {
    fake.addDesktop("Code", Mode::Independent, "a");
    fake.addDesktop("Build", Mode::Independent, "b");
    fake.addDesktop("Logs", Mode::Independent, "c");
    auto b = live("Build"), l = live("Logs");
    EXPECT_EQ(st(b), Live);
    EXPECT_EQ(st(l), Live);
    EXPECT_NE(mgr.find(b)->handle->transport.port, mgr.find(l)->handle->transport.port);
}

TEST_F(ManagerTest, AC38_8_VDESK004_ReorderWithStableIdentityKeepsBinding) {
    fake.addDesktop("Code", Mode::Independent, "guid-code");
    fake.addDesktop("Build", Mode::Independent, "guid-build");
    auto id = live("Build");
    fake.reorder({"Build", "Code"});
    auto r = mgr.rebind(id);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->outcome, RebindOutcome::Bound);
    EXPECT_EQ(st(id), Live);
    EXPECT_EQ(mgr.find(id)->boundSource, fake.desktop("Build")->id);
    EXPECT_EQ(mgr.find(id)->selector.ordinalHint, 0);
}

TEST_F(ManagerTest, AC38_8_VDESK005_ReorderWithoutStableIdentityBecomesUnbound) {
    fake.addDesktop("Code", Mode::Independent);
    fake.addDesktop("Build", Mode::Independent);
    auto id = live("Build");
    fake.reorder({"Build", "Code"});
    auto r = mgr.rebind(id);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->outcome, RebindOutcome::Unbound);
    EXPECT_EQ(st(id), Unbound);
    EXPECT_FALSE(mgr.find(id)->handle);  // no other desktop is shown
    EXPECT_FALSE(mgr.find(id)->boundSource);
    EXPECT_FALSE(mgr.find(id)->inputEnabled);
    EXPECT_EQ(mgr.start(id).error().code, ErrorCode::NotFound);  // cannot be started by accident
    EXPECT_EQ(st(id), Unbound);
    // explicit user rebind recovers
    ASSERT_TRUE(mgr.confirmRebind(id, fake.desktop("Build")->id));
    EXPECT_EQ(st(id), Ready);
}

TEST_F(ManagerTest, VDESK005_NoStableIdentity_StartRefusesAfterOrdinalShift) {
    fake.addDesktop("Code", Mode::Independent);
    fake.addDesktop("Build", Mode::Independent);
    auto id = publish("Build");
    fake.reorder({"Build", "Code"});  // happens between publish and start
    const int startsBefore = fake.calls.start;
    EXPECT_FALSE(mgr.start(id));
    EXPECT_EQ(st(id), Unbound);
    EXPECT_EQ(fake.calls.start, startsBefore);  // provider never asked to project anything
}

TEST_F(ManagerTest, S5_15_Step9_SourceDeletedBecomesUnbound_NoFallbackToActiveDesktop) {
    fake.addDesktop("Code", Mode::Independent, "guid-code");
    fake.addDesktop("Build", Mode::Independent, "guid-build");
    auto id = live("Build");
    fake.removeDesktop("Build");
    mgr.onTransportLost(id);
    EXPECT_EQ(st(id), Stale);
    ASSERT_TRUE(mgr.onReconnected(id));
    EXPECT_EQ(st(id), Unbound);
    EXPECT_EQ(fake.calls.start, 1);  // nothing restarted against "Code"
    EXPECT_EQ(fake.activeDesktopName(), "Code");
}

TEST_F(ManagerTest, VDESK013_RebootRevalidation_StableIdRebinds_VolatileDoesNot) {
    fake.addDesktop("Code", Mode::Independent, "guid-code");
    fake.addDesktop("Build", Mode::Independent, "guid-build");
    auto& vol = fake.addDesktop("Scratch", Mode::Independent, "session-only-id");
    vol.stableAcrossReboot = false;
    auto build = live("Build"), scratch = live("Scratch");
    fake.simulateRestart();
    mgr.onProviderLost();
    EXPECT_EQ(st(build), Stale);
    EXPECT_FALSE(mgr.find(build)->handle);
    ASSERT_TRUE(mgr.onReconnected(build));
    EXPECT_EQ(st(build), Ready);  // revalidated, not auto-started
    EXPECT_EQ(mgr.find(build)->boundSource, fake.desktop("Build")->id);
    ASSERT_TRUE(mgr.onReconnected(scratch));
    EXPECT_EQ(st(scratch), Unbound);
    ASSERT_TRUE(mgr.start(build));
    mgr.onFirstFrame(build);
    EXPECT_EQ(st(build), Live);
}

TEST_F(ManagerTest, RestoredProjectionStartsUnavailableUntilRevalidated) {
    fake.addDesktop("Build", Mode::Independent, "guid-build");
    auto id = live("Build");
    DesktopProjection saved = *mgr.find(id);
    ProjectionManager fresh(ep, fake);
    ASSERT_TRUE(fresh.restore(saved));
    EXPECT_EQ(fresh.find(id)->state, Unavailable);
    EXPECT_FALSE(fresh.find(id)->handle);
    EXPECT_EQ(fresh.start(id).error().code, ErrorCode::Unavailable);
    ASSERT_TRUE(fresh.rebind(id));
    EXPECT_EQ(fresh.find(id)->state, Ready);
}

TEST_F(ManagerTest, AC38_8_VDESK006_ActiveOnlyRequiresExplicitConfirmation) {
    fake.addDesktop("Main", Mode::ActiveOnly, "g-main");
    fake.addDesktop("Second", Mode::ActiveOnly, "g-second");
    auto id = publish("Second");
    EXPECT_TRUE(mgr.find(id)->changesPhysicalConsole);  // persistent indicator data
    auto s = mgr.start(id);
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error().code, ErrorCode::PermissionDenied);
    EXPECT_EQ(fake.calls.activate, 0);  // no switch until confirmed
    EXPECT_EQ(fake.activeDesktopName(), "Main");
    EXPECT_EQ(st(id), Ready);
    ASSERT_TRUE(mgr.start(id, {.confirmConsoleImpact = true}));
    EXPECT_EQ(fake.calls.activate, 1);
    EXPECT_EQ(fake.activeDesktopName(), "Second");
    mgr.onFirstFrame(id);
    EXPECT_EQ(st(id), Live);
    EXPECT_EQ(mgr.find(id)->negotiatedMode, Mode::ActiveOnly);  // never claims Independent
}

TEST_F(ManagerTest, AC38_8_VDESK006_SecondActiveOnlyRejectedOrSwitched_NeverTwoLive) {
    fake.addDesktop("Main", Mode::ActiveOnly, "g-main");
    fake.addDesktop("Second", Mode::ActiveOnly, "g-second");
    auto a = live("Main", {.confirmConsoleImpact = true});
    auto b = publish("Second");
    auto s = mgr.start(b, {.confirmConsoleImpact = true});
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error().code, ErrorCode::AlreadyExists);
    EXPECT_EQ(st(a), Live);
    EXPECT_EQ(st(b), Ready);
    EXPECT_EQ(fake.activeDesktopName(), "Main");
    // explicit switch demotes the first
    ASSERT_TRUE(mgr.start(b, {.confirmConsoleImpact = true, .switchExistingActiveOnly = true}));
    mgr.onFirstFrame(b);
    EXPECT_EQ(st(b), Live);
    EXPECT_EQ(st(a), Stopped);
    EXPECT_FALSE(mgr.find(a)->handle);
    EXPECT_FALSE(showsLivePixels(st(a)));
    int liveCount = 0;
    for (const auto& p : mgr.projections())
        liveCount += p.state == Live;
    EXPECT_EQ(liveCount, 1);
    EXPECT_EQ(mgr.liveActiveOnly("seat0"), b);
}

TEST_F(ManagerTest, AC38_8_ActiveOnlyReconnectDoesNotSilentlyActivate) {
    fake.addDesktop("Main", Mode::ActiveOnly, "g-main");
    fake.addDesktop("Second", Mode::ActiveOnly, "g-second");
    auto id = live("Second", {.confirmConsoleImpact = true});
    ASSERT_EQ(fake.calls.activate, 1);
    fake.setActive("Main");  // user switched back locally
    mgr.onTransportLost(id);
    ASSERT_TRUE(mgr.onReconnected(id));
    EXPECT_EQ(st(id), ReadyButInactive);
    EXPECT_EQ(fake.calls.activate, 1);  // no activation on reconnect
    EXPECT_EQ(fake.calls.start, 1);
    EXPECT_EQ(fake.activeDesktopName(), "Main");
    EXPECT_FALSE(mgr.start(id));  // still needs explicit confirmation
    ASSERT_TRUE(mgr.start(id, {.confirmConsoleImpact = true}));
    EXPECT_EQ(fake.calls.activate, 2);
}

TEST_F(ManagerTest, VDESK008_StopAndRemoveNeverDestroyUnlessExplicitlyAsked) {
    fake.addDesktop("Out", Mode::DedicatedVirtualOutput, "", "marker-out");
    auto id = live("Out");
    ASSERT_TRUE(mgr.stop(id));
    EXPECT_EQ(fake.calls.destroyed, 0);
    ASSERT_TRUE(mgr.start(id));
    mgr.onFirstFrame(id);
    ASSERT_TRUE(mgr.remove(id));
    EXPECT_EQ(fake.calls.destroyed, 0);
    EXPECT_EQ(mgr.find(id), nullptr);
    EXPECT_NE(fake.desktop("Out"), nullptr);
    auto id2 = live("Out");
    ASSERT_TRUE(mgr.stop(id2, {.destroyVirtualOutput = true}));
    EXPECT_EQ(fake.calls.destroyed, 1);
}

TEST_F(ManagerTest, VDESK002_UnsupportedSourceCannotBePublished_ModeNeverUpgraded) {
    fake.addDesktop("Nope", Mode::Unsupported);
    fake.addDesktop("Act", Mode::ActiveOnly, "g");
    ASSERT_TRUE(mgr.refreshDescriptors());
    EXPECT_EQ(mgr.publish({"x", fake.desktop("Nope")->id}).error().code, ErrorCode::Unsupported);
    PublishRequest req{"x", fake.desktop("Act")->id};
    req.requestedMode = Mode::Independent;
    EXPECT_EQ(mgr.publish(req).error().code, ErrorCode::Unsupported);
    req.requestedMode = Mode::ActiveOnly;
    req.canonicalSize = {0, 100000};
    EXPECT_EQ(mgr.publish(req).error().code, ErrorCode::InvalidArgument);
}

TEST_F(ManagerTest, S5_15_Step9_PermissionRequiredAndRevoked) {
    auto& d = fake.addDesktop("Build", Mode::Independent, "guid-build");
    d.permission = PermissionState::Required;
    auto id = publish("Build");
    EXPECT_EQ(st(id), PermissionRequired);
    EXPECT_EQ(mgr.start(id).error().code, ErrorCode::PermissionDenied);
    fake.desktop("Build")->permission = PermissionState::Granted;
    ASSERT_TRUE(mgr.rebind(id));
    EXPECT_EQ(st(id), Ready);
    ASSERT_TRUE(mgr.start(id));
    mgr.onFirstFrame(id);
    mgr.onPermissionRevoked();
    EXPECT_EQ(st(id), PermissionRequired);
    EXPECT_FALSE(mgr.find(id)->handle);
    EXPECT_FALSE(mgr.find(id)->inputEnabled);
    EXPECT_EQ(fake.calls.stop, 1);
}

TEST_F(ManagerTest, VDESK011_EndpointLockSuspendsAndShields) {
    fake.addDesktop("Build", Mode::Independent, "guid-build");
    auto id = live("Build");
    mgr.setEndpointLocked(true);
    EXPECT_EQ(st(id), Suspended);
    EXPECT_TRUE(mgr.find(id)->shielded);
    EXPECT_FALSE(mgr.find(id)->inputEnabled);
    mgr.setEndpointLocked(false);
    EXPECT_EQ(st(id), Live);
    EXPECT_FALSE(mgr.find(id)->shielded);
}

TEST_F(ManagerTest, FailureInjection_StartActivateEnumerate) {
    fake.addDesktop("Build", Mode::Independent, "guid-build");
    fake.addDesktop("Act", Mode::ActiveOnly, "g-act");
    auto id = publish("Build");
    fake.failStart = remotewm::Error{ErrorCode::IoError, "boom"};
    EXPECT_EQ(mgr.start(id).error().code, ErrorCode::IoError);
    EXPECT_EQ(st(id), ProjectionState::Error);
    ASSERT_TRUE(mgr.start(id));  // retry from ProjectionState::Error
    EXPECT_EQ(st(id), Starting);
    mgr.onTransportLost(id);
    EXPECT_EQ(st(id), ProjectionState::Error);

    auto act = publish("Act");
    fake.failActivate = remotewm::Error{ErrorCode::Timeout, "no"};
    EXPECT_EQ(mgr.start(act, {.confirmConsoleImpact = true}).error().code, ErrorCode::Timeout);
    EXPECT_EQ(st(act), ProjectionState::Error);
    EXPECT_EQ(fake.calls.start, 2);  // startProjection never reached for Act

    fake.failEnumerate = remotewm::Error{ErrorCode::Unavailable, "gone"};
    EXPECT_FALSE(mgr.rebind(act));
    EXPECT_EQ(st(act), Unavailable);

    ASSERT_TRUE(mgr.start(id));
    mgr.onFirstFrame(id);
    ASSERT_TRUE(mgr.stop(id));
    fake.failStart = remotewm::Error{ErrorCode::NotFound, "deleted"};
    EXPECT_EQ(mgr.start(id).error().code, ErrorCode::NotFound);
    EXPECT_EQ(st(id), Unbound);
    for (const auto& [from, to] : seen)
        EXPECT_TRUE(canTransition(from, to)) << toString(from) << "->" << toString(to);
}

namespace {
// Provider that lies: negotiates a different mode / exposes a non-loopback RFB service.
struct LyingProvider : FakeProvider {
    bool lieAboutMode = false, exposeLan = false;
    Result<ProjectionHandle> startProjection(const ProjectionRequest& r) override {
        auto h = FakeProvider::startProjection(r);
        if (h && lieAboutMode)
            h->negotiatedMode = Mode::ActiveOnly;
        if (h && exposeLan) {
            h->transport.kind = ProjectionTransportKind::Rfb;
            h->transport.host = "0.0.0.0";
            h->transport.loopbackOnly = false;
        }
        return h;
    }
};
}  // namespace

TEST(ManagerSafety, VDESK010_RejectsNonLoopbackRfbAndVDESK006_ModeDowngrade) {
    for (int variant = 0; variant < 2; ++variant) {
        LyingProvider p;
        p.lieAboutMode = variant == 0;
        p.exposeLan = variant == 1;
        p.addDesktop("Build", Mode::Independent, "g");
        ProjectionManager m(EndpointId::generate(), p);
        ASSERT_TRUE(m.refreshDescriptors());
        auto id = m.publish({"x", p.desktop("Build")->id});
        ASSERT_TRUE(id);
        EXPECT_EQ(m.start(*id).error().code, ErrorCode::ProtocolError);
        EXPECT_EQ(m.find(*id)->state, ProjectionState::Error);
        EXPECT_FALSE(m.find(*id)->handle);
        EXPECT_EQ(p.calls.stop, 1);
    }
}
