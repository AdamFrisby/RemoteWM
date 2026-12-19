// Test helper (integration tests only): a real Qt (xcb) window that starts a file drag (QDrag, Qt's own XDND
// source implementation) when the left button is pressed and moved on it.
//   remotewm-dnd-source <title> <report file> <file>...
// When the drag ends it writes "result <copy|move|link|ignore>\n" to <report file> (via a .tmp + rename).
#include <QApplication>
#include <QDrag>
#include <QFile>
#include <QMimeData>
#include <QMouseEvent>
#include <QTimer>
#include <QUrl>
#include <QWidget>

namespace {
QString gReport;
QList<QUrl> gUrls;

class Source : public QWidget {
protected:
    void mousePressEvent(QMouseEvent* e) override {
        if (e->button() == Qt::LeftButton)
            pressed_ = e->position().toPoint();
    }
    void mouseMoveEvent(QMouseEvent* e) override {
        if (!(e->buttons() & Qt::LeftButton) || dragging_)
            return;
        if ((e->position().toPoint() - pressed_).manhattanLength() < 4)
            return;
        dragging_ = true;
        auto* drag = new QDrag(this);
        auto* mime = new QMimeData;
        mime->setUrls(gUrls);
        drag->setMimeData(mime);
        // The test needs to know when QDrag's nested event loop can process XDND motion.
        // A stack timer cannot leak a delayed readiness signal into the next gesture.
        QTimer ready;
        ready.setSingleShot(true);
        connect(&ready, &QTimer::timeout, this, [] {
            QFile marker(gReport + QStringLiteral(".active"));
            marker.open(QIODevice::WriteOnly);
        });
        ready.start(0);
        const Qt::DropAction a = drag->exec(Qt::CopyAction | Qt::MoveAction, Qt::CopyAction);
        ready.stop();
        QFile::remove(gReport + QStringLiteral(".active"));
        const char* name = a == Qt::CopyAction   ? "copy"
                           : a == Qt::MoveAction ? "move"
                           : a == Qt::LinkAction ? "link"
                                                 : "ignore";
        QFile out(gReport + QStringLiteral(".tmp"));
        if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            out.write(QByteArray("result ") + name + "\n");
            out.close();
            QFile::remove(gReport);
            QFile::rename(gReport + QStringLiteral(".tmp"), gReport);
        }
        dragging_ = false;
    }

private:
    QPoint pressed_;
    bool dragging_ = false;
};
}  // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "xcb");
    QApplication app(argc, argv);
    if (argc < 4)
        return 2;
    gReport = QString::fromLocal8Bit(argv[2]);
    for (int i = 3; i < argc; ++i)
        gUrls << QUrl::fromLocalFile(QString::fromLocal8Bit(argv[i]));
    Source w;
    w.setWindowTitle(QString::fromLocal8Bit(argv[1]));
    w.resize(300, 200);
    w.move(400, 300);
    w.show();
    return app.exec();
}
