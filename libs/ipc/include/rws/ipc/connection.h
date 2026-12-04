#pragma once
// Framed protobuf connection over a local (unix domain) socket.
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>

#include <QByteArray>
#include <QLocalSocket>
#include <QObject>
#include <QString>

#include "rws/base/result.h"
#include "rws/ipc/framing.h"

namespace rws::ipc {

struct PeerCredentials {
    std::uint32_t uid = 0;
    std::uint32_t gid = 0;
    std::int32_t pid = 0;
};

// SO_PEERCRED on a connected AF_UNIX socket fd.
Result<PeerCredentials> peerCredentialsOf(int socketFd);

class Connection : public QObject {
    Q_OBJECT
public:
    // Takes ownership of `socket` (reparented). The socket may still be connecting.
    explicit Connection(QLocalSocket* socket, QObject* parent = nullptr);
    ~Connection() override;

    void setMaxMessageBytes(std::uint32_t maxBytes);
    std::uint32_t maxMessageBytes() const { return decoder_.maxMessageBytes(); }

    bool isOpen() const;
    QLocalSocket* socket() const { return socket_; }
    int socketDescriptor() const;  // raw fd (for fd passing), -1 if closed

    // Peer identity (design 24.1). Unavailable until connected.
    Result<PeerCredentials> peerCredentials() const;
    // True only when the peer uid could be read and equals the calling user's uid.
    bool peerIsSameUser() const;

    // Frames and queues the message. ResourceExhausted if it exceeds the max size
    // (nothing is sent); Unavailable if the connection is closed.
    Status send(const google::protobuf::MessageLite& message);
    Status sendPayload(const QByteArray& payload);
    // Blocks until all queued bytes are written (CLI / shutdown paths).
    bool flush(int timeoutMs = 1000);

    // Hard-fail the connection: emits protocolError(reason) then aborts the socket.
    // Use when a payload fails to parse or violates the protocol.
    void reject(const QString& reason);
    void close();  // graceful: flushes pending writes

    // Blocking receive without a running event loop (CLI use). While waiting, frames
    // are returned here instead of being emitted through messageReceived().
    Result<QByteArray> waitForMessage(int timeoutMs);

    // Typed dispatch: parses each payload as M; a malformed payload rejects the
    // connection (protocolError + disconnect) instead of reaching the handler.
    template <typename M, typename F>
    QMetaObject::Connection onMessage(QObject* context, F handler) {
        return connect(this, &Connection::messageReceived, context,
                       [this, handler = std::move(handler)](const QByteArray& payload) mutable {
                           auto parsed = parseMessage<M>(payload);
                           if (!parsed) {
                               reject(QStringLiteral("malformed protobuf payload"));
                               return;
                           }
                           handler(*parsed);
                       });
    }

signals:
    void messageReceived(const QByteArray& payload);
    void protocolError(const QString& reason);
    void disconnected();

private:
    void onReadyRead();
    void onDisconnected();

    QLocalSocket* socket_;
    FrameDecoder decoder_;
    std::deque<QByteArray> blockingQueue_;
    int blockingDepth_ = 0;
    bool rejected_ = false;
    bool disconnectEmitted_ = false;
};

}  // namespace rws::ipc
