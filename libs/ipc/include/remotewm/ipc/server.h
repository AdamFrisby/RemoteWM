#pragma once
// Per-user local IPC listener (design 24.1): socket under a 0700 directory, socket
// mode 0600, stale-socket cleanup, peers of other uids rejected before any byte is read.
#include <cstdint>
#include <optional>

#include <QLocalServer>
#include <QObject>
#include <QString>

#include "remotewm/base/result.h"
#include "remotewm/ipc/connection.h"

namespace remotewm::ipc {

class Server : public QObject {
    Q_OBJECT
public:
    explicit Server(QObject* parent = nullptr);
    ~Server() override;

    void setMaxMessageBytes(std::uint32_t maxBytes) { maxBytes_ = maxBytes; }
    // Defaults to getuid(). Exposed for tests of the rejection path.
    void setAllowedUid(std::uint32_t uid) { allowedUid_ = uid; }

    // Creates/validates the parent directory (0700, owned by us), removes a stale
    // socket file, listens. AlreadyExists if a live server already owns the path.
    Status listen(const QString& path);
    void close();  // stops listening and removes the socket file; connections stay open
    bool isListening() const;
    QString path() const { return path_; }

signals:
    // The connection is a child of the server; reparent or deleteLater() as needed.
    // Its peer has already been verified to be the allowed uid.
    void newConnection(remotewm::ipc::Connection* connection);
    void peerRejected(quint32 uid, qint32 pid);

private:
    void onNewConnection();

    QLocalServer server_;
    QString path_;
    std::uint32_t maxBytes_ = kDefaultMaxMessageBytes;
    std::uint32_t allowedUid_;
};

}  // namespace remotewm::ipc
