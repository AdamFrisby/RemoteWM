#include "test_support.h"

using namespace remotewm::layout;

TEST(Templates, AllBuiltInsTileTheFullAreaWithoutOverlap) {
    for (double aspect : {16.0 / 9.0, 32.0 / 9.0, 21.0 / 9.0, 9.0 / 16.0}) {
        for (const auto& name : templateNames()) {
            auto z = makeTemplate(name, "centre", aspect);
            if (name == "centre-16:9+rails" && aspect < 2.0) {
                EXPECT_FALSE(z.has_value());
                continue;
            }
            ASSERT_TRUE(z.has_value()) << name;
            EXPECT_NEAR(coveredArea(*z, "centre"), 1.0, 1e-9) << name << " @" << aspect;
            EXPECT_TRUE(validateZones(*z, ZoneEditOptions{0.05, 0.05, 0.012, true, {}}).empty()) << name;
        }
    }
    for (const char* g : {"grid-1", "grid-2", "grid-3", "grid-5", "grid-7", "grid-12", "grid-3x2", "grid-4x1"}) {
        auto z = makeTemplate(g, "d", 32.0 / 9.0);
        ASSERT_TRUE(z.has_value()) << g;
        EXPECT_NEAR(coveredArea(*z, "d"), 1.0, 1e-9) << g;
        EXPECT_TRUE(validateZones(*z, ZoneEditOptions{0.01, 0.01, 0.012, true, {}}).empty()) << g;
    }
    EXPECT_EQ(makeTemplate("grid-5", "d")->size(), 5u);
    EXPECT_EQ(makeTemplate("grid-3x2", "d")->size(), 6u);
    EXPECT_FALSE(makeTemplate("nope", "d").has_value());
    EXPECT_FALSE(makeTemplate("grid-0", "d").has_value());
    EXPECT_FALSE(makeTemplate("grid-999", "d").has_value());
}

TEST(Templates, SpecificGeometry) {
    auto c = *makeTemplate("centre-16:9+rails", "centre", 5120.0 / 1440.0, "Centre/");
    ASSERT_EQ(c.size(), 3u);
    EXPECT_EQ(c[1].name, "Centre/Centre");
    EXPECT_NEAR(zoneAspect(c[1], 5120.0 / 1440.0), 16.0 / 9.0, 1e-9);
    EXPECT_NEAR(c[0].rect.w, c[2].rect.w, 1e-9);
    auto pip = *makeTemplate("full+pip", "d");
    EXPECT_TRUE(pip[1].floating);
    EXPECT_TRUE(validateZones(pip).empty());  // intentional overlap is allowed for PiP
    auto q = *makeTemplate("25/50/25", "d");
    EXPECT_DOUBLE_EQ(q[1].rect.w, 0.5);
    // deterministic ids
    EXPECT_EQ((*makeTemplate("66/34", "centre"))[0].id, (*makeTemplate("66/34", "centre"))[0].id);
    EXPECT_NE((*makeTemplate("66/34", "centre"))[0].id, (*makeTemplate("66/34", "left"))[0].id);
}

TEST(ZoneEdit, SplitResizeMergeKeepTilingGapFree) {
    auto zones = *makeTemplate("66/34", "c", 32.0 / 9.0);
    const remotewm::ZoneId mainId = zones[0].id, secId = zones[1].id;

    auto split = splitZone(zones, secId, Axis::Horizontal, 0.5, {}, "Secondary Bottom");
    ASSERT_TRUE(split.has_value()) << split.error().message;
    ASSERT_EQ(split->size(), 3u);
    EXPECT_NEAR(coveredArea(*split, "c"), 1.0, 1e-9);
    EXPECT_TRUE(validateZones(*split).empty());
    EXPECT_EQ((*split)[1].id, secId);
    EXPECT_EQ((*split)[2].name, "Secondary Bottom");

    // keyboard nudge: move Main's right edge left; both stacked neighbours follow
    ZoneEditOptions noSnap;
    noSnap.snap = false;
    auto nudged = resizeZoneEdge(*split, mainId, Edge::Right, -0.05, noSnap);
    ASSERT_TRUE(nudged.has_value()) << nudged.error().message;
    EXPECT_NEAR((*nudged)[0].rect.w, 0.61, 1e-9);
    EXPECT_NEAR((*nudged)[1].rect.x, 0.61, 1e-9);
    EXPECT_NEAR((*nudged)[2].rect.x, 0.61, 1e-9);
    EXPECT_NEAR((*nudged)[2].rect.right(), 1.0, 1e-9);
    EXPECT_NEAR(coveredArea(*nudged, "c"), 1.0, 1e-9);
    EXPECT_TRUE(validateZones(*nudged).empty());

    // snapping: 0.66 + 0.005 lands on the 2/3 snap line
    auto snapped = resizeZoneEdge(zones, mainId, Edge::Right, 0.005);
    ASSERT_TRUE(snapped.has_value());
    EXPECT_NEAR((*snapped)[0].rect.w, 2.0 / 3.0, 1e-9);
    // a nudge away from a snap line always makes progress (never snaps back to its origin)
    auto half = *makeTemplate("50/50", "c");
    auto moved = resizeZoneEdge(half, half[0].id, Edge::Right, 0.004);
    ASSERT_TRUE(moved.has_value());
    EXPECT_NEAR((*moved)[0].rect.w, 0.504, 1e-9);

    // minimum size is enforced
    EXPECT_FALSE(resizeZoneEdge(zones, mainId, Edge::Right, 0.30, noSnap).has_value());
    EXPECT_FALSE(splitZone(zones, secId, Axis::Vertical, 0.1).has_value());
    EXPECT_FALSE(splitZone(zones, secId, Axis::Vertical, 1.5).has_value());

    // merge back
    auto merged = mergeZones(*split, (*split)[1].id, (*split)[2].id);
    ASSERT_TRUE(merged.has_value());
    ASSERT_EQ(merged->size(), 2u);
    EXPECT_TRUE(nearlyEqual((*merged)[1].rect, zones[1].rect));
    // non-rectangular union is rejected
    EXPECT_FALSE(mergeZones(*split, mainId, (*split)[2].id).has_value());
    EXPECT_FALSE(mergeZones(zones, mainId, mainId).has_value());
}

TEST(ZoneEdit, PercentageEntryRenameAndValidation) {
    auto zones = *makeTemplate("50/50", "c");
    EXPECT_FALSE(setZoneRect(zones, zones[0].id, NormRect{0, 0, 0.6, 1}).has_value());  // would overlap Right
    EXPECT_FALSE(setZoneRect(zones, zones[0].id, NormRect{0, 0, 1.2, 1}).has_value());
    auto ok = setZoneRect(zones, zones[0].id, NormRect{0, 0, 0.4, 1});
    ASSERT_TRUE(ok.has_value());
    EXPECT_NEAR(coveredArea(*ok, "c"), 0.9, 1e-9);

    auto renamed = renameZone(zones, zones[0].id, "Editor");
    ASSERT_TRUE(renamed.has_value());
    EXPECT_EQ((*renamed)[0].name, "Editor");
    EXPECT_EQ((*renamed)[0].id, zones[0].id);
    EXPECT_FALSE(renameZone(zones, zones[0].id, "Right").has_value());

    std::vector<Zone> bad = zones;
    bad[1].rect = NormRect{0.4, 0, 0.6, 1};
    bad.push_back(bad[0]);
    bad.back().rect = NormRect{0.99, 0, 0.01, 1};
    const auto issues = validateZones(bad);
    bool overlap = false, small = false, dup = false;
    for (const auto& i : issues) {
        overlap |= i.kind == ZoneIssueKind::Overlap;
        small |= i.kind == ZoneIssueKind::TooSmall;
        dup |= i.kind == ZoneIssueKind::DuplicateName;
    }
    EXPECT_TRUE(overlap && small && dup);
    const std::vector<double> lines{0.0, 0.5, 1.0};
    EXPECT_DOUBLE_EQ(snapValue(0.495, lines, 0.01), 0.5);
    EXPECT_DOUBLE_EQ(snapValue(0.48, lines, 0.01), 0.48);
}
