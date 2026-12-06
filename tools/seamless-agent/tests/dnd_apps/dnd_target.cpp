// Test helper (integration tests only): a real Qt (xcb) window that accepts file drops through Qt's own XDND
// implementation and records what it received.
//   remotewm-dnd-target <title> <report file> [--read N]
// On a drop it appends to <report file>:
//   drop <ms since epoch> action=<copy|move|link|?> formats=<comma separated MIME types>
//   url <url>                         one per URL
//   read <bytes read> <ms after the drop> <sha256 hex of the bytes read> <local path>   (files only; N bytes,
//                                    default: whole file; the path is the rest of the line)
//   done
// The report is written to <report file>.tmp and renamed, so a reader never sees half of it.
#include <QApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMimeData>
#include <QUrl>
#include <QWidget>

namespace {
QString gReport;
qint64 gRead = -1;
QString gLog;

class Target : public QWidget {
public:
    Target() { setAcceptDrops(true); }

protected:
    void dragEnterEvent(QDragEnterEvent* e) override {
        if (e->mimeData()->hasUrls())
            e->acceptProposedAction();
    }
    void dragMoveEvent(QDragMoveEvent* e) override { e->acceptProposedAction(); }
    void dropEvent(QDropEvent* e) override {
        QElapsedTimer timer;
        timer.start();
        const char* action = e->dropAction() == Qt::CopyAction   ? "copy"
                             : e->dropAction() == Qt::MoveAction ? "move"
                             : e->dropAction() == Qt::LinkAction ? "link"
                                                                 : "?";
        gLog += QStringLiteral("drop %1 action=%2 formats=%3\n")
                    .arg(QDateTime::currentMSecsSinceEpoch())
                    .arg(QString::fromLatin1(action))
                    .arg(e->mimeData()->formats().join(QLatin1Char(',')));
        const QList<QUrl> urls = e->mimeData()->urls();
        for (const QUrl& u : urls)
            gLog += QStringLiteral("url %1\n").arg(u.toString(QUrl::FullyEncoded));
        e->acceptProposedAction();
        for (const QUrl& u : urls) {
            if (!u.isLocalFile() || !QFileInfo(u.toLocalFile()).isFile())
                continue;
            QFile f(u.toLocalFile());
            QByteArray data;
            if (f.open(QIODevice::ReadOnly))
                data = gRead >= 0 ? f.read(gRead) : f.readAll();
            gLog += QStringLiteral("read %1 %2 %3 %4\n")
                        .arg(data.size())
                        .arg(timer.elapsed())
                        .arg(QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex()))
                        .arg(u.toLocalFile());
        }
        gLog += QStringLiteral("done\n");
        QFile out(gReport + QStringLiteral(".tmp"));
        if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            out.write(gLog.toUtf8());
            out.close();
            QFile::remove(gReport);
            QFile::rename(gReport + QStringLiteral(".tmp"), gReport);
        }
    }
};
}  // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "xcb");
    QApplication app(argc, argv);
    if (argc < 3)
        return 2;
    gReport = QString::fromLocal8Bit(argv[2]);
    for (int i = 3; i + 1 < argc; ++i)
        if (QString::fromLatin1(argv[i]) == QStringLiteral("--read"))
            gRead = QString::fromLatin1(argv[i + 1]).toLongLong();
    Target w;
    w.setWindowTitle(QString::fromLocal8Bit(argv[1]));
    w.resize(320, 240);
    w.move(50, 50);
    w.show();
    return app.exec();
}
