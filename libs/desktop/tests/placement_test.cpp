#include "remotewm/desktop/placement.h"

#include <gtest/gtest.h>

#include "test_support.h"

using namespace remotewm::desktop;

namespace {
const std::vector<Display> kDesk{display(0, {0, 0, 2560, 1440}, true, 40), display(1, {2560, 0, 1920, 1080})};
const std::vector<Display> kLaptop{display(0, {0, 0, 1280, 720}, true, 40)};

Placement stored(const char* id, const std::vector<Display>& topology, Point pos, Size size, int ordinal = 0,
                 const char* titleKey = "") {
    Placement p;
    p.id = id;
    p.endpointId = "ep1";
    p.appKey = "firefox";
    p.titleKey = titleKey;
    p.ordinal = ordinal;
    p.topology = topologyFingerprint(topology);
    p.pos = pos;
    p.size = size;
    return p;
}
PlacementContext context(const std::vector<Display>& displays, Size current = {800, 600}) {
    PlacementContext c;
    c.displays = displays;
    c.metrics = {30, 2};
    c.desktopCount = 3;
    c.currentSize = current;
    return c;
}
const WindowKey kKey{"ep1", "firefox", "", 0};
}  // namespace

TEST(Topology, FingerprintIsOrderIndependentAndParsesBack) {
    std::vector<Display> swapped{kDesk[1], kDesk[0]};
    EXPECT_EQ(topologyFingerprint(kDesk), "2560x1440+0+0;1920x1080+2560+0");
    EXPECT_EQ(topologyFingerprint(swapped), topologyFingerprint(kDesk));
    const std::vector<Display> negative{display(0, {-1920, -200, 1920, 1080}), display(1, {0, 0, 2560, 1440}, true)};
    const std::string fp = topologyFingerprint(negative);
    EXPECT_EQ(fp, "1920x1080-1920-200;2560x1440+0+0");
    const auto parsed = parseTopologyFingerprint(fp);
    ASSERT_TRUE(parsed);
    ASSERT_EQ(parsed->size(), 2u);
    EXPECT_EQ((*parsed)[0].geometry, (Rect{-1920, -200, 1920, 1080}));
    EXPECT_EQ((*parsed)[1].geometry, (Rect{0, 0, 2560, 1440}));
    EXPECT_EQ(topologyFingerprint(*parsed), fp);
}

TEST(Topology, MalformedFingerprintsAreRejected) {
    for (const char* bad : {"", "abc", "1920x1080", "1920x1080+0", "0x0+0+0", "1920x+0+0", "1920x1080+0+0;",
                            "99999999999x1080+0+0", "1920x1080+0+0;;", "-5x10+0+0", "1920x1080+a+0"})
        EXPECT_FALSE(parseTopologyFingerprint(bad).has_value()) << bad;
    std::string many;
    for (int i = 0; i < 17; ++i)
        many += std::string(i ? ";" : "") + "100x100+" + std::to_string(i * 100) + "+0";
    EXPECT_FALSE(parseTopologyFingerprint(many).has_value());
    EXPECT_FALSE(parseTopologyFingerprint(std::string(600, '1')).has_value());
}

TEST(Topology, DistancePrefersSimilarArrangements) {
    const std::vector<Display> desk2{display(0, {0, 0, 2560, 1440}, true), display(1, {2560, 0, 1920, 1200})};
    EXPECT_DOUBLE_EQ(topologyDistance(kDesk, kDesk), 0.0);
    EXPECT_LT(topologyDistance(kDesk, desk2), topologyDistance(kDesk, kLaptop));
    EXPECT_DOUBLE_EQ(topologyDistance(kDesk, kLaptop), topologyDistance(kLaptop, kDesk));
}

TEST(PlacementKeys, AppAndTitleKeys) {
    EXPECT_EQ(makeAppKey("Firefox.desktop", "Navigator", "", ""), "firefox");
    EXPECT_EQ(makeAppKey("", "XTerm", "xterm", "x"), "xterm");
    EXPECT_EQ(makeAppKey("", " ", "inst", "x"), "inst");
    EXPECT_EQ(makeAppKey("", "", "", "My App"), "my app");
    EXPECT_EQ(makeAppKey("", "", "", ""), "unknown");
    EXPECT_EQ(makeTitleKey("Browser", "whatever"), "browser");
    EXPECT_EQ(makeTitleKey("", "report.odt - LibreOffice Writer"), "libreoffice writer");
    EXPECT_EQ(makeTitleKey("", "Inbox \xE2\x80\x94 Mozilla Thunderbird"), "mozilla thunderbird");
    EXPECT_EQ(makeTitleKey("", "a - b | c - Editor"), "editor");
    EXPECT_EQ(makeTitleKey("", "Terminal"), "");
    EXPECT_LE(makeTitleKey(std::string(500, 'R'), "").size(), 64u);
}

TEST(PlacementKeys, Ordinals) {
    EXPECT_EQ(nextOrdinal({}), 0);
    EXPECT_EQ(nextOrdinal({0, 1, 2}), 3);
    EXPECT_EQ(nextOrdinal({0, 2}), 1);
    EXPECT_EQ(nextOrdinal({1, 2}), 0);
}

TEST(Placement, ExactTopologyRestoresLocalStateAndAppliesSizeWhenAlone) {
    Placement p = stored("p1", kDesk, {3000, 200}, {1000, 700});
    p.displayId = 1;
    p.desktop = 2;
    p.minimised = true;
    const PlacementDecision d = decidePlacement({p}, kKey, context(kDesk));
    EXPECT_EQ(d.source, PlacementDecision::Source::Exact);
    EXPECT_EQ(d.placementId, "p1");
    EXPECT_EQ(d.pos, (Point{3000, 200}));
    EXPECT_EQ(d.display, 1);
    EXPECT_EQ(d.desktop, 2);
    EXPECT_TRUE(d.minimised);
    ASSERT_TRUE(d.requestSize);
    EXPECT_EQ(*d.requestSize, (Size{1000, 700}));
    EXPECT_FALSE(d.sizeWithheld);
}

TEST(Placement, SizeIsWithheldWhileAnotherClientIsAttached) {
    const Placement p = stored("p1", kDesk, {300, 200}, {1000, 700});
    PlacementContext c = context(kDesk);
    c.onlyClient = false;
    PlacementDecision d = decidePlacement({p}, kKey, c);
    EXPECT_EQ(d.pos, (Point{300, 200}));  // local state is still restored
    EXPECT_FALSE(d.requestSize.has_value());
    EXPECT_TRUE(d.sizeWithheld);
    EXPECT_EQ(d.storedSize, (Size{1000, 700}));
    c.explicitApply = true;  // "Apply my layout"
    d = decidePlacement({p}, kKey, c);
    ASSERT_TRUE(d.requestSize);
    EXPECT_FALSE(d.sizeWithheld);
    // Nothing to withhold when the shared size already matches.
    c.explicitApply = false;
    c.currentSize = {1000, 700};
    d = decidePlacement({p}, kKey, c);
    EXPECT_FALSE(d.sizeWithheld);
    EXPECT_FALSE(d.requestSize.has_value());
    EXPECT_TRUE(mayApplyStoredSize(true, false));
    EXPECT_TRUE(mayApplyStoredSize(false, true));
    EXPECT_FALSE(mayApplyStoredSize(false, false));
}

TEST(Placement, MatchesOrdinalAndPrefersTheTitleKeyThenRecency) {
    Placement first = stored("first", kDesk, {100, 100}, {800, 600}, 0);
    Placement second = stored("second", kDesk, {900, 100}, {800, 600}, 1);
    Placement role = stored("role", kDesk, {500, 500}, {800, 600}, 0, "browser");
    role.lastUsedMs = 1;
    first.lastUsedMs = 50;
    const std::vector<Placement> history{first, second, role};
    EXPECT_EQ(decidePlacement(history, {"ep1", "firefox", "", 1}, context(kDesk)).placementId, "second");
    EXPECT_EQ(decidePlacement(history, {"ep1", "firefox", "browser", 0}, context(kDesk)).placementId, "role");
    EXPECT_EQ(decidePlacement(history, {"ep1", "firefox", "other", 0}, context(kDesk)).placementId, "first");
    // Other endpoint, other app or an ordinal without history: cascade.
    EXPECT_EQ(decidePlacement(history, {"ep2", "firefox", "", 0}, context(kDesk)).source,
              PlacementDecision::Source::Cascade);
    EXPECT_EQ(decidePlacement(history, {"ep1", "xterm", "", 0}, context(kDesk)).source,
              PlacementDecision::Source::Cascade);
    EXPECT_EQ(decidePlacement(history, {"ep1", "firefox", "", 2}, context(kDesk)).source,
              PlacementDecision::Source::Cascade);
}

TEST(Placement, NearestTopologyIsScaledProportionally) {
    // Stored on the 2560x1440 desk display at its centre-ish; now on a 1280x720 laptop (half the size).
    Placement desk = stored("desk", kDesk, {640, 360}, {1200, 800});
    Placement other = stored(
        "triple",
        {display(0, {0, 0, 1920, 1080}, true), display(1, {1920, 0, 1920, 1080}), display(2, {3840, 0, 1920, 1080})},
        {4000, 100}, {800, 600});
    other.displayId = 2;
    const std::vector<Display> single{display(0, {0, 0, 2560, 1440}, true)};
    Placement near = stored("single", single, {640, 360}, {1200, 800});
    const PlacementDecision d = decidePlacement({other, near, desk}, kKey, context(kLaptop));
    EXPECT_EQ(d.source, PlacementDecision::Source::Scaled);
    EXPECT_EQ(d.placementId, "single");  // one display, like now
    EXPECT_EQ(d.pos, (Point{320, 180}));
    EXPECT_EQ(d.storedSize, (Size{600, 400}));
    ASSERT_TRUE(d.requestSize);
    EXPECT_EQ(d.display, 0);
    // An exact match always beats a nearer-looking scaled one.
    const Placement exact = stored("exact", kLaptop, {10, 10}, {640, 480});
    EXPECT_EQ(decidePlacement({near, exact}, kKey, context(kLaptop)).placementId, "exact");
    // A stored display that no longer exists maps onto the primary; the size is bounded by its work area.
    Placement second = stored("second", kDesk, {2560 + 960, 540}, {1900, 1000});
    second.displayId = 1;
    const PlacementDecision s = decidePlacement({second}, kKey, context(kLaptop));
    EXPECT_EQ(s.source, PlacementDecision::Source::Scaled);
    EXPECT_EQ(s.display, 0);
    EXPECT_EQ(s.pos, (Point{640, 360}));
    EXPECT_LE(s.storedSize.w, 1280 - 4);
    EXPECT_LE(s.storedSize.h, 680 - 34);
    // History with an unparsable topology is ignored.
    Placement junk = stored("junk", kDesk, {1, 1}, {1, 1});
    junk.topology = "garbage";
    EXPECT_EQ(decidePlacement({junk}, kKey, context(kLaptop)).source, PlacementDecision::Source::Cascade);
}

TEST(Placement, RestoredPositionsAreClampedToTheCurrentDisplays) {
    Placement p = stored("p", kLaptop, {5000, 5000}, {800, 600});
    PlacementDecision d = decidePlacement({p}, kKey, context(kLaptop));
    EXPECT_EQ(d.source, PlacementDecision::Source::Exact);
    EXPECT_EQ(d.pos, (Point{1280 - 64, 680 - 32}));
    p.desktop = 9;
    d = decidePlacement({p}, kKey, context(kLaptop));
    EXPECT_EQ(d.desktop, 2);  // only three desktops now
    p.displayId = 4;
    EXPECT_EQ(decidePlacement({p}, kKey, context(kLaptop)).display, 0);
}

TEST(Placement, CascadeStepsDiagonallyInsideTheWorkArea) {
    const Rect wa{0, 0, 1920, 1040};
    const Size outer{804, 634};
    const Point a = cascadePosition(wa, outer, 0), b = cascadePosition(wa, outer, 1), c = cascadePosition(wa, outer, 2);
    EXPECT_EQ(a, (Point{48, 48}));
    EXPECT_EQ(b, (Point{80, 80}));
    EXPECT_EQ(c, (Point{112, 112}));
    for (int i = 0; i < 60; ++i) {
        const Point p = cascadePosition(wa, outer, i);
        EXPECT_GE(p.x, wa.x);
        EXPECT_GE(p.y, wa.y);
        EXPECT_LE(p.x + outer.w, wa.right());
        EXPECT_LE(p.y + outer.h, wa.bottom());
    }
    // Larger than the work area: pinned to its origin.
    EXPECT_EQ(cascadePosition({10, 20, 640, 480}, {800, 600}, 3), (Point{10, 20}));
    PlacementContext ctx = context(kDesk);
    ctx.currentDesktop = 1;
    ctx.cascadeIndex = 2;
    const PlacementDecision d = decidePlacement({}, kKey, ctx);
    EXPECT_EQ(d.source, PlacementDecision::Source::Cascade);
    EXPECT_EQ(d.pos, (Point{112, 112}));
    EXPECT_EQ(d.desktop, 1);
    EXPECT_FALSE(d.requestSize.has_value());
    EXPECT_FALSE(d.sizeWithheld);
}

// Linux VM finding 2: Mousepad's "Save As" (1096x850 content) centred on a parent near the left edge opened at
// x = -108 / -116. A transient is centred over its parent and then kept wholly inside the work area.
TEST(TransientPlacement, CentredOverTheParentAndWhollyInsideTheWorkArea) {
    const FrameMetrics m;
    const std::vector<Display> xfce{display(0, {0, 0, 1280, 1024}, true, 44)};  // task bar strut at the bottom
    const Rect wa = xfce[0].workArea();
    const Size dialog = m.outer({1096, 850});
    // The finding's case: parent at 20,100, 640x480 content.
    const Rect parent{20, 100, m.outer({640, 480}).w, m.outer({640, 480}).h};
    const Point p = placeTransient(parent, dialog, xfce);
    EXPECT_GE(p.x, wa.x);
    EXPECT_GE(p.y, wa.y);
    EXPECT_LE(p.x + dialog.w, wa.right());
    EXPECT_LE(p.y + dialog.h, wa.bottom());
    // Room around the parent: exactly centred, as before.
    const Rect mid{400, 300, 480, 400};
    const Size small = m.outer({300, 200});
    EXPECT_EQ(placeTransient(mid, small, xfce), (Point{400 + (480 - small.w) / 2, 300 + (400 - small.h) / 2}));
    // Near the right / bottom edges it is pushed back in.
    const Point br = placeTransient({1200, 900, 200, 100}, small, xfce);
    EXPECT_EQ(br, (Point{wa.right() - small.w, wa.bottom() - small.h}));
    // Larger than the work area: pinned to its top-left (the title bar stays reachable).
    EXPECT_EQ(placeTransient(parent, {3000, 2000}, xfce), (Point{wa.x, wa.y}));
    // Two displays: the work area of the display showing the parent, not the primary.
    const Point second = placeTransient({2600, 50, 300, 200}, m.outer({800, 600}), kDesk);
    EXPECT_GE(second.x, kDesk[1].workArea().x);
    EXPECT_LE(second.x + m.outer({800, 600}).w, kDesk[1].workArea().right());
    EXPECT_GE(second.y, kDesk[1].workArea().y);
    // No displays known: plain centring.
    EXPECT_EQ(placeTransient({0, 0, 100, 100}, {50, 50}, {}), (Point{25, 25}));
}
