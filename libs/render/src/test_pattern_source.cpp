#include "remotewm/render/test_pattern_source.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QFont>
#include <QLinearGradient>
#include <QPainter>
#include <cmath>

namespace remotewm::render {

namespace {
QFont uiFont(int px, bool bold = false, bool mono = false) {
    QFont f(mono ? QStringLiteral("DejaVu Sans Mono") : QStringLiteral("DejaVu Sans"));
    if (mono)
        f.setStyleHint(QFont::Monospace);
    f.setPixelSize(px);
    f.setBold(bold);
    return f;
}

void drawWindow(QPainter& p, const QString& os, const QRect& r, const QString& title, const QColor& accent, int kind) {
    const int th = os == QLatin1String("macos") ? 30 : 34;
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, 70));
    p.drawRoundedRect(r.adjusted(-4, 2, 6, 10), 10, 10);
    const QColor body = kind == 1
                            ? QColor(0x0f, 0x11, 0x17)
                            : (os == QLatin1String("linux") ? QColor(0x1e, 0x21, 0x2b) : QColor(0xf6, 0xf7, 0xf9));
    const QColor bar = os == QLatin1String("windows") ? QColor(0xff, 0xff, 0xff)
                       : os == QLatin1String("macos") ? QColor(0xe6, 0xe4, 0xe8)
                                                      : QColor(0x2a, 0x2e, 0x3b);
    const QColor barText = os == QLatin1String("linux") ? QColor(0xe0, 0xe4, 0xee) : QColor(0x30, 0x34, 0x40);
    const int radius = os == QLatin1String("windows") ? 4 : 9;
    p.setBrush(body);
    p.drawRoundedRect(r, radius, radius);
    p.setBrush(bar);
    p.drawRoundedRect(QRect(r.x(), r.y(), r.width(), th), radius, radius);
    p.drawRect(QRect(r.x(), r.y() + th / 2, r.width(), th / 2));
    p.setFont(uiFont(14, os != QLatin1String("windows")));
    p.setPen(barText);
    if (os == QLatin1String("macos")) {
        p.drawText(QRect(r.x(), r.y(), r.width(), th), Qt::AlignCenter, title);
        p.setPen(Qt::NoPen);
        const QColor lights[3] = {QColor(0xff, 0x5f, 0x57), QColor(0xfe, 0xbc, 0x2e), QColor(0x28, 0xc8, 0x40)};
        for (int i = 0; i < 3; ++i) {
            p.setBrush(lights[i]);
            p.drawEllipse(QPoint(r.x() + 18 + i * 20, r.y() + th / 2), 6, 6);
        }
    } else if (os == QLatin1String("windows")) {
        p.drawText(QRect(r.x() + 14, r.y(), r.width() - 160, th), Qt::AlignVCenter | Qt::AlignLeft, title);
        p.setPen(QPen(QColor(0x40, 0x44, 0x50), 1.4));
        const int bx = r.right() - 138;
        p.drawLine(bx + 16, r.y() + th / 2, bx + 28, r.y() + th / 2);
        p.setBrush(Qt::NoBrush);
        p.drawRect(bx + 62, r.y() + th / 2 - 6, 11, 11);
        p.drawLine(bx + 108, r.y() + th / 2 - 6, bx + 120, r.y() + th / 2 + 6);
        p.drawLine(bx + 120, r.y() + th / 2 - 6, bx + 108, r.y() + th / 2 + 6);
    } else {
        p.drawText(QRect(r.x() + 14, r.y(), r.width() - 100, th), Qt::AlignVCenter | Qt::AlignLeft, title);
        p.setPen(Qt::NoPen);
        for (int i = 0; i < 3; ++i) {
            p.setBrush(i == 0 ? accent : QColor(0x55, 0x5b, 0x6e));
            p.drawEllipse(QPoint(r.right() - 20 - i * 22, r.y() + th / 2), 7, 7);
        }
    }
    // Content
    const QRect c = r.adjusted(0, th, 0, 0);
    p.setClipRect(c.adjusted(1, 0, -1, -1));
    if (kind == 0) {  // code editor
        const bool dark = os == QLatin1String("linux");
        p.setPen(Qt::NoPen);
        p.setBrush(dark ? QColor(0x17, 0x19, 0x21) : QColor(0xea, 0xec, 0xf0));
        p.drawRect(QRect(c.x(), c.y(), 56, c.height()));
        const QColor pal[5] = {accent, QColor(0xc7, 0x92, 0xea), QColor(0x9c, 0xcc, 0x65), QColor(0xff, 0xb7, 0x4d),
                               dark ? QColor(0x8a, 0x93, 0xa6) : QColor(0x70, 0x78, 0x8a)};
        quint32 seed = 0x9e3779b9u * static_cast<quint32>(title.size() + 3);
        int y = c.y() + 18;
        int line = 1;
        p.setFont(uiFont(11, false, true));
        while (y < c.bottom() - 10) {
            seed = seed * 1664525u + 1013904223u;
            const int indent = static_cast<int>((seed >> 8) % 4) * 26;
            int x = c.x() + 72 + indent;
            p.setPen(dark ? QColor(0x4a, 0x50, 0x62) : QColor(0x9a, 0xa0, 0xb0));
            p.drawText(QRect(c.x(), y - 8, 46, 16), Qt::AlignRight | Qt::AlignVCenter, QString::number(line++));
            p.setPen(Qt::NoPen);
            const int segs = static_cast<int>((seed >> 12) % 4);
            for (int s = 0; s <= segs && x < c.right() - 40; ++s) {
                seed = seed * 1664525u + 1013904223u;
                const int w = 30 + static_cast<int>((seed >> 10) % 130);
                QColor col = pal[(seed >> 20) % 5];
                col.setAlpha(dark ? 210 : 235);
                p.setBrush(col);
                p.drawRoundedRect(QRect(x, y - 4, std::min(w, c.right() - 30 - x), 8), 3, 3);
                x += w + 10;
            }
            y += 20;
        }
    } else if (kind == 1) {  // terminal
        p.setFont(uiFont(14, false, true));
        static const char* lines[] = {"$ cmake --build build/dev -j32",
                                      "[ 12%] Building CXX object libs/layout/zones.cpp.o",
                                      "[ 31%] Building CXX object libs/input/leader.cpp.o",
                                      "[ 58%] Linking CXX static library libremotewm_frame.a",
                                      "[ 77%] Building CXX object apps/shell/main.cpp.o",
                                      "[100%] Built target remotewm-shell",
                                      "$ ctest --output-on-failure",
                                      "    Start 1: remotewm_base_tests",
                                      "1/9 Test #1: remotewm_base_tests ..........   Passed    0.02 sec",
                                      "    Start 2: remotewm_layout_tests",
                                      "2/9 Test #2: remotewm_layout_tests ........   Passed    0.11 sec",
                                      "$ git status --short",
                                      " M apps/shell/qml/Tile.qml",
                                      "$ _"};
        int y = c.y() + 26;
        for (const char* l : lines) {
            if (y > c.bottom() - 8)
                break;
            const QString s = QString::fromLatin1(l);
            p.setPen(s.startsWith(QLatin1Char('$'))        ? accent
                     : s.contains(QLatin1String("Passed")) ? QColor(0x7b, 0xd8, 0x8f)
                                                           : QColor(0xc8, 0xcd, 0xd8));
            p.drawText(c.x() + 16, y, s);
            y += 22;
        }
    } else {  // dashboard / browser
        p.setPen(Qt::NoPen);
        const bool dark = os == QLatin1String("linux");
        p.setBrush(dark ? QColor(0x26, 0x2a, 0x36) : QColor(0xe4, 0xe7, 0xec));
        p.drawRoundedRect(QRect(c.x() + 16, c.y() + 12, c.width() - 32, 30), 15, 15);
        p.setFont(uiFont(13));
        p.setPen(dark ? QColor(0x9a, 0xa3, 0xb5) : QColor(0x60, 0x68, 0x78));
        p.drawText(QRect(c.x() + 34, c.y() + 12, c.width() - 60, 30), Qt::AlignVCenter,
                   QStringLiteral("https://ci.internal.example/pipelines/") + title.toLower().remove(QLatin1Char(' ')));
        p.setPen(Qt::NoPen);
        const int cols = std::max(2, c.width() / 240);
        const int cw = (c.width() - 32 - (cols - 1) * 14) / cols;
        for (int i = 0; i < cols * 2; ++i) {
            const QRect card(c.x() + 16 + (i % cols) * (cw + 14), c.y() + 60 + (i / cols) * 150, cw, 136);
            p.setBrush(dark ? QColor(0x26, 0x2a, 0x36) : QColor(0xff, 0xff, 0xff));
            p.drawRoundedRect(card, 8, 8);
            QColor a = i % 3 == 0 ? accent : (i % 3 == 1 ? QColor(0x7b, 0xd8, 0x8f) : QColor(0xff, 0xb7, 0x4d));
            p.setBrush(a);
            for (int b = 0; b < 9; ++b) {
                const int bh = 14 + ((i * 37 + b * 53) % 70);
                p.drawRect(card.x() + 14 + b * ((cw - 28) / 9), card.bottom() - 12 - bh, std::max(4, (cw - 28) / 9 - 5),
                           bh);
            }
        }
    }
    p.setClipping(false);
}
}  // namespace

TestPatternFrameSource::TestPatternFrameSource(Config config) : m_cfg(std::move(config)) {
    m_cfg.size = m_cfg.size.boundedTo(QSize(8192, 8192)).expandedTo(QSize(320, 240));
    m_cursor.known = true;
    m_cursor.visible = true;
    m_cursor.x = m_cfg.size.width() / 2;
    m_cursor.y = m_cfg.size.height() / 2;
    renderBase();
    m_frame = m_base.copy();
    renderDynamic(true);
    m_sequence = 1;
}

QRect TestPatternFrameSource::clockRect() const {
    const int W = m_cfg.size.width(), H = m_cfg.size.height();
    if (m_cfg.os == QLatin1String("windows"))
        return QRect(W - 250, H - 44, 240, 44);
    return QRect(W - 270, 0, 262, m_cfg.os == QLatin1String("macos") ? 26 : 30);
}
QRect TestPatternFrameSource::tickerRect() const {
    const QRect w = m_windows.isEmpty() ? QRect(40, 80, 400, 300) : m_windows.last().rect;
    return QRect(w.x() + 16, w.bottom() - 30, w.width() - 32, 14);
}
QRect TestPatternFrameSource::ballRect(quint64 step) const {
    const int W = m_cfg.size.width(), H = m_cfg.size.height();
    const double t = static_cast<double>(step) * 0.045 + m_cfg.variant;
    const int x = static_cast<int>((0.5 + 0.42 * std::sin(t * 1.3)) * (W - 80));
    const int y = static_cast<int>((0.5 + 0.30 * std::cos(t * 0.9)) * (H - 160)) + 50;
    return QRect(x, y, 56, 56);
}

void TestPatternFrameSource::renderBase() {
    const int W = m_cfg.size.width(), H = m_cfg.size.height();
    m_base = QImage(W, H, QImage::Format_RGB32);
    QPainter p(&m_base);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::TextAntialiasing);
    const QString& os = m_cfg.os;
    QLinearGradient g(0, 0, W, H);
    if (os == QLatin1String("windows")) {
        g.setColorAt(0, QColor(0x0b, 0x3a, 0x82));
        g.setColorAt(1, QColor(0x3a, 0x9b, 0xdc));
    } else if (os == QLatin1String("macos")) {
        g.setColorAt(0, QColor(0x3b, 0x1f, 0x5e));
        g.setColorAt(0.6, QColor(0xb2, 0x4a, 0x6b));
        g.setColorAt(1, QColor(0xf0, 0x9a, 0x4a));
    } else {
        g.setColorAt(0, QColor(0x10, 0x23, 0x2e));
        g.setColorAt(1, QColor(0x2a, 0x1b, 0x3d));
    }
    p.fillRect(0, 0, W, H, g);
    // Soft accent shapes so each endpoint is recognisable at thumbnail size.
    p.setPen(Qt::NoPen);
    QColor soft = m_cfg.accent;
    soft.setAlpha(46);
    p.setBrush(soft);
    p.drawEllipse(QPoint(W * (2 + m_cfg.variant % 3) / 6, H * 3 / 5), H / 2, H / 2);
    soft.setAlpha(30);
    p.setBrush(soft);
    p.drawEllipse(QPoint(W * 5 / 6, H / 4), H / 3, H / 3);
    // Host watermark
    p.setFont(uiFont(std::max(40, H / 9), true));
    p.setPen(QColor(255, 255, 255, 40));
    p.drawText(QRect(0, H - H / 4 - 40, W - 60, H / 5), Qt::AlignRight | Qt::AlignVCenter, m_cfg.hostName);

    // Panels
    if (os == QLatin1String("windows")) {
        p.fillRect(0, H - 44, W, 44, QColor(0x1c, 0x24, 0x33, 235));
        for (int i = 0; i < 7; ++i) {
            p.setBrush(i == 0 ? QColor(0x4c, 0xc2, 0xff) : QColor(255, 255, 255, i == 2 ? 200 : 110));
            p.drawRoundedRect(QRect(W / 2 - 7 * 22 + i * 44, H - 34, 24, 24), 5, 5);
        }
    } else if (os == QLatin1String("macos")) {
        p.fillRect(0, 0, W, 26, QColor(0x20, 0x16, 0x2c, 200));
        p.setFont(uiFont(13, true));
        p.setPen(QColor(255, 255, 255, 230));
        p.drawText(QRect(16, 0, 600, 26), Qt::AlignVCenter,
                   QStringLiteral("●  Xcode   File   Edit   View   Product   Window   Help"));
        p.setPen(Qt::NoPen);
        const int dockW = 9 * 58 + 20;
        p.setBrush(QColor(255, 255, 255, 60));
        p.drawRoundedRect(QRect(W / 2 - dockW / 2, H - 70, dockW, 62), 16, 16);
        for (int i = 0; i < 9; ++i) {
            p.setBrush(QColor::fromHsv((i * 41 + 200) % 360, 150, 235));
            p.drawRoundedRect(QRect(W / 2 - dockW / 2 + 14 + i * 58, H - 63, 46, 46), 11, 11);
        }
    } else {
        p.fillRect(0, 0, W, 30, QColor(0x0c, 0x0f, 0x15, 235));
        p.setFont(uiFont(13, true));
        p.setPen(QColor(0xd8, 0xdc, 0xe6));
        p.drawText(QRect(14, 0, 500, 30), Qt::AlignVCenter, QStringLiteral("Activities    ") + m_cfg.hostName);
        p.setPen(Qt::NoPen);
        for (int i = 0; i < 4; ++i) {
            p.setBrush(i == m_cfg.variant % 4 ? m_cfg.accent : QColor(0x4a, 0x50, 0x62));
            p.drawRoundedRect(QRect(W / 2 - 60 + i * 30, 11, 22, 8), 4, 4);
        }
    }

    // Fake application windows (also exported for seamless-window demo).
    const int top = os == QLatin1String("windows") ? 24 : 54;
    const int bottom = os == QLatin1String("linux") ? H - 30 : H - 96;
    const int availH = bottom - top;
    const QString base = m_cfg.hostName;
    m_windows.clear();
    const QRect w1(W * 3 / 100 + (m_cfg.variant % 2) * 20, top, W * 54 / 100, availH * 92 / 100);
    const QRect w2(W * 60 / 100, top + availH * 4 / 100, W * 37 / 100, availH * 46 / 100);
    const QRect w3(W * 52 / 100, top + availH * 54 / 100, W * 44 / 100, availH * 44 / 100);
    const QString t1 = os == QLatin1String("windows") ? QStringLiteral("Visual Studio — RemoteWM.sln")
                       : os == QLatin1String("macos") ? QStringLiteral("Xcode — RemoteWMCompanion")
                                                      : QStringLiteral("workspace.cpp — Code");
    const QString t2 = os == QLatin1String("windows") ? QStringLiteral("Windows PowerShell")
                       : os == QLatin1String("macos") ? QStringLiteral("zsh — build")
                                                      : QStringLiteral("Terminal — ") + base;
    const QString t3 = os == QLatin1String("windows") ? QStringLiteral("Edge — Pipelines")
                       : os == QLatin1String("macos") ? QStringLiteral("Safari — Pipelines")
                                                      : QStringLiteral("Firefox — Pipelines");
    m_windows.push_back({QStringLiteral("editor"), t1, QStringLiteral("Editor"), w1});
    m_windows.push_back({QStringLiteral("terminal"), t2, QStringLiteral("Terminal"), w2});
    m_windows.push_back({QStringLiteral("browser"), t3, QStringLiteral("Browser"), w3});
    drawWindow(p, os, w1, t1, m_cfg.accent, 0);
    drawWindow(p, os, w2, t2, m_cfg.accent, 1);
    drawWindow(p, os, w3, t3, m_cfg.accent, 2);
}

void TestPatternFrameSource::renderDynamic(bool full) {
    m_dirty.clear();
    const QRect prevBall = ballRect(m_step == 0 ? 0 : m_step - 1).adjusted(-2, -2, 2, 2);
    const QRect ball = ballRect(m_step);
    const QRect clock = clockRect();
    const QRect ticker = tickerRect();
    QPainter p(&m_frame);
    if (!full) {
        for (const QRect& r : {prevBall, clock, ticker})
            p.drawImage(r.topLeft(), m_base, r);
    }
    p.setRenderHint(QPainter::Antialiasing);
    // Clock + frame counter
    p.setFont(uiFont(13, true, true));
    p.setPen(m_cfg.os == QLatin1String("linux") ? QColor(0xd8, 0xdc, 0xe6) : QColor(255, 255, 255));
    p.drawText(clock.adjusted(0, 0, -8, 0), Qt::AlignRight | Qt::AlignVCenter,
               QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")) + QStringLiteral("  f#") +
                   QString::number(m_step));
    // Progress ticker inside the last window
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(127, 127, 127, 90));
    p.drawRoundedRect(ticker, 7, 7);
    p.setBrush(m_cfg.accent);
    const int tw = static_cast<int>(static_cast<double>(ticker.width()) * static_cast<double>(m_step % 120) / 120.0);
    p.drawRoundedRect(QRect(ticker.x(), ticker.y(), std::max(14, tw), ticker.height()), 7, 7);
    // Moving element
    p.setBrush(QColor(255, 255, 255, 235));
    p.drawEllipse(ball.adjusted(4, 4, -4, -4));
    p.setBrush(m_cfg.accent);
    p.drawEllipse(ball.adjusted(12, 12, -12, -12));
    p.end();
    if (!full) {
        for (const QRect& r : {prevBall.united(ball.adjusted(-2, -2, 2, 2)), clock, ticker})
            m_dirty.push_back({r.x(), r.y(), r.width(), r.height()});  // may exceed bounds; consumer clamps
    }
}

void TestPatternFrameSource::advance() {
    ++m_step;
    renderDynamic(false);
    ++m_sequence;
    if (m_wake)
        m_wake();
}

void TestPatternFrameSource::setCursorPosition(int x, int y) {
    m_cursor.x = std::clamp(x, 0, m_cfg.size.width() - 1);
    m_cursor.y = std::clamp(y, 0, m_cfg.size.height() - 1);
    if (m_wake)
        m_wake();
}

std::optional<FrameView> TestPatternFrameSource::acquireLatest() {
    if (m_frame.isNull())
        return std::nullopt;
    FrameView v;
    v.data = m_frame.constBits();
    v.size = static_cast<std::size_t>(m_frame.sizeInBytes());
    v.width = static_cast<std::uint32_t>(m_frame.width());
    v.height = static_cast<std::uint32_t>(m_frame.height());
    v.stride = static_cast<std::uint32_t>(m_frame.bytesPerLine());
    v.sequence = m_sequence;
    static QElapsedTimer clock = [] {
        QElapsedTimer t;
        t.start();
        return t;
    }();
    v.timestampUs = clock.nsecsElapsed() / 1000;
    v.dirty = m_dirty;
    return v;
}

}  // namespace remotewm::render
