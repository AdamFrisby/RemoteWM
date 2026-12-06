#include "remotewm/ipc/client.h"

#include <QElapsedTimer>
#include <QLocalSocket>
#include <QPointer>
#include <QThread>
#include <algorithm>
#include <vector>

#include "remotewm/base/log.h"
#include "remotewm/ipc/paths.h"

namespace remotewm::ipc {

Client::Client(QString path, QObject* parent) : QObject(parent), path_(localEndpointName(path)) {
    retryTimer_.setSingleShot(true);
    connect(&retryTimer_, &QTimer::timeout, this, &Client::attempt);
}

Client::~Client() {
    running_ = false;
    retryTimer_.stop();
}

void Client::setAutoReconnect(bool enabled, int initialMs, int maxMs) {
    autoReconnect_ = enabled;
    initialBackoffMs_ = std::max(1, initialMs);
    maxBackoffMs_ = std::max(initialBackoffMs_, maxMs);
    backoffMs_ = initialBackoffMs_;
}

void Client::start() {
    running_ = true;
    backoffMs_ = initialBackoffMs_;
    if (!connection_ && !pending_)
        attempt();
}

void Client::stop() {
    running_ = false;
    retryTimer_.stop();
    if (pending_) {
        pending_->disconnect(this);
        pending_->abort();
        pending_->deleteLater();
        pending_ = nullptr;
    }
    if (connection_) {
        Connection* c = connection_;
        connection_ = nullptr;
        c->disconnect(this);
        c->close();
        c->deleteLater();
        emit disconnected();
    }
}

bool Client::isConnected() const {
    return connection_ && connection_->isOpen();
}

Status Client::send(const google::protobuf::MessageLite& message) {
    if (!connection_)
        return fail(ErrorCode::Unavailable, "ipc client not connected");
    return connection_->send(message);
}

Status Client::sendWithFds(const google::protobuf::MessageLite& message, std::span<const int> fds) {
    if (!connection_)
        return fail(ErrorCode::Unavailable, "ipc client not connected");
    return connection_->sendWithFds(message, fds);
}

Status Client::sendSensitive(const google::protobuf::MessageLite& message, std::span<const int> fds) {
    if (!connection_)
        return fail(ErrorCode::Unavailable, "ipc client not connected");
    return connection_->sendSensitive(message, fds);
}

ReceivedFds Client::takeReceivedFds() {
    if (replayFds_)
        return std::move(*replayFds_);
    if (connection_)
        return connection_->takeReceivedFds();
    return {};
}

void Client::attempt() {
    if (connection_ || pending_)
        return;
    auto* socket = new QLocalSocket(this);
    pending_ = socket;
    connect(socket, &QLocalSocket::connected, this, [this, socket] {
        if (pending_ != socket)
            return;
        pending_ = nullptr;
        socket->disconnect(this);
        adopt(socket);
    });
    connect(socket, &QLocalSocket::errorOccurred, this, [this, socket](QLocalSocket::LocalSocketError) {
        if (pending_ != socket)
            return;
        pending_ = nullptr;
        socket->disconnect(this);
        socket->deleteLater();
        scheduleRetry();
    });
    socket->connectToServer(path_);
}

void Client::adopt(QLocalSocket* socket) {
    auto* c = new Connection(socket, this);
    c->setMaxMessageBytes(maxBytes_);
    if (requireSameUser_ && !c->peerIsSameUser()) {
        log::warn("ipc", "server_uid_mismatch");
        c->abort();
        c->deleteLater();
        emit protocolError(QStringLiteral("ipc server is owned by another user"));
        scheduleRetry();
        return;
    }
    connection_ = c;
    backoffMs_ = initialBackoffMs_;
    connect(c, &Connection::messageReceived, this, &Client::messageReceived);
    connect(c, &Connection::protocolError, this, &Client::protocolError);
    connect(c, &Connection::disconnected, this, [this, c] {
        if (connection_ != c)
            return;
        dropConnection();
        scheduleRetry();
    });
    emit connected();
}

void Client::dropConnection() {
    if (!connection_)
        return;
    Connection* c = connection_;
    connection_ = nullptr;
    c->disconnect(this);
    c->deleteLater();
    emit disconnected();
}

void Client::scheduleRetry() {
    if (!running_ || !autoReconnect_)
        return;
    retryTimer_.start(backoffMs_);
    backoffMs_ = std::min(maxBackoffMs_, backoffMs_ * 2);
}

Status Client::connectBlocking(int timeoutMs) {
    if (isConnected())
        return {};
    if (pending_) {
        pending_->disconnect(this);
        pending_->abort();
        pending_->deleteLater();
        pending_ = nullptr;
    }
    retryTimer_.stop();
    if (connection_)
        dropConnection();
    QElapsedTimer t;
    t.start();
    int backoff = initialBackoffMs_;
    for (;;) {
        auto* socket = new QLocalSocket(this);
        socket->connectToServer(path_);
        const int left = std::max(1, static_cast<int>(timeoutMs - t.elapsed()));
        if (socket->state() == QLocalSocket::ConnectedState || socket->waitForConnected(left)) {
            adopt(socket);
            if (connection_)
                return {};
            return fail(ErrorCode::PermissionDenied, "ipc server is owned by another user");
        }
        delete socket;
        if (!autoReconnect_ || t.elapsed() + backoff >= timeoutMs)
            return fail(ErrorCode::Unavailable, "cannot connect to ipc server");
        QThread::msleep(static_cast<unsigned long>(backoff));
        backoff = std::min(maxBackoffMs_, backoff * 2);
    }
}

Status Client::callRaw(const google::protobuf::MessageLite& request, int timeoutMs,
                       const std::function<Result<bool>(const QByteArray&)>& accept) {
    if (!connection_) {
        if (auto s = connectBlocking(timeoutMs); !s)
            return s;
    }
    Connection* c = connection_;
    if (auto s = c->send(request); !s)
        return s;
    QElapsedTimer t;
    t.start();
    std::vector<ReceivedMessage> deferred;
    Status result{};
    for (;;) {
        const int left = static_cast<int>(timeoutMs - t.elapsed());
        if (left <= 0) {
            result = fail(ErrorCode::Timeout, "timed out waiting for ipc response");
            break;
        }
        auto message = c->waitForMessageWithFds(left);
        if (!message) {
            result = std::unexpected(message.error());
            break;
        }
        auto accepted = accept(message->payload);
        if (!accepted) {
            c->reject(QStringLiteral("malformed protobuf payload"));
            result = std::unexpected(accepted.error());
            break;
        }
        if (*accepted)
            break;
        deferred.push_back(std::move(*message));
    }
    QPointer<Client> self(this);
    for (auto& d : deferred) {
        replayFds_ = &d.fds;  // claimable through takeReceivedFds(); closed with `deferred` otherwise
        emit messageReceived(d.payload);
        if (!self)
            return result;
        replayFds_ = nullptr;
    }
    return result;
}

}  // namespace remotewm::ipc
