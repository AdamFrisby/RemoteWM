#include <algorithm>

#include "test_support.h"

using namespace remotewm::layout;
using namespace remotewm::layout::test;
using std::chrono::milliseconds;

TEST(Fingerprint, StableAcrossEnumerationOrderAndSensitiveToArrangement) {
    Topology a = topo("ultrawide-portraits");
    Topology b = a;
    std::reverse(b.displays.begin(), b.displays.end());
    EXPECT_EQ(fingerprint(a), fingerprint(b));
    EXPECT_EQ(fingerprint(a).size(), 16u);
    EXPECT_EQ(fingerprint(a), fingerprint(topo("ultrawide-portraits")));
    EXPECT_NE(fingerprint(topo("4k-100")), fingerprint(topo("4k-150")));
    EXPECT_NE(fingerprint(topo("4k-150")), fingerprint(topo("4k-200")));
    Topology c = a;
    c.displays[0].connector = "DP-9";
    c.displays[0].serial.clear();
    EXPECT_NE(fingerprint(a), fingerprint(c));
    EXPECT_EQ(looseFingerprint(a), looseFingerprint(c));
    // known-answer: FNV-1a 64 of "a"
    EXPECT_EQ(stableHash64("a"), 0xaf63dc4c8601ec8cull);
}

TEST(Match, EveryStandardTopologySelectsItsOwnProfile) {  // §39.4 display matrix
    std::vector<TopologyProfile> profiles;
    for (const auto& n : standardTopologyNames())
        profiles.push_back(deriveProfile(topo(n.c_str()), n));
    const auto names = standardTopologyNames();
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto sel = selectProfile(profiles, topo(names[i].c_str()));
        EXPECT_EQ(sel.decision, MatchDecision::AutoActivate) << names[i];
        ASSERT_GE(sel.profileIndex, 0);
        EXPECT_EQ(profiles[static_cast<std::size_t>(sel.profileIndex)].name, names[i]);
        EXPECT_DOUBLE_EQ(sel.match.confidence, 1.0);
    }
}

TEST(Match, DockWithUnstableIdentifiersStillMatchesFuzzily) {
    const Topology desk = topo("ultrawide-portraits");
    const TopologyProfile p = deriveProfile(desk);
    Topology docked = desk;
    int k = 7;
    for (auto& d : docked.displays) {
        d.connector = "DP-" + std::to_string(k++);  // dock re-enumerates connectors
        d.serial.clear();                           // and drops serials
    }
    const auto m = matchProfile(p, docked);
    EXPECT_FALSE(m.exactFingerprint);
    EXPECT_GE(m.confidence, p.confidenceRequired);
    EXPECT_LT(m.confidence, 1.0);
    EXPECT_EQ(m.indexOf("left"), 0);
    EXPECT_EQ(m.indexOf("centre"), 1);
    EXPECT_EQ(m.indexOf("right"), 2);
    const std::vector<TopologyProfile> ps{p};
    EXPECT_EQ(selectProfile(ps, docked).decision, MatchDecision::AutoActivate);

    TopologyProfile learned = p;
    learnMatch(learned, docked, m);
    EXPECT_DOUBLE_EQ(matchProfile(learned, docked).confidence, 1.0);
}

TEST(Match, ReorderedDisplaysFollowSerial) {  // §39.4 "displays reordered"
    const Topology desk = topo("ultrawide-portraits");
    const TopologyProfile p = deriveProfile(desk);
    Topology swapped = desk;
    std::swap(swapped.displays[0].logical, swapped.displays[2].logical);  // portraits physically swapped
    const auto m = matchProfile(p, swapped);
    EXPECT_EQ(swapped.displays[static_cast<std::size_t>(m.indexOf("left"))].serial, "PORTL0001");
    EXPECT_EQ(swapped.displays[static_cast<std::size_t>(m.indexOf("right"))].serial, "PORTR0002");
    EXPECT_GE(m.confidence, 0.8);
    EXPECT_LT(m.confidence, 1.0);
}

TEST(Match, UnknownTopologyDerivesProfile) {
    const std::vector<TopologyProfile> ps{deriveProfile(topo("ultrawide-portraits")), deriveProfile(topo("dual-4k"))};
    const Topology laptop = topo("laptop");
    const auto sel = selectProfile(ps, laptop);
    EXPECT_EQ(sel.decision, MatchDecision::DeriveNew);
    const TopologyProfile d = deriveProfile(laptop);
    EXPECT_EQ(d.name, "Laptop");
    ASSERT_EQ(d.displays.size(), 1u);
    EXPECT_EQ(d.displays[0].alias, "laptop");
    ASSERT_EQ(d.zones.size(), 1u);
    EXPECT_EQ(d.zones[0].name, "Laptop/Full");
    EXPECT_EQ(deriveProfile(laptop).id, d.id);  // deterministic

    // a different unit of the same monitor model (other serial) is not an automatic match
    Topology other = topo("1440p");
    const std::vector<TopologyProfile> one{deriveProfile(other)};
    other.displays[0].serial = "SOMEONE-ELSE";
    const auto s2 = selectProfile(one, other);
    EXPECT_NE(s2.decision, MatchDecision::AutoActivate);
    EXPECT_TRUE(selectProfile({}, laptop).profileIndex < 0);
}

TEST(Match, PartialDeskIsLowConfidenceButAssignsSurvivors) {
    const Topology desk = topo("ultrawide-portraits");
    const TopologyProfile p = deriveProfile(desk);
    Topology partial = desk;
    partial.displays.pop_back();
    const auto m = matchProfile(p, partial);
    EXPECT_EQ(m.indexOf("left"), 0);
    EXPECT_EQ(m.indexOf("centre"), 1);
    EXPECT_EQ(m.indexOf("right"), -1);
    EXPECT_LT(m.confidence, 0.8);
    EXPECT_GT(m.confidence, 0.5);
}

TEST(Derive, UltrawideGetsMainAndSecondaryZones) {
    const TopologyProfile p = deriveProfile(topo("ultrawide-portraits"));
    std::vector<std::string> names;
    for (const auto& z : p.zones)
        names.push_back(z.name);
    EXPECT_EQ(names,
              (std::vector<std::string>{"Left/Full", "Centre/Main", "Centre/Secondary", "Right/Full", "All Displays"}));
    EXPECT_TRUE(validateZones(p.zones).empty());
}

TEST(Debounce, DockTransientsCollapseIntoOneStableEvent) {  // §27.4
    TopologyDebouncer d;
    d.setInitial(topo("laptop"));
    EXPECT_FALSE(d.resizeFrozen());
    auto a = d.onDisplayChange(milliseconds(0), topo("laptop-external"));
    EXPECT_EQ(a, (std::vector<TopologyAction>{TopologyAction::FreezeRemoteResize, TopologyAction::SnapshotEphemeral}));
    EXPECT_TRUE(d.resizeFrozen());
    EXPECT_TRUE(d.onDisplayChange(milliseconds(300), topo("ultrawide-only")).empty());
    EXPECT_TRUE(d.poll(milliseconds(1700)).empty());  // only 1400 ms since last change
    EXPECT_TRUE(d.onDisplayChange(milliseconds(1000), topo("ultrawide-portraits")).empty());
    EXPECT_TRUE(d.poll(milliseconds(2400)).empty());
    EXPECT_EQ(*d.nextDeadline(), milliseconds(2500));
    EXPECT_EQ(d.poll(milliseconds(2500)), (std::vector<TopologyAction>{TopologyAction::TopologyStable}));
    EXPECT_EQ(d.transientCount(), 2);
    EXPECT_EQ(fingerprint(d.pending()), fingerprint(topo("ultrawide-portraits")));
    EXPECT_TRUE(d.resizeFrozen());  // until the layout has been applied
    EXPECT_EQ(d.onLayoutApplied(true),
              (std::vector<TopologyAction>{TopologyAction::RestoreInput, TopologyAction::UnfreezeRemoteResize}));
    EXPECT_FALSE(d.resizeFrozen());
    EXPECT_EQ(fingerprint(d.stable()), fingerprint(topo("ultrawide-portraits")));
    EXPECT_TRUE(d.onDisplayChange(milliseconds(9000), topo("ultrawide-portraits")).empty());  // no-op event
    EXPECT_EQ(d.state(), TopologyDebouncer::State::Stable);
}

TEST(Debounce, DisplayTemporarilyDisappearingIsReportedUnchanged) {
    TopologyDebouncer d;
    const Topology desk = topo("dual-4k");
    d.setInitial(desk);
    Topology one = desk;
    one.displays.pop_back();
    EXPECT_EQ(d.onDisplayChange(milliseconds(100), one).size(), 2u);
    EXPECT_TRUE(d.onDisplayChange(milliseconds(600), desk).empty());
    EXPECT_EQ(d.poll(milliseconds(2100)),
              (std::vector<TopologyAction>{TopologyAction::TopologyUnchanged, TopologyAction::RestoreInput,
                                           TopologyAction::UnfreezeRemoteResize}));
    EXPECT_EQ(d.state(), TopologyDebouncer::State::Stable);
}

TEST(Debounce, FlappingIsBoundedByMaxWaitAndInvalidFocusDropsInput) {
    TopologyDebouncer d(DebounceConfig{milliseconds(1500), milliseconds(4000)});
    d.setInitial(topo("ultrawide-portraits"));
    const Topology a = topo("laptop"), b = topo("laptop-external");
    d.onDisplayChange(milliseconds(0), a);
    for (int t = 1000; t <= 3000; t += 1000) {
        EXPECT_TRUE(d.poll(milliseconds(t)).empty());
        d.onDisplayChange(milliseconds(t), (t / 1000) % 2 ? b : a);
    }
    EXPECT_EQ(d.poll(milliseconds(4000)), (std::vector<TopologyAction>{TopologyAction::TopologyStable}));
    EXPECT_EQ(d.onLayoutApplied(false),
              (std::vector<TopologyAction>{TopologyAction::DropInputFocus, TopologyAction::UnfreezeRemoteResize}));
}

TEST(Json, TopologyAndProfileRoundTrip) {
    for (const auto& n : standardTopologyNames()) {
        const Topology t = topo(n.c_str());
        auto back = topologyFromJson(topologyToJson(t));
        ASSERT_TRUE(back.has_value()) << n;
        EXPECT_EQ(fingerprint(*back), fingerprint(t));
        const TopologyProfile p = deriveProfile(t);
        auto pb = topologyProfileFromJson(topologyProfileToJson(p));
        ASSERT_TRUE(pb.has_value()) << n;
        EXPECT_EQ(pb->id, p.id);
        EXPECT_EQ(pb->name, p.name);
        ASSERT_EQ(pb->zones.size(), p.zones.size());
        for (std::size_t i = 0; i < p.zones.size(); ++i) {
            EXPECT_EQ(pb->zones[i].id, p.zones[i].id);
            EXPECT_EQ(pb->zones[i].rect, p.zones[i].rect);
        }
        EXPECT_EQ(topologyProfileToJson(*pb), topologyProfileToJson(p));
    }
}

TEST(Json, AppendixA2ShapeParsesAndHostileInputIsRejected) {
    const char* a2 = R"({"topology": {"name": "Desk — 49 centre + portraits", "match": {"confidence_required": 0.80},
      "displays": [
        {"alias": "left", "identity": "DEL-U2520D-PORTL0001", "orientation": "portrait"},
        {"alias": "centre", "identity": "SAM-Odyssey G9-UW4900001", "orientation": "landscape"},
        {"alias": "right", "identity": "DEL-U2520D-PORTR0002", "orientation": "portrait"}],
      "zones": [
        {"name": "Left/Full", "display": "left", "rect": [0.0, 0.0, 1.0, 1.0]},
        {"name": "Centre/Main", "display": "centre", "rect": [0.0, 0.0, 0.66, 1.0]},
        {"name": "Centre/Secondary", "display": "centre", "rect": [0.66, 0.0, 0.34, 1.0]},
        {"name": "Right/Full", "display": "right", "rect": [0.0, 0.0, 1.0, 1.0]}]}})";
    auto p = topologyProfileFromJson(a2);
    ASSERT_TRUE(p.has_value()) << p.error().message;
    EXPECT_EQ(p->displays.size(), 3u);
    EXPECT_EQ(p->displays[1].saved.vendor, "SAM");
    EXPECT_EQ(p->displays[1].saved.product, "Odyssey G9");
    EXPECT_EQ(p->displays[1].saved.serial, "UW4900001");
    EXPECT_EQ(p->displays[0].saved.orientation(), Orientation::Portrait);
    EXPECT_EQ(p->zones.size(), 4u);
    EXPECT_TRUE(validateZones(p->zones).empty());
    // identity-only profile still resolves serials on the real desk
    const auto m = matchProfile(*p, topo("ultrawide-portraits"));
    EXPECT_EQ(m.indexOf("left"), 0);
    EXPECT_EQ(m.indexOf("centre"), 1);
    EXPECT_EQ(m.indexOf("right"), 2);

    EXPECT_FALSE(topologyProfileFromJson("{not json").has_value());
    EXPECT_FALSE(
        topologyProfileFromJson(R"({"topology":{"name":"x","zones":[{"name":"z","rect":[1,2]}]}})").has_value());
    EXPECT_FALSE(topologyFromJson(R"({"displays":[{"scale":0}]})").has_value());
    EXPECT_FALSE(topologyFromJson(R"({"displays":[{"pixels":[99999999,1]}]})").has_value());
    EXPECT_FALSE(workspaceFromJson(R"({"workspace":{"name":"w","tiles":[{"endpoint":"a","zone":"z","fit":"bogus"}]}})")
                     .has_value());
}

namespace {
// What Xvfb, a VM or a VNC output reports: a connector name and geometry, no EDID vendor / product / serial.
DisplayInfo anon(std::string connector, double x, double y, int pw, int ph, double scale = 1.0, bool primary = false) {
    DisplayInfo d;
    d.connector = std::move(connector);
    d.name = d.connector;
    d.pixels = {pw, ph};
    d.scale = scale;
    d.logical = {x, y, pw / scale, ph / scale};
    d.primary = primary;
    return d;
}
}  // namespace

TEST(MatchAnonymous, SingleDisplayWithoutEdidMatchesItsOwnProfile) {
    Topology t;
    t.displays.push_back(anon("screen", 0, 0, 1920, 1080, 1.0, true));
    ASSERT_TRUE(t.displays[0].anonymous());
    const TopologyProfile p = deriveProfile(t);
    const auto m = matchProfile(p, t);
    EXPECT_TRUE(m.exactFingerprint);
    EXPECT_DOUBLE_EQ(m.confidence, 1.0);
    ASSERT_EQ(m.assignment.size(), 1u);
    EXPECT_EQ(m.indexOf("main"), 0);  // assigned, not merely "same fingerprint"
    EXPECT_GE(m.assignment[0].score, MatchWeights{}.minPairScore);
    EXPECT_TRUE(m.unmatchedCurrent.empty());
    const std::vector<TopologyProfile> ps{p};
    const auto sel = selectProfile(ps, t);
    EXPECT_EQ(sel.decision, MatchDecision::AutoActivate);
    EXPECT_EQ(sel.match.indexOf("main"), 0);
    EXPECT_TRUE(zoneParentRect(p.zones[0], p, t, m).has_value());

    // Without the exact fingerprint (connector renamed by the VM) geometry still pairs it: acceptable, but lower
    // than an identified display would score.
    Topology renamed = t;
    renamed.displays[0].connector = "Virtual-2";
    const auto fuzzy = matchProfile(p, renamed);
    EXPECT_FALSE(fuzzy.exactFingerprint);
    EXPECT_EQ(fuzzy.indexOf("main"), 0);
    EXPECT_GE(fuzzy.confidence, p.confidenceRequired);
    EXPECT_LT(fuzzy.confidence, 0.9);
    EXPECT_EQ(selectProfile(ps, renamed).decision, MatchDecision::AutoActivate);

    // An identified 1080p monitor matched against its own profile after a rename scores higher than that.
    const Topology real = topo("1080p");
    Topology realRenamed = real;
    realRenamed.displays[0].connector = "HDMI-9";
    EXPECT_GT(matchProfile(deriveProfile(real), realRenamed).confidence, fuzzy.confidence);
}

TEST(MatchAnonymous, DifferentGeometryIsNotTheSameDisplay) {
    Topology t;
    t.displays.push_back(anon("screen", 0, 0, 1920, 1080));
    const TopologyProfile p = deriveProfile(t);
    Topology resized;
    resized.displays.push_back(anon("screen", 0, 0, 2560, 1440));
    auto m = matchProfile(p, resized);
    EXPECT_EQ(m.indexOf("main"), -1);
    EXPECT_LT(m.confidence, 0.5);
    Topology scaled;
    scaled.displays.push_back(anon("screen", 0, 0, 1920, 1080, 2.0));
    EXPECT_EQ(matchProfile(p, scaled).indexOf("main"), -1);
    const std::vector<TopologyProfile> ps{p};
    EXPECT_EQ(selectProfile(ps, resized).decision, MatchDecision::DeriveNew);
}

TEST(MatchAnonymous, DualDisplaysWithoutEdidAreAssignedByPosition) {
    Topology t;
    t.displays.push_back(anon("screen-0", 0, 0, 1920, 1080, 1.0, true));
    t.displays.push_back(anon("screen-1", 1920, 0, 1920, 1080));
    const TopologyProfile p = deriveProfile(t);
    ASSERT_EQ(p.displays.size(), 2u);
    auto m = matchProfile(p, t);
    EXPECT_DOUBLE_EQ(m.confidence, 1.0);
    EXPECT_EQ(m.indexOf("left"), 0);
    EXPECT_EQ(m.indexOf("right"), 1);
    EXPECT_TRUE(m.unmatchedCurrent.empty());

    // Enumerated in the other order with new connector names and a shifted origin: still left/right by position.
    Topology other;
    other.displays.push_back(anon("Virtual-7", 2020, 50, 1920, 1080));
    other.displays.push_back(anon("Virtual-6", 100, 50, 1920, 1080, 1.0, true));
    m = matchProfile(p, other);
    EXPECT_FALSE(m.exactFingerprint);
    EXPECT_EQ(m.indexOf("left"), 1);
    EXPECT_EQ(m.indexOf("right"), 0);
    EXPECT_GE(m.confidence, p.confidenceRequired);
    EXPECT_LT(m.confidence, 1.0);
    const std::vector<TopologyProfile> ps{p};
    EXPECT_EQ(selectProfile(ps, other).decision, MatchDecision::AutoActivate);

    // One of the two gone: the survivor keeps its alias, confidence drops below auto-activation.
    Topology single;
    single.displays.push_back(anon("screen-0", 0, 0, 1920, 1080, 1.0, true));
    m = matchProfile(p, single);
    EXPECT_EQ(m.indexOf("left"), 0);
    EXPECT_EQ(m.indexOf("right"), -1);
    EXPECT_LT(m.confidence, p.confidenceRequired);
}

TEST(MatchAnonymous, AnonymousDisplayNeverTakesAnIdentifiedDisplaysPlace) {
    const Topology real = topo("1080p");
    const TopologyProfile p = deriveProfile(real);
    Topology t;
    t.displays.push_back(anon("HDMI-1", 0, 0, 1920, 1080, 1.0, true));  // same connector and geometry, no EDID
    const auto m = matchProfile(p, t);
    EXPECT_EQ(m.indexOf("main"), -1);
    const std::vector<TopologyProfile> ps{p};
    EXPECT_NE(selectProfile(ps, t).decision, MatchDecision::AutoActivate);
}
