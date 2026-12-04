#include "rws/ipc/connection.h"

#include <sys/socket.h>
#include <unistd.h>

#include <QElapsedTimer>
#include <QPointer>

#include "rws/base/log.h"

namespace rws::ipc {

Result<PeerCredentials> peerCredentialsOf(int socketFd) {
    if (socketFd < 0) return fail(ErrorCode::Unavailable, "socket not connected");
    ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(socketFd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred))
        return fail(ErrorCode::IoError, "SO_PEERCRED failed");
    if (cred.pid <= 0 && cred.uid == static_cast<uid_t>(-1))
        return fail(ErrorCode::Unavailable, "peer credentials not available");
    return PeerCredentials{static_cast<std::uint32_t>(cred.uid), static_cast<std::uint32_t>(cred.gid),
                           static_cast<std::int32_t>(cred.pid)};
}

Connection::Connection(QLocalSocket* socket, QObject* parent) : QObject(parent), socket_(socket) {
    socket_->setParent(this);
    connect(socket_, &QLocalSocket::readyRead, this, &Connection::onReadyRead);
    connect(socket_, &QLocalSocket::disconnected, this, &Connection::onDisconnected);
    connect(socket_, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
        if (socket_->state() == QLocalSocket::UnconnectedState) onDisconnected();
    });
}

Connection::~Connection() = default;

void Connection::setMaxMessageBytes(std::uint32_t maxBytes) { decoder_.setMaxMessageBytes(maxBytes); }

bool Connection::isOpen() const { return !rejected_ && socket_->state() == QLocalSocket::ConnectedState; }

int Connection::socketDescriptor() const {
    return socket_->state() == QLocalSocket::ConnectedState ? static_cast<int>(socket_->socketDescriptor()) : -1;
}

Result<PeerCredentials> Connection::peerCredentials() const { return peerCredentialsOf(socketDescriptor()); }

bool Connection::peerIsSameUser() const {
    const auto cred = peerCredentials();
    return cred && cred->uid == static_cast<std::uint32_t>(::getuid());
}

Status Connection::send(const google::protobuf::MessageLite& message) {
    if (!isOpen()) return fail(ErrorCode::Unavailable, "ipc connection closed");
    auto frame = encodeFrame(message, decoder_.maxMessageBytes());
    if (!frame) return std::unexpected(frame.error());
    if (socket_->write(*frame) != frame->size()) return fail(ErrorCode::IoError, "ipc write failed");
    return {};
}

Status Connection::sendPayload(const QByteArray& payload) {
    if (!isOpen()) return fail(ErrorCode::Unavailable, "ipc connection closed");
    auto frame = encodeFrame(payload, decoder_.maxMessageBytes());
    if (!frame) return std::unexpected(frame.error());
    if (socket_->write(*frame) != frame->size()) return fail(ErrorCode::IoError, "ipc write failed");
    return {};
}

bool Connection::flush(int timeoutMs) {
    QElapsedTimer t;
    t.start();
    while (socket_->bytesToWrite() > 0) {
        if (socket_->state() != QLocalSocket::ConnectedState) return false;
        const int left = timeoutMs < 0 ? -1 : static_cast<int>(timeoutMs - t.elapsed());
        if (timeoutMs >= 0 && left <= 0) return false;
        if (!socket_->waitForBytesWritten(left)) return false;
    }
    return true;
}

void Connection::reject(const QString& reason) {
    if (rejected_) return;
    rejected_ = true;
    log::warn("ipc", "connection_rejected", {{"reason", reason.toStdString()}});
    QPointer<Connection> self(this);
    emit protocolError(reason);
    if (!self) return;
    socket_->abort();
    if (self) onDisconnected();
}

void Connection::close() {
    if (socket_->state() == QLocalSocket::UnconnectedState) return;
    socket_->disconnectFromServer();
}

Result<QByteArray> Connection::waitForMessage(int timeoutMs) {
    QElapsedTimer t;
    t.start();
    ++blockingDepth_;
    struct Guard {
        int& d;
        ~Guard() { --d; }
    } guard{blockingDepth_};
    // Drain anything already buffered by the socket.
    if (socket_->bytesAvailable() > 0) onReadyRead();
    for (;;) {
        if (!blockingQueue_.empty()) {
            QByteArray p = std::move(blockingQueue_.front());
            blockingQueue_.pop_front();
            return p;
        }
        if (rejected_) return fail(ErrorCode::ProtocolError, "ipc protocol error");
        if (socket_->state() != QLocalSocket::ConnectedState)
            return fail(ErrorCode::Unavailable, "ipc connection closed");
        const int left = timeoutMs < 0 ? -1 : static_cast<int>(timeoutMs - t.elapsed());
        if (timeoutMs >= 0 && left <= 0) return fail(ErrorCode::Timeout, "timed out waiting for ipc message");
        socket_->waitForReadyRead(left);  // emits readyRead -> onReadyRead
    }
}

void Connection::onReadyRead() {
    if (rejected_) {
        socket_->readAll();
        return;
    }
    const QByteArray data = socket_->readAll();
    if (data.isEmpty()) return;
    if (auto s = decoder_.feed(data); !s) {
        reject(QString::fromStdString(s.error().message));
        return;
    }
    QPointer<Connection> self(this);
    while (self && !rejected_ && decoder_.hasFrame()) {
        QByteArray payload = decoder_.takeFrame();
        if (blockingDepth_ > 0) {
            blockingQueue_.push_back(std::move(payload));
        } else {
            emit messageReceived(payload);
        }
    }
}

void Connection::onDisconnected() {
    if (disconnectEmitted_) return;
    disconnectEmitted_ = true;
    emit disconnected();
}

}  // namespace rws::ipc
