#pragma once
// Framed protobuf connection over a local (unix domain) socket, able to carry file descriptors
// (SCM_RIGHTS) attached to individual messages.
//
// ── I/O model ────────────────────────────────────────────────────────────────────────────────────
// The QLocalSocket handed to the constructor is used only to *establish* the connection. As soon as
// it is connected the Connection duplicates its descriptor, aborts the QLocalSocket and from then
// on performs ALL traffic itself with sendmsg()/recvmsg() driven by QSocketNotifiers. Reason:
// QLocalSocket reads with read(2), which silently discards (closes) any descriptors attached to the
// bytes it reads, and it reads eagerly into a private buffer, so fd passing cannot coexist with it.
//
// ── Descriptors and stream framing ───────────────────────────────────────────────────────────────
// SCM_RIGHTS data attaches to a byte range of the stream, not to a message. The rules that make the
// association exact:
//   * Sender: a frame that carries descriptors is written with its own sendmsg() whose first byte
//     is the frame header; the descriptors ride on that call only (the kernel delivers them with
//     the first byte even when the write is partial; the remainder is sent without ancillary data).
//     The header word declares how many descriptors belong to the frame (see framing.h).
//   * Receiver: every recvmsg() may yield descriptors; they are appended to a FIFO in arrival order.
//     Because descriptors arrive no later than the first byte of their frame and frames are decoded
//     in stream order, a completed frame declaring N descriptors takes exactly the N oldest FIFO
//     entries. Fewer than N available, descriptors arriving while no frame is pending, more than
//     the pending frame declares, or a truncated control message (MSG_CTRUNC, i.e. more than
//     kMaxFdsPerMessage in one go) are protocol violations: the connection is rejected.
//   * Ownership: received descriptors are O_CLOEXEC and owned by the Connection until a handler
//     claims them (takeReceivedFds() / ReceivedFds::take()). Whatever is not claimed by the time the
//     message handler returns is closed. Descriptors queued for sending are private duplicates,
//     closed after transmission or when the connection goes away. Nothing leaks on any error path.
//
// ── Windows (ADR 0016 §3) ─────────────────────────────────────────────────────────────────────────
// The QLocalSocket is a named pipe and stays in charge of all I/O (there is no SCM_RIGHTS to protect).
// "Descriptors" are kernel HANDLEs carried as ints (HandleToLong). A frame declaring N handles carries
// their N u32 values in-band at the start of its payload field. Only a *handle broker* connection
// (remotewm-core: every connection accepted by ipc::Server) duplicates handles: it pushes the handles it
// sends into the peer process and pulls the values it receives out of the peer process
// (DUPLICATE_CLOSE_SOURCE). A non-broker peer sends its own handle values and receives ready-to-use ones.
#include <QByteArray>
#include <QLocalSocket>
#include <QObject>
#include <QSocketNotifier>
#include <QString>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/ipc/framing.h"

namespace remotewm::ipc {

struct PeerCredentials {
    std::uint32_t uid = 0;
    std::uint32_t gid = 0;
    std::int32_t pid = 0;
};

// SO_PEERCRED on a connected AF_UNIX socket fd.
Result<PeerCredentials> peerCredentialsOf(int socketFd);

// The descriptors that arrived with one message (at most kMaxFdsPerMessage, in sender order).
// Move-only owner: anything not take()n is closed on destruction.
class ReceivedFds {
public:
    ReceivedFds() noexcept { fds_.fill(-1); }
    ~ReceivedFds() { closeAll(); }
    ReceivedFds(ReceivedFds&& o) noexcept : fds_(o.fds_), count_(o.count_) {
        o.fds_.fill(-1);
        o.count_ = 0;
    }
    ReceivedFds& operator=(ReceivedFds&& o) noexcept {
        if (this != &o) {
            closeAll();
            fds_ = o.fds_;
            count_ = o.count_;
            o.fds_.fill(-1);
            o.count_ = 0;
        }
        return *this;
    }
    ReceivedFds(const ReceivedFds&) = delete;
    ReceivedFds& operator=(const ReceivedFds&) = delete;

    // Number of descriptors that arrived with the message (does not shrink when one is taken).
    std::size_t size() const noexcept { return count_; }
    bool empty() const noexcept { return count_ == 0; }
    // Borrowed descriptor, -1 if out of range or already taken.
    int peek(std::size_t index) const noexcept { return index < count_ ? fds_[index] : -1; }
    // Transfers ownership of descriptor `index` to the caller (who must close it). -1 if out of
    // range or already taken.
    [[nodiscard]] int take(std::size_t index) noexcept {
        if (index >= count_)
            return -1;
        const int fd = fds_[index];
        fds_[index] = -1;
        return fd;
    }
    void closeAll() noexcept;

private:
    friend class Connection;
    std::array<int, kMaxFdsPerMessage> fds_;
    std::size_t count_ = 0;
};

struct ReceivedMessage {
    QByteArray payload;
    ReceivedFds fds;
};

class Connection : public QObject {
    Q_OBJECT
public:
    // Takes ownership of `socket` (reparented). The socket may still be connecting; it is replaced
    // by the Connection's own descriptor once connected (see the I/O model above).
    explicit Connection(QLocalSocket* socket, QObject* parent = nullptr);
    ~Connection() override;

    // Clamped to kMaxFrameBytes.
    void setMaxMessageBytes(std::uint32_t maxBytes);
    std::uint32_t maxMessageBytes() const { return decoder_.maxMessageBytes(); }

    // Windows: this end duplicates handles in and out of the peer process (see above). Set before the
    // first message; ipc::Server sets it on every accepted connection. No effect on POSIX.
    void setHandleBroker(bool broker) { handleBroker_ = broker; }
    bool handleBroker() const { return handleBroker_; }

    bool isOpen() const;
    int socketDescriptor() const;  // the connection's own fd, -1 if not connected / closed

    // Peer identity (design 24.1). Unavailable until connected.
    Result<PeerCredentials> peerCredentials() const;
    // True only when the peer uid could be read and equals the calling user's uid.
    bool peerIsSameUser() const;

    // Frames and queues the message (written immediately when the socket accepts it, otherwise as
    // it becomes writable). ResourceExhausted if it exceeds the max size (nothing is sent);
    // Unavailable if the connection is closed.
    Status send(const google::protobuf::MessageLite& message);
    Status sendPayload(const QByteArray& payload);

    // As send(), with up to kMaxFdsPerMessage descriptors delivered together with this message (in
    // order). The descriptors are duplicated before the call returns: the caller keeps ownership of
    // its own and may close them immediately. InvalidArgument for more than kMaxFdsPerMessage or an
    // invalid descriptor, ResourceExhausted when the process is out of descriptors; in every
    // failure case nothing is queued and nothing leaks.
    Status sendWithFds(const google::protobuf::MessageLite& message, std::span<const int> fds);

    // As sendWithFds(), for messages containing secrets: the serialised frame is written into a
    // private buffer that is zeroised as soon as its last byte has been handed to the kernel (or
    // when the connection is torn down first). The caller remains responsible for wiping `message`.
    Status sendSensitive(const google::protobuf::MessageLite& message, std::span<const int> fds = {});

    // Diagnostics for tests: total bytes of sensitive frames zeroised so far (process-wide).
    static std::uint64_t sensitiveBytesWiped() noexcept;

    // Bytes queued but not yet written.
    std::size_t bytesToWrite() const noexcept { return pendingOutBytes_; }
    // Blocks until all queued bytes are written (CLI / shutdown paths).
    bool flush(int timeoutMs = 1000);

    // Hard-fail the connection: emits protocolError(reason) then drops the socket.
    // Use when a payload fails to parse or violates the protocol.
    void reject(const QString& reason);
    void close();  // graceful: flushes pending writes, then disconnects
    void abort();  // immediate, silent: drops pending writes, emits nothing

    // Descriptors that arrived with the message currently being delivered through
    // messageReceived(). Only meaningful inside a slot DIRECTLY connected to messageReceived()
    // (or Client::messageReceived()); the first caller gets them, later callers get an empty set.
    // Unclaimed descriptors are closed when the emission returns.
    ReceivedFds takeReceivedFds();

    // Blocking receive without a running event loop (CLI use). While waiting, frames
    // are returned here instead of being emitted through messageReceived().
    // waitForMessage() closes any descriptors that came with the message.
    Result<QByteArray> waitForMessage(int timeoutMs);
    Result<ReceivedMessage> waitForMessageWithFds(int timeoutMs);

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

    // As onMessage(), the handler additionally receives the message's descriptors:
    // handler(const M&, ReceivedFds&). `context` must live in the connection's thread.
    template <typename M, typename F>
    QMetaObject::Connection onMessageWithFds(QObject* context, F handler) {
        return connect(
            this, &Connection::messageReceived, context,
            [this, handler = std::move(handler)](const QByteArray& payload) mutable {
                ReceivedFds fds = takeReceivedFds();
                auto parsed = parseMessage<M>(payload);
                if (!parsed) {
                    reject(QStringLiteral("malformed protobuf payload"));
                    return;
                }
                handler(*parsed, fds);
            },
            Qt::DirectConnection);
    }

signals:
    void messageReceived(const QByteArray& payload);
    void protocolError(const QString& reason);
    void disconnected();

private:
    struct OutFrame {
        std::vector<char> bytes;
        std::size_t offset = 0;
        std::array<int, kMaxFdsPerMessage> fds{{-1, -1, -1, -1}};
        std::size_t fdCount = 0;  // descriptors not yet transmitted
        bool sensitive = false;

        OutFrame() = default;
        OutFrame(OutFrame&& o) noexcept;
        OutFrame& operator=(OutFrame&&) = delete;
        OutFrame(const OutFrame&) = delete;
        ~OutFrame();
        void closeFds() noexcept;
    };
    enum class ReadOutcome { Again, Eof, Violation };

    void takeOver();
    void ensureNotifiers();
    Status enqueue(const google::protobuf::MessageLite* message, const QByteArray* payload, std::span<const int> fds,
                   bool sensitive);
    bool writeSome();                          // false on a hard write error
    ReadOutcome readSome(QString* violation);  // decodes into inbox_
    void pump(bool readable);                  // notifier entry point
    void dispatch();
    void scheduleDispatch();
    void handleClosed();
    void teardown() noexcept;
    void onDisconnected();

    QLocalSocket* socket_;  // only until connected; nullptr afterwards
    int fd_ = -1;
    QSocketNotifier* readNotifier_ = nullptr;
    QSocketNotifier* writeNotifier_ = nullptr;

    FrameDecoder decoder_;
    std::deque<int> rxFds_;              // received, not yet associated with a frame
    std::deque<ReceivedMessage> inbox_;  // decoded, not yet delivered
    ReceivedFds currentFds_;             // descriptors of the message being emitted
    std::deque<OutFrame> out_;
    std::size_t pendingOutBytes_ = 0;

    int blockingDepth_ = 0;
    bool dispatching_ = false;
    bool dispatchScheduled_ = false;
    bool closing_ = false;
    bool writeFailed_ = false;
    bool rejected_ = false;
    bool disconnectEmitted_ = false;
    bool handleBroker_ = false;
    void* peerProcess_ = nullptr;  // Windows broker: PROCESS_DUP_HANDLE handle of the peer
};

}  // namespace remotewm::ipc
