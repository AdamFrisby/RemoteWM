#include "remotewm/seamless/host_color.h"

#include <gtest/gtest.h>

#include <set>

using namespace remotewm::seamless;
using remotewm::EndpointId;

TEST(HostColor, PaletteIsWellSeparatedIncludingDeuteranopia) {
    const auto p = HostColorAssigner::palette();
    ASSERT_GE(p.size(), 8u);
    double minNormal = 1e9, minDeut = 1e9;
    for (std::size_t i = 0; i < p.size(); ++i)
        for (std::size_t j = i + 1; j < p.size(); ++j) {
            minNormal = std::min(minNormal, colorDistance(p[i], p[j]));
            minDeut = std::min(minDeut, colorDistanceDeuteranopia(p[i], p[j]));
        }
    RecordProperty("min_distance_normal", std::to_string(minNormal));
    RecordProperty("min_distance_deuteranopia", std::to_string(minDeut));
    EXPECT_GT(minNormal, 20.0);
    EXPECT_GT(minDeut, 15.0);
    double minDeut7 = 1e9;
    for (std::size_t i = 0; i < 7; ++i)
        for (std::size_t j = i + 1; j < 7; ++j)
            minDeut7 = std::min(minDeut7, colorDistanceDeuteranopia(p[i], p[j]));
    EXPECT_GT(minDeut7, 15.0);
    // Never grey/black/white: those read as ordinary chrome.
    for (const Rgb c : p) {
        EXPECT_GT(colorDistance(c, Rgb{0, 0, 0}), 20.0);
        EXPECT_GT(colorDistance(c, Rgb{255, 255, 255}), 15.0);
    }
}

TEST(HostColor, DeterministicForKnownId) {
    const auto id = *EndpointId::parse("3f2b8c1e-0d4a-4b6f-9e7a-1c2d3e4f5a6b");
    const int slot = HostColorAssigner::preferredSlot(id);
    EXPECT_EQ(slot, HostColorAssigner::preferredSlot(id));
    HostColorAssigner a, b;
    EXPECT_EQ(a.colorFor(id).rgb, b.colorFor(id).rgb);
    EXPECT_EQ(a.colorFor(id).paletteIndex, slot);
    EXPECT_EQ(a.colorFor(id).rgb, HostColorAssigner::palette()[static_cast<std::size_t>(slot)]);
    EXPECT_FALSE(a.colorFor(id).tag.empty());
}

TEST(HostColor, DistinctUntilPaletteExhaustedThenFlaggedReused) {
    HostColorAssigner a;
    const std::size_t n = HostColorAssigner::palette().size();
    std::set<int> used;
    std::vector<EndpointId> ids;
    for (std::size_t i = 0; i < n; ++i) {
        ids.push_back(EndpointId::generate());
        const HostColor c = a.colorFor(ids.back());
        EXPECT_EQ(c.source, HostColor::Source::Palette);
        EXPECT_TRUE(used.insert(c.paletteIndex).second) << "colour reused before palette exhausted";
    }
    const auto extra = EndpointId::generate();
    EXPECT_EQ(a.colorFor(extra).source, HostColor::Source::PaletteReused);
    // Stable: asking again never changes an assignment.
    for (const auto& id : ids)
        EXPECT_EQ(a.colorFor(id).paletteIndex, a.colorFor(id).paletteIndex);
    a.forget(extra);
    EXPECT_EQ(a.peek(extra), std::nullopt);
}

TEST(HostColor, PersistedAssignmentsSurviveRestartRegardlessOfOrder) {
    HostColorAssigner a;
    std::vector<EndpointId> ids;
    for (int i = 0; i < 9; ++i)
        ids.push_back(EndpointId::generate());
    std::vector<Rgb> before;
    for (const auto& id : ids)
        before.push_back(a.colorFor(id).rgb);
    a.setOverride(ids[2], Rgb{1, 2, 3});
    HostColorAssigner b;
    b.restore(a.exportAssignments());
    for (std::size_t i = ids.size(); i-- > 0;) {  // reverse order
        if (i == 2)
            continue;
        EXPECT_EQ(b.colorFor(ids[i]).rgb, before[i]);
    }
    EXPECT_EQ(b.colorFor(ids[2]).rgb, (Rgb{1, 2, 3}));
    EXPECT_EQ(b.colorFor(ids[2]).source, HostColor::Source::UserOverride);
    b.clearOverride(ids[2]);
    EXPECT_EQ(b.colorFor(ids[2]).rgb, before[2]);
}

TEST(HostColor, RestoreDropsInvalidSlots) {
    HostColorAssigner a;
    const auto id = EndpointId::generate();
    a.restore({{id, 9999, std::nullopt}, {EndpointId::generate(), -7, std::nullopt}});
    EXPECT_EQ(a.peek(id), std::nullopt);
    EXPECT_EQ(a.colorFor(id).paletteIndex, HostColorAssigner::preferredSlot(id));
}

TEST(HostColor, HexRoundTrip) {
    EXPECT_EQ((Rgb{0xE6, 0x9F, 0x00}).toHex(), "#e69f00");
    EXPECT_EQ(Rgb::parseHex("#E69F00"), (Rgb{0xE6, 0x9F, 0x00}));
    EXPECT_EQ(Rgb::parseHex("0072b2"), (Rgb{0x00, 0x72, 0xB2}));
    EXPECT_EQ(Rgb::parseHex("#12345"), std::nullopt);
    EXPECT_EQ(Rgb::parseHex("#12345g"), std::nullopt);
    EXPECT_EQ(Rgb::parseHex(""), std::nullopt);
}
