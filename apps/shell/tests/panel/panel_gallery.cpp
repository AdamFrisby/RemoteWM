// remotewm-panel-gallery: renders the desktop-mode panel (Taskbar + StartMenu) with MockDesktop data to a PNG.
//   remotewm-panel-gallery --scene launcher --out panel-launcher.png [--size 1920x1080] [--crop x,y,w,h]
//                     [--wait 900] [--high-contrast] [--qml path/to/Gallery.qml]
// Offscreen + software renderer by default (same as remotewm-shell --screenshot); QT_SCALE_FACTOR=1.5 checks
// fractional scaling.
#include <QCommandLineParser>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <QQuickItem>
#include <QQuickView>
#include <QTimer>

namespace {
// Deterministic stand-in application icons: a rounded gradient tile with the application's initial.
class MockIconProvider : public QQuickImageProvider {
public:
    MockIconProvider() : QQuickImageProvider(QQuickImageProvider::Image) {}
    QImage requestImage(const QString& id, QSize* size, const QSize& requested) override {
        const int s = requested.width() > 0 ? requested.width() : 64;
        QImage img(s, s, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::transparent);
        QString name = id;
        name.remove(QStringLiteral(".desktop"));
        name = name.section(QLatin1Char('.'), -1).section(QLatin1Char('-'), -1);
        quint32 h = 2166136261U;  // FNV-1a: the same colours in every run (qHash is seeded per process)
        for (const QChar c : id)
            h = (h ^ c.unicode()) * 16777619U;
        const int hue = static_cast<int>(h % 360U);
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing);
        QLinearGradient g(0, 0, s, s);
        g.setColorAt(0, QColor::fromHsl(hue, 150, 150));
        g.setColorAt(1, QColor::fromHsl((hue + 40) % 360, 170, 95));
        QPainterPath path;
        const qreal m = s * 0.06;
        path.addRoundedRect(QRectF(m, m, s - 2 * m, s - 2 * m), s * 0.24, s * 0.24);
        p.fillPath(path, g);
        p.setPen(QPen(QColor(255, 255, 255, 70), qMax(1.0, s / 40.0)));
        p.drawPath(path);
        QFont f(QStringLiteral("DejaVu Sans"));
        f.setBold(true);
        f.setPixelSize(qMax(6, static_cast<int>(s * 0.5)));
        p.setFont(f);
        p.setPen(QColor(255, 255, 255, 235));
        p.drawText(QRectF(0, 0, s, s), Qt::AlignCenter, name.left(1).toUpper());
        if (size)
            *size = img.size();
        return img;
    }
};
}  // namespace

int main(int argc, char** argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    if (qEnvironmentVariableIsEmpty("QT_QUICK_BACKEND"))
        qputenv("QT_QUICK_BACKEND", "software");
    QGuiApplication app(argc, argv);
    QCommandLineParser cli;
    cli.addHelpOption();
    cli.addOptions({{QStringLiteral("scene"), QStringLiteral("Scene name (see Gallery.qml)."), QStringLiteral("name"), QStringLiteral("launcher")},
                    {QStringLiteral("out"), QStringLiteral("PNG to write."), QStringLiteral("file"), QStringLiteral("panel.png")},
                    {QStringLiteral("size"), QStringLiteral("Scene size, WxH."), QStringLiteral("size"), QStringLiteral("1920x1080")},
                    {QStringLiteral("crop"), QStringLiteral("Crop x,y,w,h in scene pixels (negative y counts from the bottom)."), QStringLiteral("rect")},
                    {QStringLiteral("wait"), QStringLiteral("Milliseconds to settle before the grab."), QStringLiteral("ms"), QStringLiteral("900")},
                    {QStringLiteral("high-contrast"), QStringLiteral("High-contrast, reduced-motion theme.")},
                    {QStringLiteral("qml"), QStringLiteral("Gallery QML file."), QStringLiteral("file"), QStringLiteral(PANEL_GALLERY_DIR "/Gallery.qml")}});
    cli.process(app);
    const QStringList wh = cli.value(QStringLiteral("size")).split(QLatin1Char('x'));
    const QSize size = wh.size() == 2 ? QSize(wh[0].toInt(), wh[1].toInt()) : QSize(1920, 1080);

    QQuickView view;
    view.engine()->addImageProvider(QStringLiteral("mockicon"), new MockIconProvider);
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.setColor(Qt::black);
    view.setInitialProperties({{QStringLiteral("scene"), cli.value(QStringLiteral("scene"))},
                               {QStringLiteral("highContrast"), cli.isSet(QStringLiteral("high-contrast"))}});
    view.setSource(QUrl::fromLocalFile(cli.value(QStringLiteral("qml"))));
    if (view.status() != QQuickView::Ready) {
        for (const auto& e : view.errors())
            qCritical("%s", qPrintable(e.toString()));
        return 2;
    }
    view.resize(size);
    view.show();
    view.requestActivate();
    int rc = 0;
    QTimer::singleShot(cli.value(QStringLiteral("wait")).toInt(), &app, [&] {
        QImage img = view.grabWindow();
        if (cli.isSet(QStringLiteral("crop"))) {
            const QStringList c = cli.value(QStringLiteral("crop")).split(QLatin1Char(','));
            if (c.size() == 4) {
                const qreal dpr = img.devicePixelRatio();
                int y = c[1].toInt();
                if (y < 0)
                    y += size.height();
                img = img.copy(QRect(static_cast<int>(c[0].toInt() * dpr), static_cast<int>(y * dpr), static_cast<int>(c[2].toInt() * dpr),
                                     static_cast<int>(c[3].toInt() * dpr)));
            }
        }
        if (!img.save(cli.value(QStringLiteral("out")))) {
            qCritical("cannot write %s", qPrintable(cli.value(QStringLiteral("out"))));
            rc = 3;
        }
        app.exit(rc);
    });
    return app.exec();
}
