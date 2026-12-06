#include "remotewm/domain/model.h"

#include <gtest/gtest.h>

#include <set>

#include "remotewm/domain/validation.h"

using namespace remotewm;
using namespace remotewm::domain;

namespace {
ConnectionProfile goodProfile() {
    ConnectionProfile p;
    p.name = "RDP session";
    p.protocol = Protocol::Rdp;
    p.mode = SessionMode::Session;
    p.display.width = 3840;
    p.display.height = 2160;
    return p;
}
Endpoint goodEndpoint() {
    Endpoint e;
    e.id = EndpointId::generate();
    e.name = "Windows Workstation";
    e.directSlot = 2;
    e.addresses.push_back({"192.168.20.12", AddressScope::Lan, 90});
    e.addresses.push_back({"100.96.12.4", AddressScope::Overlay, 100});
    e.wake = WakeIdentity{"00:11:22:33:44:55", "home-linux-relay", 120};
    e.profiles.push_back(goodProfile());
    return e;
}
}  // namespace

TEST(Enums, RoundTripAndLenientParse) {
    DisplayPolicy d{};
    EXPECT_TRUE(fromString("stable_canvas", d));
    EXPECT_EQ(d, DisplayPolicy::StableCanvas);
    EXPECT_TRUE(fromString("AdaptiveFocus", d));
    EXPECT_EQ(d, DisplayPolicy::AdaptiveFocus);
    EXPECT_TRUE(fromString("Workspace Bound", d));
    EXPECT_EQ(d, DisplayPolicy::WorkspaceBound);
    EXPECT_FALSE(fromString("nonsense", d));
    EXPECT_FALSE(fromString("", d));

    for (auto p : {PersistencePolicy::Manual, PersistencePolicy::WhileVisible, PersistencePolicy::WhileWorkspaceActive,
                   PersistencePolicy::MaintainWhileControllerLoggedIn, PersistencePolicy::AlwaysConnectedWhileAppRuns,
                   PersistencePolicy::SensitiveDisconnectOnLock, PersistencePolicy::NeverAutoConnect}) {
        PersistencePolicy back{};
        ASSERT_TRUE(fromString(toString(p), back)) << toString(p);
        EXPECT_EQ(back, p);
    }
    SessionMode m{};
    EXPECT_TRUE(fromString("ConsoleMirror", m));
    EXPECT_EQ(m, SessionMode::ConsoleMirror);
    EXPECT_EQ(toPascalString(SessionMode::CurrentSessionShare), "CurrentSessionShare");
    Protocol proto{};
    EXPECT_TRUE(fromString("rfb", proto));
    EXPECT_EQ(proto, Protocol::Vnc);
    EXPECT_EQ(toString(Protocol::Vnc), "vnc");
    EXPECT_EQ(statusLabel(EndpointStatus::OutputPaused), "Output paused");
    EXPECT_EQ(statusLabel(EndpointStatus::AuthRequired), "Authentication required");
}

TEST(HostColor, StableDistinctAndOverridable) {
    Endpoint e = goodEndpoint();
    const Rgb a = hostColor(e);
    EXPECT_EQ(a, hostColor(e));
    EXPECT_EQ(a, autoHostColor(e.id));
    // Known ID -> fixed colour across runs/platforms.
    const auto fixed = EndpointId::parse("0191f9b7-0000-4000-8000-000000000001");
    ASSERT_TRUE(fixed);
    EXPECT_EQ(autoHostColor(*fixed), autoHostColor(*fixed));
    std::set<std::string> seen;
    for (int i = 0; i < 200; ++i)
        seen.insert(autoHostColor(EndpointId::generate()).toHex());
    EXPECT_GT(seen.size(), 6u);
    EXPECT_LE(seen.size(), kHostColorPaletteSize);

    e.colorOverride = Rgb{1, 2, 3};
    EXPECT_EQ(hostColor(e), (Rgb{1, 2, 3}));
    EXPECT_EQ((Rgb{0xab, 0xcd, 0xef}).toHex(), "#abcdef");
    EXPECT_EQ(Rgb::parseHex("#ABCDEF"), (Rgb{0xab, 0xcd, 0xef}));
    EXPECT_FALSE(Rgb::parseHex("#abcde"));
    EXPECT_FALSE(Rgb::parseHex("#abcdeg"));
}

TEST(Model, AddressOrderingPortsAndCredentialScope) {
    Endpoint e = goodEndpoint();
    auto ordered = orderedAddresses(e);
    ASSERT_EQ(ordered.size(), 2u);
    EXPECT_EQ(ordered[0].scope, AddressScope::Overlay);
    EXPECT_EQ(effectivePort(goodProfile()), 3389);
    ConnectionProfile v = goodProfile();
    v.protocol = Protocol::Vnc;
    v.port = 5901;
    EXPECT_EQ(effectivePort(v), 5901);

    CredentialProfile c;
    EXPECT_FALSE(credentialAllowedFor(c, e.id));  // empty allow-list fails closed
    c.allowedEndpoints.push_back(e.id);
    EXPECT_TRUE(credentialAllowedFor(c, e.id));
}

TEST(Projection, LifecycleTransitions) {
    using S = ProjectionState;
    EXPECT_TRUE(projectionTransitionAllowed(S::Unavailable, S::PermissionRequired));
    EXPECT_TRUE(projectionTransitionAllowed(S::PermissionRequired, S::Ready));
    EXPECT_TRUE(projectionTransitionAllowed(S::Ready, S::Starting));
    EXPECT_TRUE(projectionTransitionAllowed(S::Starting, S::Live));
    EXPECT_TRUE(projectionTransitionAllowed(S::Live, S::Stale));
    EXPECT_TRUE(projectionTransitionAllowed(S::Live, S::Unbound));
    EXPECT_FALSE(projectionTransitionAllowed(S::Unavailable, S::Live));
    EXPECT_FALSE(projectionTransitionAllowed(S::Ready, S::Live));
    EXPECT_FALSE(projectionTransitionAllowed(S::Stale, S::Live));    // must revalidate
    EXPECT_FALSE(projectionTransitionAllowed(S::Unbound, S::Live));  // never substitute the active desktop
    EXPECT_FALSE(projectionTransitionAllowed(S::Live, S::Live));
}

TEST(Validation, Mac) {
    EXPECT_TRUE(isValidMac("00:11:22:33:44:55"));
    EXPECT_TRUE(isValidMac("AA-BB-CC-DD-EE-FF"));
    EXPECT_FALSE(isValidMac("00:11:22:33:44"));
    EXPECT_FALSE(isValidMac("00:11:22:33:44:5g"));
    EXPECT_FALSE(isValidMac("00:11-22:33:44:55"));
    EXPECT_FALSE(isValidMac("001122334455"));
    auto n = normaliseMac("AA-BB-CC-DD-EE-FF");
    ASSERT_TRUE(n);
    EXPECT_EQ(*n, "aa:bb:cc:dd:ee:ff");
    EXPECT_FALSE(normaliseMac("zz"));
}

TEST(Validation, SlotsAndRects) {
    EXPECT_FALSE(validateSlot(0));
    EXPECT_TRUE(validateSlot(1));
    EXPECT_TRUE(validateSlot(9));
    EXPECT_FALSE(validateSlot(10));
    EXPECT_TRUE(validate(NormRect{0.66, 0.0, 0.34, 1.0}));
    EXPECT_FALSE(validate(NormRect{0.7, 0.0, 0.34, 1.0}));
    EXPECT_FALSE(validate(NormRect{-0.1, 0.0, 0.5, 1.0}));
    EXPECT_FALSE(validate(NormRect{0.0, 0.0, 0.0, 1.0}));
    EXPECT_FALSE(validate(NormRect{0.0, 0.0, std::numeric_limits<double>::quiet_NaN(), 1.0}));
}

TEST(Validation, ProfileModeUnknownIsFlagged) {
    ConnectionProfile p = goodProfile();
    EXPECT_TRUE(validate(p));
    p.mode = SessionMode::Unknown;
    EXPECT_TRUE(needsModeResolution(p));
    auto s = validate(p);
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error().code, ErrorCode::InvalidArgument);
    EXPECT_NE(s.error().message.find("Unknown"), std::string::npos);

    p = goodProfile();
    p.protocol = Protocol::Unknown;
    EXPECT_FALSE(validate(p));
    p = goodProfile();
    p.display.width = 0;  // stable canvas needs a size; and width/height mismatch
    EXPECT_FALSE(validate(p));
    p = goodProfile();
    p.protocol = Protocol::Vnc;
    p.security.nlaRequired = true;
    EXPECT_FALSE(validate(p));
}

TEST(Validation, EndpointWorkspaceTopology) {
    Endpoint e = goodEndpoint();
    EXPECT_TRUE(validate(e));
    e.wake->mac = "bogus";
    EXPECT_FALSE(validate(e));
    e = goodEndpoint();
    e.directSlot = 12;
    EXPECT_FALSE(validate(e));
    e = goodEndpoint();
    e.profiles.push_back(goodProfile());  // duplicate name
    EXPECT_FALSE(validate(e));
    e = goodEndpoint();
    e.id = EndpointId{};
    EXPECT_FALSE(validate(e));

    Endpoint e2 = goodEndpoint();
    EXPECT_FALSE(validateUniqueSlots(std::vector<Endpoint>{goodEndpoint(), e2}));
    e2.directSlot = 3;
    EXPECT_TRUE(validateUniqueSlots(std::vector<Endpoint>{goodEndpoint(), e2}));

    TopologyProfile t;
    t.name = "Desk";
    t.displays = {{"centre", "x", Orientation::Landscape, true}};
    t.zones = {{ZoneId{}, "Centre/Main", "centre", {0, 0, 0.66, 1}}};
    EXPECT_TRUE(validate(t));
    Workspace w;
    w.name = "Code";
    Tile tile;
    tile.endpoint = "main-linux";
    tile.zone = "Centre/Main";
    w.tiles.push_back(tile);
    EXPECT_TRUE(validate(w, t));
    w.tiles[0].zone = "Nope";
    EXPECT_FALSE(validate(w, t));
    t.zones.push_back({ZoneId{}, "Bad", "missing-display", {0, 0, 1, 1}});
    EXPECT_FALSE(validate(t));

    DesktopProjection proj;
    proj.name = "Windows / Build";
    proj.requestedMode = DesktopProjectionMode::Independent;
    proj.source.fallbackName = "Build";
    EXPECT_TRUE(validate(proj));
    proj.source.allowOrdinalRebind = true;  // ordinal-only binding is forbidden
    EXPECT_FALSE(validate(proj));
}
