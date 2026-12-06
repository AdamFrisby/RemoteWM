#include <gtest/gtest.h>

#include "test_support.h"

using namespace remotewm::desktop;

TEST(Snap, HalvesQuartersAndThirdsTileTheWorkAreaExactly) {
    for (const Rect wa : {Rect{0, 0, 1920, 1040}, Rect{100, 30, 1921, 1037}, Rect{0, 0, 3440, 1400}}) {
        const Rect l = snapRect(SnapSlot::Left, wa), r = snapRect(SnapSlot::Right, wa);
        EXPECT_EQ(l.x, wa.x);
        EXPECT_EQ(l.right(), r.x);
        EXPECT_EQ(r.right(), wa.right());
        EXPECT_EQ(l.h, wa.h);
        const Rect t = snapRect(SnapSlot::Top, wa), b = snapRect(SnapSlot::Bottom, wa);
        EXPECT_EQ(t.bottom(), b.y);
        EXPECT_EQ(b.bottom(), wa.bottom());
        const Rect tl = snapRect(SnapSlot::TopLeft, wa), tr = snapRect(SnapSlot::TopRight, wa),
                   bl = snapRect(SnapSlot::BottomLeft, wa), br = snapRect(SnapSlot::BottomRight, wa);
        EXPECT_EQ(tl.area() + tr.area() + bl.area() + br.area(), wa.area());
        EXPECT_EQ(tl.right(), tr.x);
        EXPECT_EQ(tl.bottom(), bl.y);
        EXPECT_EQ(br.right(), wa.right());
        EXPECT_EQ(br.bottom(), wa.bottom());
        const Rect a = snapRect(SnapSlot::ThirdLeft, wa), c = snapRect(SnapSlot::ThirdCentre, wa),
                   e = snapRect(SnapSlot::ThirdRight, wa);
        EXPECT_EQ(a.right(), c.x);
        EXPECT_EQ(c.right(), e.x);
        EXPECT_EQ(e.right(), wa.right());
        EXPECT_EQ(a.w + c.w + e.w, wa.w);
        EXPECT_EQ(snapRect(SnapSlot::TwoThirdsLeft, wa).right(), e.x);
        EXPECT_EQ(snapRect(SnapSlot::TwoThirdsRight, wa).x, c.x);
        EXPECT_EQ(snapRect(SnapSlot::TwoThirdsRight, wa).right(), wa.right());
        EXPECT_EQ(snapRect(SnapSlot::Maximised, wa), wa);
    }
}

TEST(Snap, SlotNamesRoundTrip) {
    for (int i = 0; i <= static_cast<int>(SnapSlot::Maximised); ++i) {
        const auto slot = static_cast<SnapSlot>(i);
        EXPECT_EQ(snapSlotFromString(toString(slot)), slot);
    }
    EXPECT_EQ(snapSlotFromString("nonsense"), SnapSlot::None);
    EXPECT_EQ(snapSlotFromString(""), SnapSlot::None);
}

TEST(Snap, Ultrawide) {
    EXPECT_TRUE(isUltrawide({0, 0, 3440, 1440}));
    EXPECT_TRUE(isUltrawide({0, 0, 5120, 1440}));
    EXPECT_FALSE(isUltrawide({0, 0, 1920, 1080}));
    EXPECT_FALSE(isUltrawide({0, 0, 1080, 1920}));
    EXPECT_FALSE(isUltrawide({0, 0, 100, 0}));
}

TEST(Snap, EdgeDragSelectsSlotsWithAPreview) {
    const std::vector<Display> one{display(0, {0, 0, 1920, 1080}, true, 40)};
    EXPECT_FALSE(detectEdgeSnap({900, 500}, one).has_value());
    auto s = detectEdgeSnap({900, 2}, one);
    ASSERT_TRUE(s);
    EXPECT_EQ(s->slot, SnapSlot::Maximised);
    EXPECT_EQ(s->preview, (Rect{0, 0, 1920, 1040}));  // the work area, not the display
    s = detectEdgeSnap({3, 500}, one);
    ASSERT_TRUE(s);
    EXPECT_EQ(s->slot, SnapSlot::Left);
    EXPECT_EQ(s->preview, (Rect{0, 0, 960, 1040}));
    s = detectEdgeSnap({1917, 500}, one);
    ASSERT_TRUE(s);
    EXPECT_EQ(s->slot, SnapSlot::Right);
    EXPECT_EQ(detectEdgeSnap({2, 30}, one)->slot, SnapSlot::TopLeft);
    EXPECT_EQ(detectEdgeSnap({40, 1}, one)->slot, SnapSlot::TopLeft);
    EXPECT_EQ(detectEdgeSnap({1918, 40}, one)->slot, SnapSlot::TopRight);
    EXPECT_EQ(detectEdgeSnap({1, 1050}, one)->slot, SnapSlot::BottomLeft);
    EXPECT_EQ(detectEdgeSnap({1919, 1079}, one)->slot, SnapSlot::BottomRight);
    EXPECT_FALSE(detectEdgeSnap({900, 1079}, one).has_value());  // the bottom edge alone does nothing
    EXPECT_FALSE(detectEdgeSnap({5000, 5000}, one).has_value());
}

TEST(Snap, InnerEdgesBetweenDisplaysDoNotSnap) {
    const std::vector<Display> two{display(0, {0, 0, 1920, 1080}, true), display(1, {1920, 0, 1920, 1080})};
    EXPECT_FALSE(detectEdgeSnap({1917, 500}, two).has_value());  // crossing to the right display
    EXPECT_FALSE(detectEdgeSnap({1922, 500}, two).has_value());
    auto s = detectEdgeSnap({3838, 500}, two);
    ASSERT_TRUE(s);
    EXPECT_EQ(s->slot, SnapSlot::Right);
    EXPECT_EQ(s->display, 1);
    EXPECT_EQ(s->preview, (Rect{2880, 0, 960, 1080}));
    // Top edge near the inner boundary maximises rather than quartering.
    EXPECT_EQ(detectEdgeSnap({1900, 1}, two)->slot, SnapSlot::Maximised);
    // A shorter neighbour: the part of the edge that sticks out is an outer edge.
    const std::vector<Display> uneven{display(0, {0, 0, 1920, 1080}, true), display(1, {1920, 0, 1280, 720})};
    EXPECT_FALSE(detectEdgeSnap({1918, 300}, uneven).has_value());
    EXPECT_EQ(detectEdgeSnap({1918, 900}, uneven)->slot, SnapSlot::Right);
}

TEST(Snap, KeyboardCycleFollowsMetaArrowSemantics) {
    using A = KeySnap::Action;
    using S = SnapSlot;
    using K = SnapKey;
    const auto snap = [](S s) { return KeySnap{A::Snap, s}; };
    // Free window.
    EXPECT_EQ(keyboardSnap(S::None, false, K::Left, false), snap(S::Left));
    EXPECT_EQ(keyboardSnap(S::None, false, K::Right, false), snap(S::Right));
    EXPECT_EQ(keyboardSnap(S::None, false, K::Up, false).action, A::Maximise);
    EXPECT_EQ(keyboardSnap(S::None, false, K::Down, false).action, A::Minimise);
    // Maximised.
    EXPECT_EQ(keyboardSnap(S::None, true, K::Down, false).action, A::Restore);
    EXPECT_EQ(keyboardSnap(S::None, true, K::Up, false).action, A::None);
    EXPECT_EQ(keyboardSnap(S::None, true, K::Left, false), snap(S::Left));
    // Halves to quarters and back.
    EXPECT_EQ(keyboardSnap(S::Left, false, K::Up, false), snap(S::TopLeft));
    EXPECT_EQ(keyboardSnap(S::Left, false, K::Down, false), snap(S::BottomLeft));
    EXPECT_EQ(keyboardSnap(S::Left, false, K::Right, false).action, A::Restore);
    EXPECT_EQ(keyboardSnap(S::Left, false, K::Left, false).action, A::None);
    EXPECT_EQ(keyboardSnap(S::Right, false, K::Left, false).action, A::Restore);
    EXPECT_EQ(keyboardSnap(S::TopLeft, false, K::Down, false), snap(S::Left));
    EXPECT_EQ(keyboardSnap(S::TopLeft, false, K::Right, false), snap(S::TopRight));
    EXPECT_EQ(keyboardSnap(S::TopLeft, false, K::Up, false).action, A::Maximise);
    EXPECT_EQ(keyboardSnap(S::BottomRight, false, K::Up, false), snap(S::Right));
    EXPECT_EQ(keyboardSnap(S::BottomRight, false, K::Left, false), snap(S::BottomLeft));
    EXPECT_EQ(keyboardSnap(S::BottomLeft, false, K::Down, false).action, A::Minimise);
    // Ultrawide: pressing towards the same side again walks half -> third -> two thirds -> half.
    EXPECT_EQ(keyboardSnap(S::Left, false, K::Left, true), snap(S::ThirdLeft));
    EXPECT_EQ(keyboardSnap(S::ThirdLeft, false, K::Left, true), snap(S::TwoThirdsLeft));
    EXPECT_EQ(keyboardSnap(S::TwoThirdsLeft, false, K::Left, true), snap(S::Left));
    EXPECT_EQ(keyboardSnap(S::ThirdLeft, false, K::Right, true), snap(S::ThirdCentre));
    EXPECT_EQ(keyboardSnap(S::ThirdCentre, false, K::Right, true), snap(S::ThirdRight));
    EXPECT_EQ(keyboardSnap(S::ThirdRight, false, K::Right, true), snap(S::TwoThirdsRight));
    EXPECT_EQ(keyboardSnap(S::TwoThirdsRight, false, K::Right, true), snap(S::Right));
    EXPECT_EQ(keyboardSnap(S::ThirdCentre, false, K::Down, true).action, A::Restore);
    EXPECT_EQ(keyboardSnap(S::Top, false, K::Left, false), snap(S::TopLeft));
    EXPECT_EQ(keyboardSnap(S::Bottom, false, K::Up, false).action, A::Restore);
}

TEST(Snap, SizeHints) {
    SizeHints h;
    EXPECT_EQ(applySizeHints({0, -5}, h), (Size{1, 1}));
    h.min = {200, 100};
    h.max = {1000, 0};
    EXPECT_EQ(applySizeHints({50, 50}, h), (Size{200, 100}));
    EXPECT_EQ(applySizeHints({5000, 5000}, h), (Size{1000, 5000}));
    h.inc = {9, 18};  // a terminal: whole character cells above the minimum
    EXPECT_EQ(applySizeHints({300, 300}, h), (Size{200 + 99, 100 + 198}));
    h.max = {100, 50};  // inconsistent hints (max < min): the maximum is ignored
    EXPECT_EQ(applySizeHints({150, 60}, h), (Size{200, 100}));
    EXPECT_EQ(applySizeHints({500, 500}, h), (Size{200 + 297, 100 + 396}));
    // xterm: base = borders + scrollbar, one cell = 6x13, minimum = base + one cell. Increments count from the
    // base size, not from the minimum (the agent's rule; `base` is forwarded by core for this).
    SizeHints x;
    x.base = {19, 4};
    x.inc = {6, 13};
    x.min = {25, 17};
    EXPECT_EQ(applySizeHints({499, 316}, x), (Size{19 + 80 * 6, 4 + 24 * 13}));
    EXPECT_EQ(applySizeHints({504, 329}, x), (Size{19 + 80 * 6, 4 + 25 * 13}));
    x.min = {30, 20};  // a minimum off the lattice: the first lattice size at or above it
    EXPECT_EQ(applySizeHints({1, 1}, x), (Size{31, 30}));
    EXPECT_EQ(applySizeHints({32, 31}, x), (Size{31, 30}));
}

TEST(Snap, FitContentNeverUpscalesAndCentres) {
    Presentation p = fitContent({800, 600}, {0, 0, 1600, 1200});
    EXPECT_DOUBLE_EQ(p.scale, 1.0);
    EXPECT_EQ(p.dest, (Rect{400, 300, 800, 600}));
    EXPECT_TRUE(p.letterboxed);
    p = fitContent({3200, 1200}, {10, 20, 1600, 1200});
    EXPECT_DOUBLE_EQ(p.scale, 0.5);
    EXPECT_EQ(p.dest, (Rect{10, 20 + 300, 1600, 600}));
    p = fitContent({1600, 1200}, {0, 0, 1600, 1200});
    EXPECT_FALSE(p.letterboxed);
    EXPECT_EQ(p.dest, (Rect{0, 0, 1600, 1200}));
    p = fitContent({800, 600}, {5, 5, 1600, 1200}, false);
    EXPECT_EQ(p.dest, (Rect{5, 5, 800, 600}));
    EXPECT_EQ(fitContent({0, 0}, {5, 5, 100, 100}).dest.w, 0);
}

TEST(Snap, ResizeFrameAnchorsTheOppositeEdges) {
    const FrameMetrics m{30, 2};
    const Rect start{100, 100, 804, 634};  // content 800x600
    SizeHints h;
    EXPECT_EQ(resizeFrame(start, EdgeRight | EdgeBottom, 50, 20, h, m), (Rect{100, 100, 854, 654}));
    EXPECT_EQ(resizeFrame(start, EdgeLeft, -50, 999, h, m), (Rect{50, 100, 854, 634}));
    EXPECT_EQ(resizeFrame(start, EdgeTop | EdgeLeft, 100, 100, h, m), (Rect{200, 200, 704, 534}));
    h.min = {600, 500};
    // Shrinking past the minimum stops there, with the right/bottom edge still anchored.
    const Rect r = resizeFrame(start, EdgeLeft | EdgeTop, 700, 700, h, m);
    EXPECT_EQ(r.size(), (Size{604, 534}));
    EXPECT_EQ(r.right(), start.right());
    EXPECT_EQ(r.bottom(), start.bottom());
}
