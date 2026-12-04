// Synthetic animated desktop for demo mode and renderer tests. GUI-thread only.
#pragma once
#include <QColor>
#include <QImage>
#include <QRect>
#include <QString>
#include <QVector>
#include <functional>
#include <vector>

#include "rws/render/frame_source.h"

namespace rws::render {

class TestPatternFrameSource final : public IFrameSource {
public:
    struct Config {
        QString hostName;
        QString os = QStringLiteral("linux");  // linux | windows | macos
        QColor accent = QColor(0x4f, 0xc3, 0xf7);
        QSize size = QSize(1920, 1080);
        int variant = 0;
    };
    struct FakeWindow {
        QString id;
        QString title;
        QString app;
        QRect rect;  // remote framebuffer pixels, including the fake title bar
    };

    explicit TestPatternFrameSource(Config config);

    std::optional<FrameView> acquireLatest() override;
    void release() override {}
    CursorState cursor() const override { return m_cursor; }
    void setWakeCallback(std::function<void()> cb) override { m_wake = std::move(cb); }

    void advance();                 // render the next animation step (partial update) and wake consumers
    void setCursorPosition(int x, int y);
    const QVector<FakeWindow>& windows() const { return m_windows; }
    QSize size() const { return m_cfg.size; }
    quint64 sequence() const { return m_sequence; }

private:
    void renderBase();
    void renderDynamic(bool full);
    QRect clockRect() const;
    QRect tickerRect() const;
    QRect ballRect(quint64 step) const;

    Config m_cfg;
    QImage m_base;
    QImage m_frame;
    QVector<FakeWindow> m_windows;
    std::vector<DirtyRect> m_dirty;
    quint64 m_sequence = 0;
    quint64 m_step = 0;
    CursorState m_cursor;
    std::function<void()> m_wake;
};

}  // namespace rws::render
