#pragma once
// Client side of a local IPC endpoint with auto-reconnect/backoff and a blocking
// call() helper for CLI-style request/response.
#include <QObject>
#include <QString>
#include <QTimer>
#include <cstdint>
#include <functional>
#include <span>

#include "remotewm/base/result.h"
#include "remotewm/ipc/connection.h"

namespace remotewm::ipc {

class Client : public QObject {
    Q_OBJECT
public:
    explicit Client(QString path, QObject* parent = nullptr);
    ~Client() override;

    void setMaxMessageBytes(std::uint32_t maxBytes) { maxBytes_ = maxBytes; }
    // Exponential backoff between attempts: initialMs, doubling up to maxMs.
    void setAutoReconnect(bool enabled, int initialMs = 100, int maxMs = 5000);
    // Defaults to true: refuse servers whose socket is owned by another uid.
    void setRequireSameUser(bool require) { requireSameUser_ = require; }

    // Asynchronous: connects (and reconnects if enabled); emits connected().
    void start();
    // Stops reconnecting and closes the current connection.
    void stop();
    // Synchronous single attempt series until timeout (no event loop needed).
    Status connectBlocking(int timeoutMs = 3000);

    bool isConnected() const;
    Connection* connection() const { return connection_; }  // null when disconnected
    QString path() const { return path_; }

    Status send(const google::protobuf::MessageLite& message);
    // See Connection::sendWithFds / sendSensitive.
    Status sendWithFds(const google::protobuf::MessageLite& message, std::span<const int> fds);
    Status sendSensitive(const google::protobuf::MessageLite& message, std::span<const int> fds = {});

    // Descriptors that arrived with the message currently being delivered through
    // messageReceived() (also for messages replayed after call()). Call it from a slot connected
    // DIRECTLY to messageReceived(); unclaimed descriptors are closed when the emission returns.
    ReceivedFds takeReceivedFds();

    // Sends `request`, then blocks (without a running event loop) until a payload that
    // parses as Resp and satisfies `match` arrives, or timeout. Other payloads received
    // meanwhile are re-emitted through messageReceived() after the call returns.
    template <typename Resp>
    Result<Resp> call(const google::protobuf::MessageLite& request, int timeoutMs = 5000,
                      std::function<bool(const Resp&)> match = {}) {
        Resp out;
        auto s = callRaw(request, timeoutMs, [&](const QByteArray& payload) -> Result<bool> {
            auto parsed = parseMessage<Resp>(payload);
            if (!parsed)
                return std::unexpected(parsed.error());
            if (match && !match(*parsed))
                return false;
            out = std::move(*parsed);
            return true;
        });
        if (!s)
            return std::unexpected(s.error());
        return out;
    }

signals:
    void connected();
    void disconnected();
    void messageReceived(const QByteArray& payload);
    void protocolError(const QString& reason);

private:
    Status callRaw(const google::protobuf::MessageLite& request, int timeoutMs,
                   const std::function<Result<bool>(const QByteArray&)>& accept);
    void attempt();
    void adopt(QLocalSocket* socket);
    void dropConnection();
    void scheduleRetry();

    QString path_;
    Connection* connection_ = nullptr;
    QLocalSocket* pending_ = nullptr;
    QTimer retryTimer_;
    ReceivedFds* replayFds_ = nullptr;  // descriptors of a deferred message being re-emitted
    std::uint32_t maxBytes_ = kDefaultMaxMessageBytes;
    bool autoReconnect_ = true;
    bool requireSameUser_ = true;
    bool running_ = false;
    int initialBackoffMs_ = 100;
    int maxBackoffMs_ = 5000;
    int backoffMs_ = 100;
};

}  // namespace remotewm::ipc
