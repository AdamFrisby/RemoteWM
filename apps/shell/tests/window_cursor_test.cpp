#include <gtest/gtest.h>

#include <QCursor>
#include <array>

#include "remotewm/render/remote_surface_item.h"

namespace {
using namespace remotewm::render;

class CursorSource final : public IFrameSource {
public:
    std::optional<FrameView> acquireLatest() override { return std::nullopt; }
    void release() override {}
    void setWakeCallback(std::function<void()>) override {}
    CursorState cursor() const override { return state; }
    CursorState state;
    std::array<std::uint8_t, 16> pixels{};
};

class WindowCursor : public testing::Test {
protected:
    QQuickItem pointer;
    RemoteSurfaceItem surface;
    std::shared_ptr<CursorSource> source = std::make_shared<CursorSource>();

    void SetUp() override {
        surface.setCursorTarget(&pointer);
        surface.setWindowCursorFallback(true);
        surface.setLocalCursor(true);
        surface.setFrameSource(source);
    }

    void refresh() {
        ++source->state.shapeSequence;
        surface.setLive(false);
        surface.setLive(true);
    }
};

TEST_F(WindowCursor, MissingShapeAndExplicitHideAreDistinct) {
    EXPECT_EQ(pointer.cursor().shape(), Qt::ArrowCursor);
    source->state.known = source->state.hidden = true;
    refresh();
    EXPECT_EQ(pointer.cursor().shape(), Qt::BlankCursor);
    source->state.hidden = false;
    refresh();
    EXPECT_EQ(pointer.cursor().shape(), Qt::ArrowCursor);
}

TEST_F(WindowCursor, TransparentShapeFallsBackAndVisiblePixelsRestoreCustomCursor) {
    auto& c = source->state;
    c.known = true;
    c.width = c.height = 2;
    c.bgra = source->pixels.data();
    c.hotspotX = 1;
    refresh();
    EXPECT_EQ(pointer.cursor().shape(), Qt::ArrowCursor);
    source->pixels.back() = 255;
    refresh();
    EXPECT_EQ(pointer.cursor().shape(), Qt::BitmapCursor);
    EXPECT_EQ(pointer.cursor().hotSpot(), QPoint(1, 0));
    c.hidden = true;
    refresh();
    EXPECT_EQ(pointer.cursor().shape(), Qt::BlankCursor);
    c.hidden = false;
    refresh();
    EXPECT_EQ(pointer.cursor().shape(), Qt::BitmapCursor);
    source->pixels.back() = 0;
    refresh();
    EXPECT_EQ(pointer.cursor().shape(), Qt::ArrowCursor);
}

TEST_F(WindowCursor, DesktopStillAllowsEmbeddedPointerAndTransparentShape) {
    surface.setWindowCursorFallback(false);
    EXPECT_EQ(pointer.cursor().shape(), Qt::BlankCursor);
    source->state.known = true;
    source->state.width = source->state.height = 2;
    source->state.bgra = source->pixels.data();
    refresh();
    EXPECT_EQ(pointer.cursor().shape(), Qt::BitmapCursor);
    surface.setWindowCursorFallback(true);
    EXPECT_EQ(pointer.cursor().shape(), Qt::ArrowCursor);
}

TEST_F(WindowCursor, ReplacingSourceDoesNotReuseHiddenCursor) {
    source->state.known = source->state.hidden = true;
    refresh();
    EXPECT_EQ(pointer.cursor().shape(), Qt::BlankCursor);
    surface.setFrameSource(nullptr);
    EXPECT_EQ(pointer.cursor().shape(), Qt::ArrowCursor);
}
}  // namespace
