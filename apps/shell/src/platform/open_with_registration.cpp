#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>

#include "open_with.h"

#ifdef _WIN32
#include "open_with_win.h"
#endif

namespace {
using namespace Qt::StringLiterals;
#ifdef Q_OS_LINUX
QString applications() {
    return QStandardPaths::writableLocation(QStandardPaths::ApplicationsLocation);
}
QString desktopFile() {
    return QDir(applications()).filePath(u"io.remotewm.OpenWith.desktop"_s);
}
QByteArray desktopEntry() {
    const auto exe = QCoreApplication::applicationFilePath();
    if (exe.isEmpty() || exe.contains(QRegularExpression(u"[^\\p{L}\\p{N} /._+@-]"_s)))
        return {};
    return (u"[Desktop Entry]\nType=Application\nName=RemoteWM\nNoDisplay=true\nTerminal=false\nExec=\""_s + exe +
            u"\" --open %u\nMimeType=text/plain;text/markdown;text/csv;application/pdf;image/png;image/jpeg;"
            u"application/vnd.openxmlformats-officedocument.wordprocessingml.document;"
            u"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet;"
            u"application/vnd.openxmlformats-officedocument.presentationml.presentation;"
            u"x-scheme-handler/http;x-scheme-handler/https;\n"_s)
        .toUtf8();
}
#elif defined(_WIN32)
std::wstring executable() {
    return QDir::toNativeSeparators(QCoreApplication::applicationFilePath()).toStdWString();
}
#endif
}  // namespace

bool OpenWith::registered() const {
#ifdef Q_OS_LINUX
    QFile file(desktopFile());
    const auto data = desktopEntry();
    return !data.isEmpty() && QFileInfo(file).isFile() && !QFileInfo(file).isSymLink() &&
           file.open(QIODevice::ReadOnly) && file.read(data.size() + 1) == data;
#elif defined(_WIN32)
    return remotewm::associations::enabled(executable());
#else
    return false;
#endif
}

bool OpenWith::setRegistered(bool enable) {
    if (enable == registered())
        return true;
#ifdef Q_OS_LINUX
    if (applications().isEmpty())
        return false;
    QFile file(desktopFile());
    if (enable) {
        const auto data = desktopEntry();
        if (data.isEmpty() || !QDir().mkpath(applications()) || !file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            return false;
        if (file.write(data) != data.size() || !file.flush()) {
            file.remove();
            return false;
        }
        file.close();
    } else if (!file.remove())
        return false;
    const auto update = QStandardPaths::findExecutable(u"update-desktop-database"_s);
    if (!update.isEmpty())
        QProcess::startDetached(update, {applications()});
#elif defined(_WIN32)
    if (!(enable ? remotewm::associations::install(executable()) : remotewm::associations::remove(executable())))
        return false;
#else
    return false;
#endif
    emit registrationChanged();
    return registered() == enable;
}
