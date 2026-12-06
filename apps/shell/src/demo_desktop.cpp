// Desktop-mode half of DemoBackend (ADR 0010): painted application windows with their own surfaces at any size,
// a simulated second client that takes the remote focus of windows, host statistics, application catalogues,
// launch by id, and placement history / desktop state kept in memory. Nothing here touches the network.
#include <QDateTime>
#include <QElapsedTimer>
#include <QPainter>
#include <QPainterPath>
#include <QSysInfo>
#include <QTimer>
#include <cmath>

#include "demo_backend.h"
#include "remotewm/render/frame_source_registry.h"

using remotewm::render::FrameSourceRegistry;

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
const char* kSelf = "demo-self";
const char* kOther = "demo-studio";
const char* kOtherName = "Studio desktop";
const char* kOtherColor = "#FF7AC6";

struct AppDef {
    const char* id;  // desktop entry id
    const char* name;
    const char* generic;
    const char* category;
    const char* kind;  // how DemoAppSource paints it
    const char* wmClass;
    QSize size;
};
const AppDef kApps[] = {
    {"org.kde.kate.desktop", "Kate", "Text Editor", "Development", "editor", "kate", {1040, 660}},
    {"org.kde.konsole.desktop", "Konsole", "Terminal", "System", "terminal", "konsole", {720, 440}},
    {"firefox.desktop", "Firefox", "Web Browser", "Network", "browser", "firefox", {980, 640}},
    {"org.kde.dolphin.desktop", "Dolphin", "File Manager", "System", "files", "dolphin", {760, 480}},
    {"org.kde.plasma-systemmonitor.desktop",
     "System Monitor",
     "Resource Monitor",
     "System",
     "monitor",
     "plasma-systemmonitor",
     {560, 380}},
    {"thunderbird.desktop", "Thunderbird", "Mail Client", "Network", "mail", "thunderbird", {900, 600}},
    {"org.kde.okular.desktop", "Okular", "Document Viewer", "Office", "document", "okular", {700, 820}},
    {"org.gnome.Calculator.desktop", "Calculator", "Calculator", "Utility", "calc", "gnome-calculator", {320, 440}},
};
const AppDef* appById(const QString& id) {
    for (const AppDef& a : kApps)
        if (id == QLatin1String(a.id))
            return &a;
    return nullptr;
}
const AppDef* appByKind(const QString& kind) {
    for (const AppDef& a : kApps)
        if (kind == QLatin1String(a.kind))
            return &a;
    return nullptr;
}

const char* kCode[] = {
    "// Maximised presentation: scale to fit, never above 1:1, centred.",
    "Presentation fitContent(Size remote, const Rect& area, bool centred) {",
    "    Presentation p;",
    "    if (remote.empty() || area.empty())",
    "        return p;",
    "    const double s = std::min({1.0,",
    "        double(area.w) / remote.w,",
    "        double(area.h) / remote.h});",
    "    const int w = int(std::lround(remote.w * s));",
    "    const int h = int(std::lround(remote.h * s));",
    "    p.scale = s;",
    "    p.dest = centred",
    "        ? Rect{area.x + (area.w - w) / 2, area.y + (area.h - h) / 2, w, h}",
    "        : Rect{area.x, area.y, w, h};",
    "    p.letterboxed = w < area.w || h < area.h;",
    "    return p;",
    "}",
    "",
    "// Frame rectangle after dragging the given edges.",
    "Rect resizeFrame(const Rect& start, unsigned edges, int dx, int dy,",
    "                 const SizeHints& hints, const FrameMetrics& m) {",
    "    Size content = m.content(start.size());",
    "    if (edges & EdgeLeft)  content.w -= dx;",
    "    if (edges & EdgeRight) content.w += dx;",
    "    if (edges & EdgeTop)    content.h -= dy;",
    "    if (edges & EdgeBottom) content.h += dy;",
    "    const Size outer = m.outer(applySizeHints(content, hints));",
    "    Rect r{start.x, start.y, outer.w, outer.h};",
    "    if (edges & EdgeLeft) r.x = start.right() - outer.w;",
    "    if (edges & EdgeTop)  r.y = start.bottom() - outer.h;",
    "    return r;",
    "}",
};
const char* kTerm[] = {
    "$ scripts/dev.sh ctest --test-dir build/desktop-wm",
    "Test project build/desktop-wm",
    "    Start 1: remotewm_desktop_tests",
    "1/3 Test #1: remotewm_desktop_tests ................   Passed    0.01 sec",
    "    Start 2: remotewm_layout_tests",
    "2/3 Test #2: remotewm_layout_tests .................   Passed    0.04 sec",
    "    Start 3: remotewm_shell_tests",
    "3/3 Test #3: remotewm_shell_tests ..................   Passed   11.87 sec",
    "",
    "100% tests passed, 0 tests failed out of 3",
    "",
    "$ git status --short",
    " M apps/shell/src/desktop_controller.cpp",
    "?? apps/shell/qml/desktop/WindowFrame.qml",
};

QFont font(const char* family, int px, bool bold = false) {
    QFont f(QString::fromLatin1(family));
    f.setPixelSize(px);
    f.setBold(bold);
    return f;
}

// One synthetic application window, painted the way its kind looks. Only the client area: decorations are the
// shell's. `accent` is the host colour so that provenance is visible in the pixels too; `step` animates.
QImage paintApp(const QString& kind, QSize size, const QString& title, const QColor& accent, const QString& typed,
                int step) {
    QImage img(size.expandedTo(QSize(16, 16)), QImage::Format_RGB32);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    const int W = img.width(), H = img.height();
    const QFont mono = font("DejaVu Sans Mono", 12), sans = font("DejaVu Sans", 12),
                sansB = font("DejaVu Sans", 12, true);
    const auto bar = [&](int x, int y, int w, int h, const QColor& c, int r = 3) {
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawRoundedRect(QRect(x, y, std::max(0, w), h), r, r);
    };
    if (kind == S("editor")) {
        img.fill(QColor("#1B1E26"));
        const int side = W > 700 ? 190 : 0;
        if (side) {
            p.fillRect(0, 0, side, H, QColor("#15181F"));
            p.setFont(sansB);
            p.setPen(QColor("#7C879C"));
            p.drawText(14, 24, S("LIBS / DESKTOP"));
            p.setFont(sans);
            const char* files[] = {"include",         "  geometry.h", "  placement.h",      "  snap.h",
                                   "  switcher.h",    "  taskbar.h",  "  window_model.h",   "src",
                                   "  placement.cpp", "  snap.cpp",   "  window_model.cpp", "tests",
                                   "CMakeLists.txt"};
            int y = 50;
            for (const char* f : files) {
                const bool current = QLatin1String(f) == QLatin1String("  snap.cpp");
                if (current)
                    bar(6, y - 15, side - 12, 21, QColor(accent.red(), accent.green(), accent.blue(), 50));
                p.setPen(current ? QColor("#E8ECF4") : f[0] == ' ' ? QColor("#9AA5BA") : QColor("#C5CCDA"));
                p.drawText(14, y, QString::fromLatin1(f));
                y += 22;
            }
        }
        p.fillRect(side, 0, W - side, 32, QColor("#15181F"));
        p.fillRect(side, 0, 130, 32, QColor("#1B1E26"));
        p.fillRect(side, 0, 130, 2, accent);
        p.setFont(sans);
        p.setPen(QColor("#E8ECF4"));
        p.drawText(side + 14, 21, S("snap.cpp"));
        p.setPen(QColor("#657089"));
        p.drawText(side + 144, 21, S("window_model.cpp"));
        p.setFont(mono);
        int y = 56, n = 141;
        for (const char* line : kCode) {
            if (y > H - 30)
                break;
            p.setPen(QColor("#4A5368"));
            p.drawText(QRect(side, y - 14, 44, 18), Qt::AlignRight | Qt::AlignVCenter, QString::number(n++));
            const QString text = QString::fromLatin1(line);
            const QString trimmed = text.trimmed();
            p.setPen(trimmed.startsWith(S("//"))                                      ? QColor("#6A9955")
                     : trimmed.startsWith(S("if")) || trimmed.startsWith(S("return")) ? QColor("#C586C0")
                     : trimmed.startsWith(S("const")) || trimmed.startsWith(S("Rect")) ||
                             trimmed.startsWith(S("Presentation")) || trimmed.startsWith(S("Size"))
                         ? QColor("#6FB3FF")
                         : QColor("#D4D9E4"));
            p.drawText(side + 58, y, text);
            y += 19;
        }
        if (!typed.isEmpty() && y < H - 30) {
            p.setPen(QColor("#E8ECF4"));
            p.drawText(side + 58, y, typed);
        }
        p.fillRect(0, H - 24, W, 24, accent.darker(170));
        p.setFont(font("DejaVu Sans", 11));
        p.setPen(QColor("#FFFFFF"));
        p.drawText(12, H - 8, S("main   Ln 157, Col 9   UTF-8   C++"));
    } else if (kind == S("terminal")) {
        img.fill(QColor("#0B0D12"));
        p.setFont(mono);
        int y = 24;
        for (const char* line : kTerm) {
            if (y > H - 30)
                break;
            const QString text = QString::fromLatin1(line);
            p.setPen(text.startsWith(S("$"))      ? QColor("#E8ECF4")
                     : text.contains(S("Passed")) ? QColor("#42D9A0")
                     : text.startsWith(S("100%")) ? QColor("#42D9A0")
                                                  : QColor("#9AA5BA"));
            p.drawText(14, y, text);
            y += 19;
        }
        p.setPen(accent);
        p.drawText(14, y, S("$"));
        p.setPen(QColor("#E8ECF4"));
        p.drawText(30, y, typed);
        const int cx = 30 + QFontMetrics(mono).horizontalAdvance(typed);
        if (step % 2 == 0)
            p.fillRect(cx + 1, y - 13, 8, 16, QColor("#E8ECF4"));
    } else if (kind == S("browser")) {
        img.fill(QColor("#F4F5F8"));
        p.fillRect(0, 0, W, 78, QColor("#E3E6EC"));
        bar(8, 8, 190, 30, QColor("#F4F5F8"), 6);
        p.setFont(sans);
        p.setPen(QColor("#2B3140"));
        p.drawText(20, 28, S("RemoteWM"));
        p.setPen(QColor("#6B7385"));
        p.drawText(214, 28, S("ADR 0010"));
        bar(84, 44, W - 168, 26, QColor("#FFFFFF"), 13);
        p.setPen(QColor("#6B7385"));
        p.drawText(100, 62, S("https://docs.example/remotewm/desktop-mode"));
        for (int i = 0; i < 3; ++i)
            bar(14 + i * 22, 50, 14, 14, QColor("#C3C8D3"), 7);
        QLinearGradient g(0, 78, W, 240);
        g.setColorAt(0, accent.darker(140));
        g.setColorAt(1, accent.lighter(115));
        p.fillRect(0, 78, W, std::min(170, H - 78), g);
        p.setFont(font("DejaVu Sans", 26, true));
        p.setPen(QColor("#FFFFFF"));
        p.drawText(40, 150, S("Desktop mode"));
        p.setFont(font("DejaVu Sans", 14));
        p.drawText(40, 182, S("One window manager, windows from every host."));
        const int cols = std::max(1, (W - 40) / 300);
        const int cw = (W - 40 - (cols - 1) * 20) / cols;
        const char* heads[] = {"Local vs shared state", "Multi-client focus", "Placement history", "Snap & tile"};
        for (int i = 0; i < cols && 270 + 150 < H + 120; ++i) {
            const int x = 20 + i * (cw + 20), y = 270;
            bar(x, y, cw, 150, QColor("#FFFFFF"), 8);
            p.setFont(font("DejaVu Sans", 14, true));
            p.setPen(QColor("#1D2230"));
            p.drawText(x + 16, y + 30, QString::fromLatin1(heads[i % 4]));
            for (int k = 0; k < 4; ++k)
                bar(x + 16, y + 48 + k * 22, (cw - 32) * (k == 3 ? 55 : 100 - k * 8) / 100, 10, QColor("#DADDE5"), 5);
        }
        for (int k = 0; 450 + k * 24 < H - 10; ++k)
            bar(20, 450 + k * 24, (W - 40) * (k % 4 == 3 ? 60 : 100 - (k % 3) * 7) / 100, 10, QColor("#DADDE5"), 5);
    } else if (kind == S("files")) {
        img.fill(QColor("#FBFBFD"));
        p.fillRect(0, 0, 170, H, QColor("#EEF0F4"));
        p.setFont(sans);
        const char* places[] = {"Home", "Desktop", "Documents", "Downloads", "Projects", "Network", "Trash"};
        int y = 32;
        for (const char* pl : places) {
            const bool cur = QLatin1String(pl) == QLatin1String("Projects");
            if (cur)
                bar(8, y - 16, 154, 24, QColor(accent.red(), accent.green(), accent.blue(), 70), 5);
            p.setPen(QColor("#2B3140"));
            p.drawText(22, y, QString::fromLatin1(pl));
            y += 28;
        }
        p.fillRect(170, 0, W - 170, 40, QColor("#F4F5F8"));
        p.setPen(QColor("#6B7385"));
        p.drawText(186, 25, S("Home  ›  Projects  ›  RemoteWM"));
        const char* names[] = {"apps",    "cmake", "docker", "docs",    "libs",      "packaging", "schemas",
                               "scripts", "tests", "tools",  "workers", "README.md", "LICENSE",   "CMakeLists.txt"};
        int i = 0;
        for (const char* nme : names) {
            const int col = i % std::max(1, (W - 190) / 110), row = i / std::max(1, (W - 190) / 110);
            const int x = 190 + col * 110, yy = 60 + row * 104;
            ++i;
            if (yy + 90 > H)
                continue;
            const bool folder =
                !QString::fromLatin1(nme).contains(QLatin1Char('.')) && QLatin1String(nme) != QLatin1String("LICENSE");
            if (folder) {
                bar(x + 22, yy + 4, 26, 10, accent.darker(115), 3);
                bar(x + 22, yy + 9, 56, 42, accent, 5);
            } else {
                bar(x + 30, yy + 2, 40, 50, QColor("#FFFFFF"), 3);
                p.setPen(QColor("#C3C8D3"));
                p.setBrush(Qt::NoBrush);
                p.drawRoundedRect(x + 30, yy + 2, 40, 50, 3, 3);
                for (int k = 0; k < 4; ++k)
                    bar(x + 36, yy + 12 + k * 9, 28 - (k == 3 ? 10 : 0), 3, QColor("#C3C8D3"), 1);
            }
            p.setPen(QColor("#2B3140"));
            p.setFont(font("DejaVu Sans", 11));
            p.drawText(QRect(x, yy + 58, 100, 18), Qt::AlignHCenter, QString::fromLatin1(nme));
        }
    } else if (kind == S("monitor")) {
        img.fill(QColor("#12151C"));
        const char* names[] = {"CPU", "Memory", "Network"};
        const QColor cols[] = {accent, QColor("#42D9A0"), QColor("#F5B83D")};
        const int rows = 3, rh = (H - 16) / rows;
        for (int r = 0; r < rows; ++r) {
            const QRect box(12, 10 + r * rh, W - 24, rh - 10);
            bar(box.x(), box.y(), box.width(), box.height(), QColor("#1A1F2A"), 8);
            p.setFont(sansB);
            p.setPen(QColor("#9AA5BA"));
            p.drawText(box.x() + 12, box.y() + 22, QString::fromLatin1(names[r]));
            QPainterPath path;
            const int n = 48;
            double last = 0;
            for (int i = 0; i < n; ++i) {
                const double t = (i + step) * 0.37 + r * 1.9;
                const double v = 0.45 + 0.25 * std::sin(t) + 0.15 * std::sin(t * 2.3 + r) + 0.08 * std::sin(t * 5.1);
                const double x = box.x() + 12 + (box.width() - 24) * i / double(n - 1);
                const double y = box.bottom() - 10 - (box.height() - 44) * std::clamp(v, 0.03, 0.97);
                if (i == 0)
                    path.moveTo(x, y);
                else
                    path.lineTo(x, y);
                last = v;
            }
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(cols[r], 2));
            p.drawPath(path);
            p.setFont(font("DejaVu Sans Mono", 13, true));
            p.setPen(cols[r]);
            p.drawText(QRect(box.right() - 90, box.y() + 6, 78, 22), Qt::AlignRight | Qt::AlignVCenter,
                       QString::number(static_cast<int>(last * 100)) + S(" %"));
        }
    } else if (kind == S("mail")) {
        img.fill(QColor("#FFFFFF"));
        const int list = std::min(320, W / 2);
        p.fillRect(0, 0, list, H, QColor("#F4F5F8"));
        const char* from[] = {"Build bot", "Ada", "Release list", "Grace", "Security", "Linus", "Calendar"};
        const char* subj[] = {"desktop-wm: 55 tests passed",
                              "Re: snap thirds on the ultrawide",
                              "0.2.0 release notes",
                              "Placement history schema",
                              "Review: launch by id",
                              "Agent protocol v3",
                              "Standup moved"};
        for (int i = 0; i < 7 && 10 + i * 62 + 56 < H; ++i) {
            const int y = 10 + i * 62;
            if (i == 1)
                bar(6, y, list - 12, 56, QColor(accent.red(), accent.green(), accent.blue(), 60), 6);
            p.setFont(sansB);
            p.setPen(QColor("#1D2230"));
            p.drawText(18, y + 22, QString::fromLatin1(from[i]));
            p.setFont(sans);
            p.setPen(QColor("#6B7385"));
            p.drawText(QRect(18, y + 30, list - 30, 18), Qt::AlignLeft,
                       QFontMetrics(sans).elidedText(QString::fromLatin1(subj[i]), Qt::ElideRight, list - 30));
        }
        p.setFont(font("DejaVu Sans", 18, true));
        p.setPen(QColor("#1D2230"));
        p.drawText(list + 24, 40, S("Re: snap thirds on the ultrawide"));
        p.setFont(sans);
        p.setPen(QColor("#6B7385"));
        p.drawText(list + 24, 64, S("Ada  ·  to desktop-wm  ·  10:42"));
        for (int k = 0; 96 + k * 22 < H - 16; ++k)
            bar(list + 24, 96 + k * 22, (W - list - 48) * (k % 5 == 4 ? 45 : 100 - (k % 3) * 6) / 100, 9,
                QColor("#E3E6EC"), 4);
    } else if (kind == S("calc")) {
        img.fill(QColor("#1A1F2A"));
        bar(12, 12, W - 24, 70, QColor("#0D1016"), 8);
        p.setFont(font("DejaVu Sans Mono", 30));
        p.setPen(QColor("#E8ECF4"));
        p.drawText(QRect(20, 12, W - 40, 70), Qt::AlignRight | Qt::AlignVCenter,
                   typed.isEmpty() ? S("3440 / 3") : typed);
        const char* keys[] = {"7", "8", "9", "÷", "4", "5", "6", "×", "1", "2", "3", "−", "0", ".", "=", "+"};
        const int kw = (W - 24 - 3 * 8) / 4, kh = std::max(20, (H - 106 - 3 * 8) / 4);
        for (int i = 0; i < 16; ++i) {
            const int x = 12 + (i % 4) * (kw + 8), y = 94 + (i / 4) * (kh + 8);
            bar(x, y, kw, kh, i % 4 == 3 ? accent.darker(130) : QColor("#232B3D"), 8);
            p.setFont(font("DejaVu Sans", 18));
            p.setPen(QColor("#E8ECF4"));
            p.drawText(QRect(x, y, kw, kh), Qt::AlignCenter, QString::fromUtf8(keys[i]));
        }
    } else {  // document / anything else
        img.fill(QColor("#3A3F4B"));
        const int pw = std::min(W - 60, 620), px = (W - pw) / 2;
        p.fillRect(px, 24, pw, H - 24, QColor("#FFFFFF"));
        p.setFont(font("DejaVu Serif", 20, true));
        p.setPen(QColor("#1D2230"));
        p.drawText(px + 44, 84, title.section(S(" — "), 0, 0));
        bar(px + 44, 98, 120, 4, accent, 2);
        for (int k = 0; 130 + k * 20 < H - 10; ++k)
            bar(px + 44, 130 + k * 20, (pw - 88) * (k % 7 == 6 ? 40 : 100 - (k % 4) * 3) / 100, 8, QColor("#D5D9E2"),
                4);
    }
    return img;
}
}  // namespace

class DemoAppSource final : public remotewm::render::IFrameSource {
public:
    void setImage(QImage img) {
        m_img = std::move(img);
        ++m_seq;
        if (m_wake)
            m_wake();
    }
    std::optional<remotewm::render::FrameView> acquireLatest() override {
        if (m_img.isNull())
            return std::nullopt;
        remotewm::render::FrameView v;
        v.data = m_img.constBits();
        v.size = static_cast<std::size_t>(m_img.sizeInBytes());
        v.width = static_cast<std::uint32_t>(m_img.width());
        v.height = static_cast<std::uint32_t>(m_img.height());
        v.stride = static_cast<std::uint32_t>(m_img.bytesPerLine());
        v.sequence = m_seq;
        static QElapsedTimer clock = [] {
            QElapsedTimer t;
            t.start();
            return t;
        }();
        v.timestampUs = clock.nsecsElapsed() / 1000;
        return v;
    }
    void release() override {}
    void setWakeCallback(std::function<void()> cb) override { m_wake = std::move(cb); }

private:
    QImage m_img;
    quint64 m_seq = 0;
    std::function<void()> m_wake;
};

// ---------------- windows ----------------

DemoBackend::DeskWin* DemoBackend::deskWin(const QString& id) {
    for (DeskWin& w : m_desk)
        if (w.id == id)
            return &w;
    return nullptr;
}

void DemoBackend::renderDeskWin(DeskWin& w) {
    const Endpoint* e = ep(w.endpointId);
    if (!w.source) {
        w.source = std::make_shared<DemoAppSource>();
        FrameSourceRegistry::instance()->add(S("surface:demo-win-") + w.id, w.source);
    }
    w.source->setImage(paintApp(w.kind, w.size, w.title, QColor(e ? e->colour : S("#7C89A6")), w.typed, m_seconds));
}

QString DemoBackend::addDeskWin(const QString& alias, const QString& kind, const QString& title, QSize size,
                                const QString& fixedId) {
    const Endpoint* e = ep(alias);
    const AppDef* app = appByKind(kind);
    if (!e || !app)
        return {};
    DeskWin w;
    w.id = fixedId.isEmpty() ? S("dw-%1-%2").arg(e->alias).arg(++m_deskCounter) : fixedId;
    w.endpointId = e->id;
    w.kind = kind;
    w.title = title;
    w.wmClass = QString::fromLatin1(app->wmClass);
    w.desktopFile = QString::fromLatin1(app->id);
    w.number = ++m_deskNumber;
    w.size = size.isValid() ? size : app->size;
    if (kind == S("terminal")) {  // whole character cells, like a real terminal
        w.minSize = {200, 96};
        w.incSize = {8, 19};
    } else if (kind == S("calc"))
        w.minSize = {260, 360};
    else
        w.minSize = {320, 200};
    m_desk.push_back(std::move(w));
    renderDeskWin(m_desk.back());
    return m_desk.back().id;
}

void DemoBackend::removeDeskWin(const QString& id) {
    FrameSourceRegistry::instance()->remove(S("surface:demo-win-") + id);
    std::erase_if(m_desk, [&](const DeskWin& w) { return w.id == id || w.parent == id; });
    m_tiers.remove(id);
}

void DemoBackend::setDesktopDemo(bool on) {
    if (on == m_desktopDemo)
        return;
    m_desktopDemo = on;
    if (on && m_desk.empty()) {
        addDeskWin(S("forge"), S("editor"), S("snap.cpp — libs/desktop — Kate"), {1040, 660}, S("dw-forge-editor"));
        addDeskWin(S("forge"), S("terminal"), S("adam@forge: ~/Projects/RemoteWM"), {720, 440}, S("dw-forge-term"));
        addDeskWin(S("macmini"), S("browser"), S("Desktop mode — ADR 0010 — Firefox"), {980, 640}, S("dw-mac-browser"));
        addDeskWin(S("winbox"), S("files"), S("RemoteWM — Dolphin"), {760, 480}, S("dw-win-files"));
        addDeskWin(S("forge"), S("monitor"), S("System Monitor"), {560, 380}, S("dw-forge-monitor"));
        addDeskWin(S("macmini"), S("mail"), S("Inbox — Thunderbird"), {900, 600}, S("dw-mac-mail"));
        // The second client is working in the browser on the Mac.
        if (DeskWin* w = deskWin(S("dw-mac-browser")))
            w->focusClient = S(kOther);
    }
    publishWindows();
    emit hostStatsChanged();
    for (const Endpoint& e : m_eps) {
        emit presenceChanged(e.id);
        emit appsChanged(e.id);
    }
}

void DemoBackend::publishDeskWindows() {
    QVariantList rows;
    int z = 0;
    for (const DeskWin& w : m_desk) {
        const Endpoint* e = ep(w.endpointId);
        const bool other = w.focusClient == S(kOther);
        rows.push_back(
            QVariantMap{{S("id"), w.id},
                        {S("endpointId"), w.endpointId},
                        {S("endpointName"), e ? e->name : QString()},
                        {S("hostColor"), e ? e->colour : QString()},
                        {S("sessionId"), e ? sessionId(*e) : QString()},
                        {S("windowId"), w.number},
                        {S("title"), w.title},
                        {S("app"), appByKind(w.kind) ? QString::fromLatin1(appByKind(w.kind)->name) : w.kind},
                        {S("state"), S("normal")},
                        {S("pixelSource"), S("surface")},
                        {S("surfaceId"), S("surface:demo-win-") + w.id},
                        {S("sx"), 0},
                        {S("sy"), 0},
                        {S("sw"), w.size.width()},
                        {S("sh"), w.size.height()},
                        {S("rx"), 0},
                        {S("ry"), 0},
                        {S("rw"), w.size.width()},
                        {S("rh"), w.size.height()},
                        {S("popup"), false},
                        {S("parentId"), w.parent},
                        {S("z"), z++},
                        {S("wmClass"), w.wmClass},
                        {S("instance"), w.wmClass},
                        {S("role"), w.role},
                        {S("transientFor"), 0},
                        {S("modal"), w.modal},
                        {S("urgent"), w.urgent},
                        {S("maximised"), w.maximised},
                        {S("fullscreen"), false},
                        {S("minW"), w.minSize.width()},
                        {S("minH"), w.minSize.height()},
                        {S("maxW"), 0},
                        {S("maxH"), 0},
                        {S("incW"), w.incSize.width()},
                        {S("incH"), w.incSize.height()},
                        {S("iconSerial"), 0},
                        {S("desktopFile"), w.desktopFile},
                        {S("focusClientId"), w.focusClient == S(kSelf) ? S(kSelf)
                                             : other                   ? S(kOther)
                                                                       : QString()},
                        {S("focusClientName"), other                     ? S(kOtherName)
                                               : w.focusClient.isEmpty() ? QString()
                                                                         : S("This client")},
                        {S("focusClientColor"), other                     ? S(kOtherColor)
                                                : w.focusClient.isEmpty() ? QString()
                                                                          : S("#F5B83D")},
                        {S("focusedByOther"), other}});
    }
    syncRemoteWindows(rows);
}

void DemoBackend::applySize(const QString& id, const QString& action, QSize size) {
    DeskWin* w = deskWin(id);
    const Endpoint* e = w ? ep(w->endpointId) : nullptr;
    if (!w || !e)
        return;
    if (action == S("maximise")) {
        if (!w->maximised)
            w->restoreSize = w->size;
        // min(requesting client's work area, remote desktop), as the agent does when no EWMH WM is present.
        w->size = (size.isValid() ? size : e->size).boundedTo(e->size).expandedTo(w->minSize);
        w->maximised = true;
    } else if (action == S("restore")) {
        if (w->maximised && w->restoreSize.isValid())
            w->size = w->restoreSize;
        w->maximised = false;
    } else if (action == S("resize")) {
        if (!size.isValid())
            return;
        QSize s = size.expandedTo(w->minSize).boundedTo(QSize(4096, 4096));
        if (w->incSize.width() > 1)
            s.setWidth(w->minSize.width() + (s.width() - w->minSize.width()) / w->incSize.width() * w->incSize.width());
        if (w->incSize.height() > 1)
            s.setHeight(w->minSize.height() +
                        (s.height() - w->minSize.height()) / w->incSize.height() * w->incSize.height());
        w->size = s;
        w->maximised = false;
    } else
        return;
    renderDeskWin(*w);
    publishDeskWindows();
}

void DemoBackend::windowSizeCommand(const QString& windowId, const QString& action, const QSize& size) {
    if (!m_desktopDemo || !deskWin(windowId))
        return;
    m_sizeLog << S("%1:%2:%3x%4").arg(windowId, action).arg(size.width()).arg(size.height());
    if (m_responseDelayMs <= 0) {
        applySize(windowId, action, size);
        return;
    }
    // The endpoint needs a moment; every client (this one included) follows when it reports the new size.
    QTimer::singleShot(m_responseDelayMs, this, [this, windowId, action, size] { applySize(windowId, action, size); });
}

void DemoBackend::reportWindowVisibility(const QString& windowId, const QString& tier) {
    m_tiers.insert(windowId, tier);
}

// ---------------- second client ----------------

void DemoBackend::simulateOtherClientFocus(const QString& windowId) {
    DeskWin* target = deskWin(windowId);
    for (DeskWin& w : m_desk)
        if (w.focusClient == S(kOther) && (!target || w.endpointId == target->endpointId || windowId.isEmpty()))
            w.focusClient.clear();
    if (target && m_otherAttached)
        target->focusClient = S(kOther);
    if (m_desktopDemo)
        publishDeskWindows();
}

void DemoBackend::simulateOtherClientMaximise(const QString& windowId) {
    DeskWin* w = deskWin(windowId);
    const Endpoint* e = w ? ep(w->endpointId) : nullptr;
    if (!w || !e || !m_otherAttached)
        return;
    for (DeskWin& o : m_desk)
        if (o.endpointId == w->endpointId && o.focusClient == S(kOther))
            o.focusClient.clear();
    w->focusClient = S(kOther);
    applySize(windowId, S("maximise"), e->size - QSize(0, 30));  // its screen is the remote desktop's size
}

void DemoBackend::seedDesktopDemo() {
    const QString topology = S("1920x1080+0+0");
    struct Seed {
        const char* alias;
        const char* app;
        QRect rect;  // frame position, content size
        int desktop;
    };
    const Seed seeds[] = {{"forge", "org.kde.kate", {36, 28, 1040, 660}, 0},
                          {"forge", "org.kde.konsole", {640, 548, 720, 440}, 0},
                          {"macmini", "firefox", {880, 70, 900, 600}, 0},  // another size than the shared one
                          {"winbox", "org.kde.dolphin", {1120, 500, 760, 480}, 0},
                          {"forge", "org.kde.plasma-systemmonitor", {60, 610, 560, 380}, 0},
                          {"macmini", "thunderbird", {420, 150, 900, 600}, 2}};
    int n = 0;
    for (const Seed& s : seeds) {
        const QString id = S("demo-placement-%1").arg(++n);
        m_placements.insert(id, {{S("id"), id},
                                 {S("endpointId"), endpointId(S(s.alias))},
                                 {S("appKey"), S(s.app)},
                                 {S("titleKey"), QString()},
                                 {S("ordinal"), 0},
                                 {S("topology"), topology},
                                 {S("displayId"), 0},
                                 {S("x"), s.rect.x()},
                                 {S("y"), s.rect.y()},
                                 {S("w"), s.rect.width()},
                                 {S("h"), s.rect.height()},
                                 {S("desktop"), s.desktop},
                                 {S("snap"), QString()},
                                 {S("minimised"), false},
                                 {S("maximised"), false},
                                 {S("lastUsedMs"), 0}});
    }
    m_seedState = {
        {S("version"), 1},
        {S("desktops"), QVariantList{QVariantMap{{S("name"), S("Main")}}, QVariantMap{{S("name"), S("Build")}},
                                     QVariantMap{{S("name"), S("Comms")}}}},
        {S("current"), 0},
        {S("pinned"), QVariantList{QVariantMap{{S("endpointId"), endpointId(S("forge"))},
                                               {S("appId"), S("org.kde.konsole.desktop")},
                                               {S("name"), S("Konsole")}},
                                   QVariantMap{{S("endpointId"), endpointId(S("forge"))},
                                               {S("appId"), S("firefox.desktop")},
                                               {S("name"), S("Firefox")}},
                                   QVariantMap{{S("endpointId"), endpointId(S("winbox"))},
                                               {S("appId"), S("org.gnome.Calculator.desktop")},
                                               {S("name"), S("Calculator")}}}}};
}

void DemoBackend::setOtherClientAttached(bool attached) {
    if (attached == m_otherAttached)
        return;
    m_otherAttached = attached;
    if (!attached)
        for (DeskWin& w : m_desk)
            if (w.focusClient == S(kOther))
                w.focusClient.clear();
    if (m_desktopDemo)
        publishDeskWindows();
    for (const Endpoint& e : m_eps)
        emit presenceChanged(e.id);
}

void DemoBackend::tickDesktop() {
    // Live content: the monitor's graphs move, the terminal cursor blinks.
    for (DeskWin& w : m_desk)
        if (m_tiers.value(w.id) != S("hidden") && (w.kind == S("monitor") || w.kind == S("terminal")))
            renderDeskWin(w);
    if (m_seconds % 2 == 0)
        emit hostStatsChanged();
    if (!m_autonomous || !m_otherAttached)
        return;
    // Every so often the other client moves on to another window of the hosts it is attached to.
    if (m_seconds % 9 == 5) {
        QStringList candidates;
        for (const DeskWin& w : m_desk)
            if ((w.endpointId == endpointId(S("macmini")) || w.endpointId == endpointId(S("forge"))) &&
                w.focusClient != S(kOther) && w.focusClient != S(kSelf))
                candidates << w.id;
        if (!candidates.isEmpty())
            simulateOtherClientFocus(candidates[(m_seconds / 9) % candidates.size()]);
    }
}

// ---------------- identity, presence, stats ----------------

QVariantMap DemoBackend::clientIdentity() const {
    return {{S("id"), S(kSelf)}, {S("name"), S("This laptop")}, {S("color"), S("#F5B83D")}};
}

QVariantList DemoBackend::presence(const QString& endpointId_) const {
    const Endpoint* e = ep(endpointId_);
    if (!e || e->state != S("Live"))
        return {};
    QVariantList out{QVariantMap{{S("id"), S(kSelf)},
                                 {S("name"), S("This laptop")},
                                 {S("color"), S("#F5B83D")},
                                 {S("input"), true},
                                 {S("self"), true}}};
    if (m_otherAttached && (e->alias == S("forge") || e->alias == S("macmini")))
        out.push_back(QVariantMap{{S("id"), S(kOther)},
                                  {S("name"), S(kOtherName)},
                                  {S("color"), S(kOtherColor)},
                                  {S("input"), true},
                                  {S("self"), false}});
    return out;
}

QVariantList DemoBackend::hostStats() const {
    QVariantList out;
    int i = 0;
    for (const Endpoint& e : m_eps) {
        ++i;
        const bool live = e.state == S("Live");
        if (e.trustZone == S("production") && !live)
            continue;
        const double phase = m_seconds * 0.21 + i * 1.7;
        const int cpus = e.alias == S("forge") ? 16 : e.alias == S("tensor") ? 64 : 8;
        const double cpu = live ? 9.0 + i * 4.0 + 7.0 * std::sin(phase) + 3.0 * std::sin(phase * 2.7) : 0.0;
        const qint64 gib = 1024ll * 1024 * 1024;
        const qint64 total = (e.alias == S("forge") ? 64 : e.alias == S("tensor") ? 256 : 16) * gib;
        const qint64 used =
            live ? static_cast<qint64>(double(total) * (0.32 + 0.05 * i + 0.03 * std::sin(phase * 0.4))) : 0;
        int windows = 0;
        for (const DeskWin& w : m_desk)
            windows += w.endpointId == e.id ? 1 : 0;
        out.push_back(QVariantMap{{S("endpointId"), e.id},
                                  {S("endpointName"), e.name},
                                  {S("hostColor"), e.colour},
                                  {S("hostname"), e.alias},
                                  {S("load1"), live ? cpu * cpus / 100.0 : 0.0},
                                  {S("load5"), live ? (cpu - 2.0) * cpus / 100.0 : 0.0},
                                  {S("load15"), live ? (cpu - 3.5) * cpus / 100.0 : 0.0},
                                  {S("cpus"), cpus},
                                  {S("cpuPct"), cpu},
                                  {S("memTotal"), total},
                                  {S("memAvailable"), total - used},
                                  {S("swapTotal"), 8 * gib},
                                  {S("swapFree"), live ? 8 * gib - gib / 4 * i : 8 * gib},
                                  {S("uptimeS"), live ? 86400 * (3 + i) + m_seconds : 0},
                                  {S("windows"), windows},
                                  {S("online"), live},
                                  {S("canLaunch"), live}});
    }
    return out;
}

// ---------------- applications ----------------

QVariantList DemoBackend::apps(const QString& endpointId_) const {
    const Endpoint* e = ep(endpointId_);
    if (!e || e->state != S("Live"))
        return {};
    QVariantList out;
    for (const AppDef& a : kApps)
        out.push_back(QVariantMap{{S("id"), QString::fromLatin1(a.id)},
                                  {S("name"), QString::fromLatin1(a.name)},
                                  {S("generic"), QString::fromLatin1(a.generic)},
                                  {S("comment"), S("%1 on %2").arg(QString::fromLatin1(a.generic), e->name)},
                                  {S("categories"), QStringList{QString::fromLatin1(a.category)}},
                                  {S("iconUrl"), QString()}});
    return out;
}

void DemoBackend::requestApps(const QString& endpointId_) {
    if (const Endpoint* e = ep(endpointId_))
        QTimer::singleShot(0, this, [this, id = e->id] { emit appsChanged(id); });
}

void DemoBackend::launchApp(const QString& endpointId_, const QString& appId) {
    const Endpoint* e = ep(endpointId_);
    const AppDef* app = appById(appId);
    if (!e || e->state != S("Live")) {
        emit notification(S("warn"), S("Launch"), S("The endpoint is not connected"));
        return;
    }
    if (!app) {  // launch is by catalogue id only, never a command line
        emit notification(S("warn"), S("Launch refused"), S("Unknown application id: ") + appId.left(80));
        return;
    }
    const QString alias = e->alias, kind = QString::fromLatin1(app->kind), name = QString::fromLatin1(app->name);
    const auto open = [this, alias, kind, name] {
        if (!m_desktopDemo)
            return;
        addDeskWin(alias, kind, name, {});
        publishDeskWindows();
    };
    if (m_responseDelayMs <= 0)
        open();
    else
        QTimer::singleShot(m_responseDelayMs * 3, this, open);
}

// ---------------- placement history and desktop state (memory only) ----------------

QVariantList DemoBackend::windowPlacements(const QString& topology) const {
    QVariantList out;
    for (const QVariantMap& p : m_placements)
        if (topology.isEmpty() || p.value(S("topology")).toString() == topology)
            out.push_back(p);
    return out;
}

void DemoBackend::saveWindowPlacement(const QVariantMap& placement) {
    QVariantMap p = placement;
    QString id = p.value(S("id")).toString();
    if (id.isEmpty()) {
        id = S("pl-%1").arg(++m_requestCounter);
        p.insert(S("id"), id);
    }
    if (m_placements.size() >= 4096 && !m_placements.contains(id))
        return;
    m_placements.insert(id, p);
    emit windowPlacementsChanged();
}

void DemoBackend::deleteWindowPlacement(const QString& id) {
    if (m_placements.remove(id))
        emit windowPlacementsChanged();
}

QVariantMap DemoBackend::desktopState(const QString& topology) const {
    // Until the user changes something, every arrangement starts from the seeded demo state (if any).
    return m_desktopStates.contains(topology) ? m_desktopStates.value(topology) : m_seedState;
}

void DemoBackend::saveDesktopState(const QString& topology, const QVariantMap& state) {
    m_desktopStates.insert(topology, state);
}
