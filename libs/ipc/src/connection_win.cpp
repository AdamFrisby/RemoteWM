// Windows implementation of remotewm::ipc::Connection (ADR 0016 §3): named pipes through QLocalSocket, handles
// duplicated by the broker end, their values carried in-band. See connection.h for the contract.
#include <windows.h>

#include <QElapsedTimer>
#include <QPointer>
#include <atomic>
#include <cstring>
#include <memory>

#include "remotewm/base/log.h"
#include "remotewm/base/platform.h"
#include "remotewm/ipc/connection.h"
#include "win_peer.h"

namespace remotewm::ipc {

namespace {

constexpr std::size_t kHandleWordBytes = 4;

std::atomic<std::uint64_t> g_sensitiveWiped{0};

void putU32(char* p, std::uint32_t v) {
    p[0] = static_cast<char>(v & 0xff);
    p[1] = static_cast<char>((v >> 8) & 0xff);
    p[2] = static_cast<char>((v >> 16) & 0xff);
    p[3] = static_cast<char>((v >> 24) & 0xff);
}
std::uint32_t getU32(const char* p) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[3])) << 24);
}
HANDLE pipeOf(const QLocalSocket* s) {
    return s ? reinterpret_cast<HANDLE>(s->socketDescriptor()) : nullptr;
}

}  // namespace

Result<PeerCredentials> peerCredentialsOf(int socketFd) {
    if (socketFd == -1 || socketFd == 0)
        return fail(ErrorCode::Unavailable, "pipe not connected");
    auto peer = win::pipePeer(LongToHandle(socketFd));
    if (!peer)
        return std::unexpected(peer.error());
    return PeerCredentials{peer->userHash, 0, static_cast<std::int32_t>(peer->pid)};
}

void ReceivedFds::closeAll() noexcept {
    for (std::size_t i = 0; i < count_; ++i) {
        platform::closeDescriptor(fds_[i]);
        fds_[i] = -1;
    }
    count_ = 0;
}

// OutFrame is not used on Windows (QLocalSocket queues the bytes); the members still need definitions.
Connection::OutFrame::OutFrame(OutFrame&& o) noexcept
    : bytes(std::move(o.bytes)), offset(o.offset), fds(o.fds), fdCount(o.fdCount), sensitive(o.sensitive) {
    o.fds.fill(-1);
    o.fdCount = 0;
}
Connection::OutFrame::~OutFrame() {
    closeFds();
}
void Connection::OutFrame::closeFds() noexcept {
    for (std::size_t i = 0; i < fdCount; ++i)
        platform::closeDescriptor(fds[i]);
    fdCount = 0;
}

std::uint64_t Connection::sensitiveBytesWiped() noexcept {
    return g_sensitiveWiped.load(std::memory_order_relaxed);
}

// ────────────────────────────────────────── lifecycle ───────────────────────────────────────────

Connection::Connection(QLocalSocket* socket, QObject* parent) : QObject(parent), socket_(socket) {
    socket_->setParent(this);
    connect(socket_, &QLocalSocket::readyRead, this, [this] { pump(true); });
    connect(socket_, &QLocalSocket::bytesWritten, this, [this](qint64) { pump(false); });
    connect(socket_, &QLocalSocket::disconnected, this, [this] {
        // Deliver whatever arrived before the pipe broke, then report the close.
        pump(true);
        if (socket_)
            handleClosed();
    });
    connect(socket_, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
        if (socket_ && socket_->state() == QLocalSocket::UnconnectedState)
            onDisconnected();
    });
    if (socket_->state() == QLocalSocket::ConnectedState)
        takeOver();
    else
        connect(socket_, &QLocalSocket::connected, this, &Connection::takeOver);
}

Connection::~Connection() {
    teardown();
}

// Records the pipe handle; a broker opens the peer process for handle duplication.
void Connection::takeOver() {
    if (!socket_)
        return;
    fd_ = HandleToLong(pipeOf(socket_));
    if (socket_->bytesAvailable() > 0)
        QMetaObject::invokeMethod(this, [this] { pump(true); }, Qt::QueuedConnection);
}

void Connection::ensureNotifiers() {}

static HANDLE ensurePeerProcess(void*& cache, QLocalSocket* socket) {
    if (cache)
        return static_cast<HANDLE>(cache);
    auto peer = win::pipePeer(pipeOf(socket));
    if (!peer)
        return nullptr;
    HANDLE h = ::OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, peer->pid);
    cache = h;
    return h;
}

void Connection::teardown() noexcept {
    if (socket_) {
        QLocalSocket* s = socket_;
        socket_ = nullptr;
        s->disconnect(this);
        s->abort();
        s->deleteLater();
    }
    fd_ = -1;
    if (peerProcess_) {
        ::CloseHandle(static_cast<HANDLE>(peerProcess_));
        peerProcess_ = nullptr;
    }
    out_.clear();
    pendingOutBytes_ = 0;
    for (int fd : rxFds_)
        platform::closeDescriptor(fd);
    rxFds_.clear();
}

void Connection::setMaxMessageBytes(std::uint32_t maxBytes) {
    decoder_.setMaxMessageBytes(maxBytes);
}

bool Connection::isOpen() const {
    return socket_ && socket_->state() == QLocalSocket::ConnectedState && !rejected_ && !closing_ && !writeFailed_;
}

int Connection::socketDescriptor() const {
    return socket_ && socket_->state() == QLocalSocket::ConnectedState ? fd_ : -1;
}

Result<PeerCredentials> Connection::peerCredentials() const {
    return peerCredentialsOf(socketDescriptor());
}

bool Connection::peerIsSameUser() const {
    if (socketDescriptor() == -1)
        return false;
    auto peer = win::pipePeer(pipeOf(socket_));
    return peer && peer->sameUser && !peer->remote;
}

// ──────────────────────────────────────────── sending ────────────────────────────────────────────

Status Connection::enqueue(const google::protobuf::MessageLite* message, const QByteArray* payload,
                           std::span<const int> fds, bool sensitive) {
    if (!isOpen())
        return fail(ErrorCode::Unavailable, "ipc connection closed");
    if (fds.size() > kMaxFdsPerMessage)
        return fail(ErrorCode::InvalidArgument, "too many file descriptors for one ipc message");
    const std::size_t size = message ? message->ByteSizeLong() : static_cast<std::size_t>(payload->size());
    const std::size_t field = size + fds.size() * kHandleWordBytes;
    if (size > decoder_.maxMessageBytes() || field > kMaxFrameBytes)
        return fail(ErrorCode::ResourceExhausted, "ipc message exceeds maximum size");

    // Handles: a broker pushes duplicates into the peer; a peer sends private duplicates of its own that the
    // broker pulls (and closes here remotely). Either way the caller keeps its handles.
    std::array<HANDLE, kMaxFdsPerMessage> sent{};
    std::size_t made = 0;
    HANDLE target = ::GetCurrentProcess();
    if (!fds.empty() && handleBroker_) {
        target = ensurePeerProcess(peerProcess_, socket_);
        if (!target)
            return fail(ErrorCode::PermissionDenied, "cannot open the ipc peer process for handle duplication");
    }
    auto undo = [&] {
        for (std::size_t i = 0; i < made; ++i)
            ::DuplicateHandle(target, sent[i], nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    };
    for (int fd : fds) {
        HANDLE dup = nullptr;
        if (fd == -1 || !::DuplicateHandle(::GetCurrentProcess(), LongToHandle(fd), target, &dup, 0, FALSE,
                                           DUPLICATE_SAME_ACCESS)) {
            undo();
            return fail(ErrorCode::InvalidArgument, "cannot duplicate handle for ipc message");
        }
        sent[made++] = dup;
    }

    std::vector<char> bytes(kFrameHeaderBytes + field);
    putU32(bytes.data(), makeFrameHeader(static_cast<std::uint32_t>(field), fds.size()));
    for (std::size_t i = 0; i < made; ++i)
        putU32(bytes.data() + kFrameHeaderBytes + i * kHandleWordBytes,
               static_cast<std::uint32_t>(HandleToLong(sent[i])));
    char* body = bytes.data() + kFrameHeaderBytes + made * kHandleWordBytes;
    if (message) {
        if (size && !message->SerializeToArray(body, static_cast<int>(size))) {
            undo();
            return fail(ErrorCode::Internal, "protobuf serialization failed");
        }
    } else if (size) {
        std::memcpy(body, payload->constData(), size);
    }
    const qint64 written = socket_->write(bytes.data(), static_cast<qint64>(bytes.size()));
    if (sensitive) {
        // Qt's own write buffer is not zeroised (ADR 0016: known gap of the QLocalSocket transport); ours is.
        platform::secureZero(bytes.data(), bytes.size());
        g_sensitiveWiped.fetch_add(bytes.size(), std::memory_order_relaxed);
    }
    if (written != static_cast<qint64>(bytes.size())) {
        undo();
        writeFailed_ = true;
        QMetaObject::invokeMethod(this, [this] { pump(true); }, Qt::QueuedConnection);
        return fail(ErrorCode::Unavailable, "ipc write failed");
    }
    pendingOutBytes_ = static_cast<std::size_t>(socket_->bytesToWrite());
    return {};
}

Status Connection::send(const google::protobuf::MessageLite& message) {
    return enqueue(&message, nullptr, {}, false);
}
Status Connection::sendPayload(const QByteArray& payload) {
    return enqueue(nullptr, &payload, {}, false);
}
Status Connection::sendWithFds(const google::protobuf::MessageLite& message, std::span<const int> fds) {
    return enqueue(&message, nullptr, fds, false);
}
Status Connection::sendSensitive(const google::protobuf::MessageLite& message, std::span<const int> fds) {
    return enqueue(&message, nullptr, fds, true);
}

bool Connection::writeSome() {
    if (!socket_)
        return false;
    pendingOutBytes_ = static_cast<std::size_t>(socket_->bytesToWrite());
    return !writeFailed_;
}

bool Connection::flush(int timeoutMs) {
    QElapsedTimer t;
    t.start();
    while (socket_ && socket_->bytesToWrite() > 0) {
        const int left = timeoutMs < 0 ? -1 : static_cast<int>(timeoutMs - t.elapsed());
        if (timeoutMs >= 0 && left <= 0)
            return false;
        if (!socket_->waitForBytesWritten(left))
            break;
    }
    pendingOutBytes_ = socket_ ? static_cast<std::size_t>(socket_->bytesToWrite()) : 0;
    if (!socket_ || writeFailed_ || pendingOutBytes_ > 0)
        return false;
    if (closing_)
        QMetaObject::invokeMethod(this, [this] { pump(false); }, Qt::QueuedConnection);
    return true;
}

// ─────────────────────────────────────────── receiving ───────────────────────────────────────────

Connection::ReadOutcome Connection::readSome(QString* violation) {
    if (!socket_)
        return ReadOutcome::Eof;
    while (socket_->bytesAvailable() > 0) {
        QByteArray chunk = socket_->read(64 * 1024);
        if (chunk.isEmpty())
            break;
        const Status fed = decoder_.feed(chunk);
        platform::secureZero(chunk.data(), static_cast<std::size_t>(chunk.size()));
        if (!fed) {
            *violation = QString::fromStdString(fed.error().message);
            return ReadOutcome::Violation;
        }
        while (decoder_.hasFrame()) {
            const std::size_t want = decoder_.nextFrameFdCount();
            QByteArray field = decoder_.takeFrame();
            if (static_cast<std::size_t>(field.size()) < want * kHandleWordBytes) {
                *violation = QStringLiteral("ipc frame declares more handles than it carries");
                return ReadOutcome::Violation;
            }
            ReceivedMessage m;
            for (std::size_t i = 0; i < want; ++i) {
                const auto value = static_cast<LONG>(getU32(field.constData() + i * kHandleWordBytes));
                HANDLE local = nullptr;
                bool ok;
                if (handleBroker_) {
                    // The value is the peer's: pull it out (and close it there).
                    HANDLE peer = ensurePeerProcess(peerProcess_, socket_);
                    ok = peer && ::DuplicateHandle(peer, LongToHandle(value), ::GetCurrentProcess(), &local, 0, FALSE,
                                                   DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE);
                } else {
                    // The broker already put it into this process.
                    DWORD flags = 0;
                    local = LongToHandle(value);
                    ok = value != -1 && ::GetHandleInformation(local, &flags);
                }
                if (!ok) {
                    m.fds.count_ = i;  // closes the ones already taken over
                    *violation = QStringLiteral("ipc frame carries a handle that cannot be taken over");
                    return ReadOutcome::Violation;
                }
                m.fds.fds_[i] = HandleToLong(local);
                m.fds.count_ = i + 1;
            }
            m.payload = want ? field.mid(static_cast<qsizetype>(want * kHandleWordBytes)) : std::move(field);
            inbox_.push_back(std::move(m));
        }
    }
    if (socket_->state() != QLocalSocket::ConnectedState)
        return ReadOutcome::Eof;
    return ReadOutcome::Again;
}

void Connection::pump(bool readable) {
    if (!socket_)
        return;
    QPointer<Connection> self(this);
    if (!readable) {
        pendingOutBytes_ = static_cast<std::size_t>(socket_->bytesToWrite());
        if (closing_ && pendingOutBytes_ == 0)
            handleClosed();
        return;
    }
    QString violation;
    const ReadOutcome outcome = readSome(&violation);
    if (outcome == ReadOutcome::Violation) {
        reject(violation);
        return;
    }
    dispatch();
    if (!self || !socket_)
        return;
    if (writeFailed_)
        handleClosed();
}

void Connection::scheduleDispatch() {
    if (dispatchScheduled_)
        return;
    dispatchScheduled_ = true;
    QMetaObject::invokeMethod(
        this,
        [this] {
            dispatchScheduled_ = false;
            dispatch();
        },
        Qt::QueuedConnection);
}

void Connection::dispatch() {
    if (blockingDepth_ > 0 || dispatching_)
        return;
    QPointer<Connection> self(this);
    dispatching_ = true;
    while (!inbox_.empty() && !rejected_ && blockingDepth_ == 0) {
        ReceivedMessage m = std::move(inbox_.front());
        inbox_.pop_front();
        currentFds_ = std::move(m.fds);
        emit messageReceived(m.payload);
        if (!self)
            return;
        currentFds_.closeAll();
    }
    dispatching_ = false;
    if (rejected_)
        inbox_.clear();
}

ReceivedFds Connection::takeReceivedFds() {
    return std::move(currentFds_);
}

Result<ReceivedMessage> Connection::waitForMessageWithFds(int timeoutMs) {
    QElapsedTimer t;
    t.start();
    QPointer<Connection> self(this);
    ++blockingDepth_;
    struct Guard {
        QPointer<Connection>& self;
        ~Guard() {
            if (!self)
                return;
            if (--self->blockingDepth_ == 0 && !self->inbox_.empty())
                self->scheduleDispatch();
        }
    } guard{self};
    for (;;) {
        if (!inbox_.empty() && !rejected_) {
            ReceivedMessage m = std::move(inbox_.front());
            inbox_.pop_front();
            return m;
        }
        if (rejected_)
            return fail(ErrorCode::ProtocolError, "ipc protocol error");
        if (!socket_)
            return fail(ErrorCode::Unavailable, "ipc connection closed");
        if (socket_->bytesAvailable() == 0) {
            const int left = timeoutMs < 0 ? -1 : static_cast<int>(timeoutMs - t.elapsed());
            if (timeoutMs >= 0 && left <= 0)
                return fail(ErrorCode::Timeout, "timed out waiting for ipc message");
            if (socket_->bytesToWrite() > 0)
                socket_->waitForBytesWritten(left < 0 ? 50 : std::min(left, 50));
            if (!socket_->waitForReadyRead(left < 0 ? -1 : std::min(left, 100))) {
                if (socket_ && socket_->state() != QLocalSocket::ConnectedState && socket_->bytesAvailable() == 0) {
                    handleClosed();
                    if (!self)
                        return fail(ErrorCode::Unavailable, "ipc connection closed");
                }
                continue;
            }
        }
        QString violation;
        if (readSome(&violation) == ReadOutcome::Violation) {
            reject(violation);
            if (!self)
                return fail(ErrorCode::ProtocolError, "ipc protocol error");
        }
    }
}

Result<QByteArray> Connection::waitForMessage(int timeoutMs) {
    auto m = waitForMessageWithFds(timeoutMs);
    if (!m)
        return std::unexpected(m.error());
    return std::move(m->payload);
}

// ──────────────────────────────────────────── closing ────────────────────────────────────────────

void Connection::reject(const QString& reason) {
    if (rejected_)
        return;
    rejected_ = true;
    log::warn("ipc", "connection_rejected", {{"reason", reason.toStdString()}});
    QPointer<Connection> self(this);
    emit protocolError(reason);
    if (!self)
        return;
    teardown();
    inbox_.clear();
    onDisconnected();
}

void Connection::close() {
    if (!socket_ || closing_)
        return;
    if (socket_->state() != QLocalSocket::ConnectedState) {
        socket_->disconnectFromServer();
        return;
    }
    closing_ = true;
    if (socket_->bytesToWrite() == 0)
        handleClosed();
    else
        socket_->disconnectFromServer();  // Qt writes the rest first, then disconnected() ends us
}

void Connection::abort() {
    disconnectEmitted_ = true;
    teardown();
    inbox_.clear();
}

void Connection::handleClosed() {
    teardown();
    onDisconnected();
}

void Connection::onDisconnected() {
    if (disconnectEmitted_)
        return;
    disconnectEmitted_ = true;
    emit disconnected();
}

}  // namespace remotewm::ipc
