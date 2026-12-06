// Test helper: owns or reads the X11 CLIPBOARD selection of the test display (Qt xcb platform).
//   remotewm_x11_clip set-text <utf8>             own CLIPBOARD with text; prints READY; runs until killed
//   remotewm_x11_clip set-image <w> <h> <rrggbb>  own CLIPBOARD with a solid image, pixel (0,0) = inverse colour
//   remotewm_x11_clip set-html <html> <plain>     own CLIPBOARD with text/html + text/plain
//   remotewm_x11_clip get <timeout-ms>            print what the current CLIPBOARD owner offers
// Output of `get` (one item per line): "formats:<a>,<b>", "text:<hex utf8>", "html:<hex utf8>",
// "image:<w>x<h>:<rrggbb at 1,1>:<rrggbb at 0,0>", or "empty".
#include <QClipboard>
#include <QColor>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QImage>
#include <QMimeData>
#include <QThread>
#include <QTimer>
#include <cstdio>

static void say(const QString& s) {
    std::fputs(s.toUtf8().constData(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

int main(int argc, char** argv) {
    QGuiApplication app(argc, argv);
    const QStringList a = app.arguments();
    if (a.size() < 2)
        return 2;
    QClipboard* cb = QGuiApplication::clipboard();
    const QString mode = a[1];
    if (mode == "get") {
        const int timeout = a.size() > 2 ? a[2].toInt() : 5000;
        QElapsedTimer t;
        t.start();
        for (;;) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            const QMimeData* md = cb->mimeData(QClipboard::Clipboard);
            const QStringList formats = md ? md->formats() : QStringList();
            if (!formats.isEmpty()) {
                say("formats:" + formats.join(','));
                if (md->hasImage()) {
                    const QImage img = qvariant_cast<QImage>(md->imageData()).convertToFormat(QImage::Format_ARGB32);
                    if (!img.isNull() && img.width() > 1 && img.height() > 1)
                        say(QString("image:%1x%2:%3:%4")
                                .arg(img.width())
                                .arg(img.height())
                                .arg(QColor(img.pixel(1, 1)).name().mid(1))
                                .arg(QColor(img.pixel(0, 0)).name().mid(1)));
                }
                if (md->hasHtml())
                    say("html:" + QString::fromLatin1(md->html().toUtf8().toHex()));
                if (md->hasText())
                    say("text:" + QString::fromLatin1(md->text().toUtf8().toHex()));
                return 0;
            }
            if (t.elapsed() > timeout) {
                say("empty");
                return 0;
            }
            QThread::msleep(100);
        }
    }
    auto* md = new QMimeData;
    if (mode == "set-text" && a.size() >= 3) {
        md->setText(a[2]);
    } else if (mode == "set-html" && a.size() >= 4) {
        md->setHtml(a[2]);
        md->setText(a[3]);
    } else if (mode == "set-image" && a.size() >= 5) {
        QImage img(a[2].toInt(), a[3].toInt(), QImage::Format_RGB32);
        const QColor c("#" + a[4]);
        img.fill(c);
        img.setPixelColor(0, 0, QColor(255 - c.red(), 255 - c.green(), 255 - c.blue()));
        md->setImageData(img);
    } else {
        return 2;
    }
    cb->setMimeData(md, QClipboard::Clipboard);
    QTimer::singleShot(300, [] { say("READY"); });
    QTimer::singleShot(120000, &app, &QCoreApplication::quit);  // never outlive a forgotten test
    return app.exec();
}
