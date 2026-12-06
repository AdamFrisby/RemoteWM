#include "remotewm/ipc/server.h"

#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <QFile>
#include <QFileInfo>
#include <QLocalSocket>

#include "remotewm/base/log.h"
#include "remotewm/ipc/paths.h"

namespace remotewm::ipc {

Server::Server(QObject* parent) : QObject(parent), allowedUid_(static_cast<std::uint32_t>(::getuid())) {
    server_.setSocketOptions(QLocalServer::UserAccessOption);
    connect(&server_, &QLocalServer::newConnection, this, &Server::onNewConnection);
}

Server::~Server() {
    close();
}

Status Server::listen(const QString& path) {
    if (server_.isListening())
        return fail(ErrorCode::AlreadyExists, "ipc server already listening");
    const QFileInfo info(path);
    if (!info.isAbsolute())
        return fail(ErrorCode::InvalidArgument, "ipc socket path must be absolute");
    const QByteArray native = QFile::encodeName(path);
    if (static_cast<std::size_t>(native.size()) >= sizeof(sockaddr_un{}.sun_path))
        return fail(ErrorCode::InvalidArgument, "ipc socket path too long");
    if (auto s = ensurePrivateDir(info.absolutePath()); !s)
        return s;

    struct stat st{};
    if (::lstat(native.constData(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode))
            return fail(ErrorCode::AlreadyExists, "ipc path exists and is not a socket");
        // Stale-socket check: if something answers, the path is live and not ours to take.
        QLocalSocket probe;
        probe.connectToServer(path);
        if (probe.waitForConnected(250)) {
            probe.abort();
            return fail(ErrorCode::AlreadyExists, "another instance is listening on the ipc socket");
        }
        if (::unlink(native.constData()) != 0)
            return fail(ErrorCode::IoError, "cannot remove stale ipc socket");
        log::info("ipc", "stale_socket_removed");
    }

    if (!server_.listen(path))
        return fail(ErrorCode::IoError, "cannot listen on ipc socket");
    if (::chmod(native.constData(), 0600) != 0) {
        server_.close();
        ::unlink(native.constData());
        return fail(ErrorCode::IoError, "cannot restrict ipc socket permissions");
    }
    path_ = path;
    return {};
}

void Server::close() {
    if (!server_.isListening())
        return;
    server_.close();
    if (!path_.isEmpty())
        ::unlink(QFile::encodeName(path_).constData());
}

bool Server::isListening() const {
    return server_.isListening();
}

void Server::onNewConnection() {
    while (QLocalSocket* socket = server_.nextPendingConnection()) {
        const auto cred = peerCredentialsOf(static_cast<int>(socket->socketDescriptor()));
        if (!cred || cred->uid != allowedUid_) {
            const quint32 uid = cred ? cred->uid : static_cast<quint32>(-1);
            const qint32 pid = cred ? cred->pid : -1;
            log::warn("ipc", "peer_rejected", {{"uid", uid}, {"pid", pid}});
            socket->abort();
            socket->deleteLater();
            emit peerRejected(uid, pid);
            continue;
        }
        auto* connection = new Connection(socket, this);
        connection->setMaxMessageBytes(maxBytes_);
        emit newConnection(connection);
    }
}

}  // namespace remotewm::ipc
