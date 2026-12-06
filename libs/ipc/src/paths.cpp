#include "remotewm/ipc/paths.h"

#include <sys/stat.h>
#include <unistd.h>

#include <QDir>
#include <QFile>
#include <cerrno>

namespace remotewm::ipc {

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

}  // namespace remotewm::ipc
