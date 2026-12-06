#include "remotewm/ipc/paths.h"

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <cerrno>

#include "remotewm/base/platform.h"

namespace remotewm::ipc {

#ifdef _WIN32
// Windows (ADR 0016): endpoints are named pipes in the machine-wide pipe namespace, so their names carry the user SID
// (another user cannot take ours; clients still verify the server's SID). The runtime dir only holds files.
namespace {
QString pipePrefix() {
    return QStringLiteral("remotewm-") + QString::fromStdString(platform::currentUserId());
}
}  // namespace

QString runtimeDir() {
    const QByteArray over = qgetenv("REMOTEWM_RUNTIME_DIR");
    if (!over.isEmpty())
        return QString::fromLocal8Bit(over);
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/RemoteWM/run");
}

QString coreSocketPath() {
    const QByteArray over = qgetenv("REMOTEWM_CORE_SOCKET");
    if (!over.isEmpty())
        return QString::fromLocal8Bit(over);
    return pipePrefix() + QStringLiteral("-core");
}

QString workerSocketPath(const SessionId& sessionId) {
    return pipePrefix() + QStringLiteral("-w-") + QString::fromStdString(sessionId.toString());
}

QString localEndpointName(const QString& pathOrName) {
    if (pathOrName.startsWith(QStringLiteral("\\\\.\\pipe\\")))
        return pathOrName;
    QString name = pathOrName;
    name.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return name;
}

Status ensurePrivateDir(const QString& dir) {
    if (dir.isEmpty())
        return fail(ErrorCode::InvalidArgument, "empty ipc directory");
    const QFileInfo info(dir);
    if (info.exists() && (!info.isDir() || info.isSymLink() || info.isJunction()))
        return fail(ErrorCode::PermissionDenied, "ipc path is not a directory");
    if (!QDir().mkpath(dir))
        return fail(ErrorCode::IoError, "cannot create ipc directory");
    if (!platform::restrictToCurrentUser(std::filesystem::path(dir.toStdWString())))
        return fail(ErrorCode::IoError, "cannot restrict ipc directory permissions");
    return {};
}

#else
QString localEndpointName(const QString& pathOrName) {
    return pathOrName;
}

QString runtimeDir() {
    const QByteArray over = qgetenv("REMOTEWM_RUNTIME_DIR");
    if (!over.isEmpty())
        return QFile::decodeName(over);
    const QByteArray xdg = qgetenv("XDG_RUNTIME_DIR");
    if (!xdg.isEmpty() && xdg.startsWith('/'))
        return QFile::decodeName(xdg) + QStringLiteral("/remotewm");
    return QStringLiteral("/tmp/remotewm-%1").arg(static_cast<qulonglong>(::getuid()));
}

QString coreSocketPath() {
    const QByteArray over = qgetenv("REMOTEWM_CORE_SOCKET");
    if (!over.isEmpty())
        return QFile::decodeName(over);
    return runtimeDir() + QStringLiteral("/core.sock");
}

QString workerSocketPath(const SessionId& sessionId) {
    return runtimeDir() + QStringLiteral("/w-") + QString::fromStdString(sessionId.toString()) +
           QStringLiteral(".sock");
}

Status ensurePrivateDir(const QString& dir) {
    if (dir.isEmpty())
        return fail(ErrorCode::InvalidArgument, "empty ipc directory");
    const QByteArray native = QFile::encodeName(dir);
    struct stat st{};
    if (::lstat(native.constData(), &st) != 0) {
        if (errno != ENOENT)
            return fail(ErrorCode::IoError, "cannot stat ipc directory");
        const QString parent = QFileInfo(dir).absolutePath();
        if (!QDir().mkpath(parent))
            return fail(ErrorCode::IoError, "cannot create ipc parent directory");
        if (::mkdir(native.constData(), 0700) != 0 && errno != EEXIST)
            return fail(ErrorCode::IoError, "cannot create ipc directory");
        if (::lstat(native.constData(), &st) != 0)
            return fail(ErrorCode::IoError, "cannot stat ipc directory");
    }
    if (!S_ISDIR(st.st_mode))
        return fail(ErrorCode::PermissionDenied, "ipc path is not a directory");
    if (st.st_uid != ::getuid())
        return fail(ErrorCode::PermissionDenied, "ipc directory owned by another user");
    if ((st.st_mode & 07777) != 0700) {
        if (::chmod(native.constData(), 0700) != 0)
            return fail(ErrorCode::IoError, "cannot restrict ipc directory permissions");
    }
    return {};
}

#endif

}  // namespace remotewm::ipc
