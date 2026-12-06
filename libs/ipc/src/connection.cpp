#include "remotewm/ipc/connection.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <QAbstractEventDispatcher>
#include <QElapsedTimer>
#include <QPointer>
#include <atomic>
#include <cerrno>
#include <cstring>

#include "remotewm/base/log.h"

namespace remotewm::ipc {

namespace {

constexpr std::size_t kReadChunk = 64 * 1024;
constexpr int kMaxReadsPerWakeup = 16;  // fairness: do not starve other sockets under a flood

std::atomic<std::uint64_t> g_sensitiveWiped{0};

void wipe(void* p, std::size_t n) noexcept {
    if (p && n)
        ::explicit_bzero(p, n);
}

void putU32(char* p, std::uint32_t v) {
    p[0] = static_cast<char>(v & 0xff);
    p[1] = static_cast<char>((v >> 8) & 0xff);
    p[2] = static_cast<char>((v >> 16) & 0xff);
    p[3] = static_cast<char>((v >> 24) & 0xff);
}

}  // namespace

Result<PeerCredentials> peerCredentialsOf(int socketFd) {
    if (socketFd < 0)
        return fail(ErrorCode::Unavailable, "socket not connected");
    ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(socketFd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred))
        return fail(ErrorCode::IoError, "SO_PEERCRED failed");
    if (cred.pid <= 0 && cred.uid == static_cast<uid_t>(-1))
        return fail(ErrorCode::Unavailable, "peer credentials not available");
    return PeerCredentials{static_cast<std::uint32_t>(cred.uid), static_cast<std::uint32_t>(cred.gid),
                           static_cast<std::int32_t>(cred.pid)};
}

void ReceivedFds::closeAll() noexcept {
    for (std::size_t i = 0; i < count_; ++i) {
        if (fds_[i] >= 0)
            ::close(fds_[i]);
        fds_[i] = -1;
    }
    count_ = 0;
}

// ─────────────────────────────────────────── OutFrame ───────────────────────────────────────────

Connection::OutFrame::OutFrame(OutFrame&& o) noexcept
    : bytes(std::move(o.bytes)), offset(o.offset), fds(o.fds), fdCount(o.fdCount), sensitive(o.sensitive) {
    o.bytes.clear();  // moved-from vector owns nothing; make that explicit for the destructor
    o.fds.fill(-1);
    o.fdCount = 0;
    o.sensitive = false;
}

Connection::OutFrame::~OutFrame() {
    closeFds();
    if (sensitive && !bytes.empty()) {
        wipe(bytes.data(), bytes.size());
        g_sensitiveWiped.fetch_add(bytes.size(), std::memory_order_relaxed);
    }
}

std::uint64_t Connection::sensitiveBytesWiped() noexcept {
    return g_sensitiveWiped.load(std::memory_order_relaxed);
}

void Connection::OutFrame::closeFds() noexcept {
    for (std::size_t i = 0; i < fdCount; ++i) {
        if (fds[i] >= 0)
            ::close(fds[i]);
        fds[i] = -1;
    }
    fdCount = 0;
}

// ────────────────────────────────────────── lifecycle ───────────────────────────────────────────

Connection::Connection(QLocalSocket* socket, QObject* parent) : QObject(parent), socket_(socket) {
    socket_->setParent(this);
    if (socket_->state() == QLocalSocket::ConnectedState) {
        takeOver();
        return;
    }
    connect(socket_, &QLocalSocket::connected, this, &Connection::takeOver);
    connect(socket_, &QLocalSocket::disconnected, this, &Connection::onDisconnected);
    connect(socket_, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
        if (socket_ && socket_->state() == QLocalSocket::UnconnectedState)
            onDisconnected();
    });
}

Connection::~Connection() {
    teardown();
}

// Replaces the QLocalSocket by our own descriptor. Runs before Qt had a chance to read from the
// socket (construction with a connected socket, or directly inside its connected() signal).
void Connection::takeOver() {
    if (fd_ >= 0 || !socket_)
        return;
    QLocalSocket* s = socket_;
    const int own = ::fcntl(static_cast<int>(s->socketDescriptor()), F_DUPFD_CLOEXEC, 0);
    // Defensive: bytes Qt may already have pulled into its buffer (any descriptors attached to
    // them are gone, which the fd accounting below reports as a protocol violation if it matters).
    const QByteArray early = s->bytesAvailable() > 0 ? s->readAll() : QByteArray();
    s->disconnect(this);
    socket_ = nullptr;
    s->abort();  // closes Qt's descriptor only; the connection lives on through `own`
    s->deleteLater();
    if (own < 0) {
        log::warn("ipc", "connection_dup_failed", {{"errno", errno}});
        QMetaObject::invokeMethod(this, &Connection::onDisconnected, Qt::QueuedConnection);
        return;
    }
    const int fl = ::fcntl(own, F_GETFL);
    if (fl >= 0)
        ::fcntl(own, F_SETFL, fl | O_NONBLOCK);
    fd_ = own;
    ensureNotifiers();
    // Thread without an event dispatcher yet (blocking-only use, e.g. a plain std::thread): the
    // blocking API works through poll(); notifiers are created once an event loop runs.
    if (!readNotifier_)
        QMetaObject::invokeMethod(this, &Connection::ensureNotifiers, Qt::QueuedConnection);
    if (!early.isEmpty()) {
        if (auto st = decoder_.feed(early); !st) {
            const QString reason = QString::fromStdString(st.error().message);
            QMetaObject::invokeMethod(this, [this, reason] { reject(reason); }, Qt::QueuedConnection);
            return;
        }
        while (decoder_.hasFrame()) {
            ReceivedMessage m;
            m.payload = decoder_.takeFrame();
            inbox_.push_back(std::move(m));
        }
        scheduleDispatch();
    }
}

void Connection::ensureNotifiers() {
    if (fd_ < 0 || readNotifier_ || !QAbstractEventDispatcher::instance(thread()))
        return;
    readNotifier_ = new QSocketNotifier(fd_, QSocketNotifier::Read, this);
    writeNotifier_ = new QSocketNotifier(fd_, QSocketNotifier::Write, this);
    writeNotifier_->setEnabled(!out_.empty());
    connect(readNotifier_, &QSocketNotifier::activated, this, [this] { pump(true); });
    connect(writeNotifier_, &QSocketNotifier::activated, this, [this] { pump(false); });
}

void Connection::teardown() noexcept {
    if (readNotifier_) {
        readNotifier_->setEnabled(false);
        readNotifier_->deleteLater();
        readNotifier_ = nullptr;
    }
    if (writeNotifier_) {
        writeNotifier_->setEnabled(false);
        writeNotifier_->deleteLater();
        writeNotifier_ = nullptr;
    }
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = -1;
    out_.clear();  // closes queued descriptors, wipes sensitive frames
    pendingOutBytes_ = 0;
    for (int fd : rxFds_)
        ::close(fd);
    rxFds_.clear();
}

void Connection::setMaxMessageBytes(std::uint32_t maxBytes) {
    decoder_.setMaxMessageBytes(maxBytes);
}

bool Connection::isOpen() const {
    return fd_ >= 0 && !rejected_ && !closing_ && !writeFailed_;
}

int Connection::socketDescriptor() const {
    return fd_;
}

Result<PeerCredentials> Connection::peerCredentials() const {
    return peerCredentialsOf(fd_);
}

bool Connection::peerIsSameUser() const {
    const auto cred = peerCredentials();
    return cred && cred->uid == static_cast<std::uint32_t>(::getuid());
}

// ──────────────────────────────────────────── sending ────────────────────────────────────────────

Status Connection::enqueue(const google::protobuf::MessageLite* message, const QByteArray* payload,
                           std::span<const int> fds, bool sensitive) {
    if (!isOpen())
        return fail(ErrorCode::Unavailable, "ipc connection closed");
    if (fds.size() > kMaxFdsPerMessage)
        return fail(ErrorCode::InvalidArgument, "too many file descriptors for one ipc message");
    const std::size_t size = message ? message->ByteSizeLong() : static_cast<std::size_t>(payload->size());
    if (size > decoder_.maxMessageBytes() || size > kMaxFrameBytes)
        return fail(ErrorCode::ResourceExhausted, "ipc message exceeds maximum size");

    OutFrame frame;
    frame.sensitive = sensitive;
    for (int fd : fds) {
        const int d = fd >= 0 ? ::fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
        if (d < 0) {
            const int err = fd >= 0 ? errno : EBADF;
            return fail(err == EMFILE || err == ENFILE ? ErrorCode::ResourceExhausted : ErrorCode::InvalidArgument,
                        "cannot duplicate file descriptor for ipc message");  // ~OutFrame closes earlier dups
        }
        frame.fds[frame.fdCount++] = d;
    }
    frame.bytes.resize(kFrameHeaderBytes + size);
    putU32(frame.bytes.data(), makeFrameHeader(static_cast<std::uint32_t>(size), fds.size()));
    if (message) {
        if (size && !message->SerializeToArray(frame.bytes.data() + kFrameHeaderBytes, static_cast<int>(size)))
            return fail(ErrorCode::Internal, "protobuf serialization failed");
    } else if (size) {
        std::memcpy(frame.bytes.data() + kFrameHeaderBytes, payload->constData(), size);
    }

    pendingOutBytes_ += frame.bytes.size();
    const bool wasIdle = out_.empty();
    out_.push_back(std::move(frame));
    if (wasIdle && !writeSome()) {
        // Hard error (peer gone). Report it like any later failure: asynchronously, after draining
        // what the peer may still have sent us.
        QMetaObject::invokeMethod(this, [this] { pump(true); }, Qt::QueuedConnection);
    }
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
    while (fd_ >= 0 && !out_.empty()) {
        OutFrame& f = out_.front();
        iovec iov{f.bytes.data() + f.offset, f.bytes.size() - f.offset};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * kMaxFdsPerMessage)];
        const bool withFds = f.offset == 0 && f.fdCount > 0;
        if (withFds) {
            std::memset(control, 0, sizeof(control));
            msg.msg_control = control;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * f.fdCount);
            cmsghdr* c = CMSG_FIRSTHDR(&msg);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int) * f.fdCount);
            std::memcpy(CMSG_DATA(c), f.fds.data(), sizeof(int) * f.fdCount);
        }
        const ssize_t n = ::sendmsg(fd_, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (writeNotifier_)
                    writeNotifier_->setEnabled(true);
                return true;
            }
            log::warn("ipc", "write_failed", {{"errno", errno}});
            writeFailed_ = true;
            out_.clear();
            pendingOutBytes_ = 0;
            if (writeNotifier_)
                writeNotifier_->setEnabled(false);
            return false;
        }
        // Any accepted byte carried the descriptors with it (they ride on the first byte).
        if (withFds && n > 0)
            f.closeFds();
        f.offset += static_cast<std::size_t>(n);
        pendingOutBytes_ -= static_cast<std::size_t>(n);
        if (f.offset == f.bytes.size())
            out_.pop_front();  // wipes sensitive frames
    }
    if (writeNotifier_)
        writeNotifier_->setEnabled(false);
    return true;
}

bool Connection::flush(int timeoutMs) {
    QElapsedTimer t;
    t.start();
    while (!out_.empty()) {
        if (fd_ < 0)
            return false;
        const int left = timeoutMs < 0 ? -1 : static_cast<int>(timeoutMs - t.elapsed());
        if (timeoutMs >= 0 && left <= 0)
            return false;
        pollfd p{fd_, POLLOUT, 0};
        const int pr = ::poll(&p, 1, left);
        if (pr < 0 && errno != EINTR)
            return false;
        if (pr <= 0)
            continue;
        if (!writeSome()) {
            QMetaObject::invokeMethod(this, [this] { pump(true); }, Qt::QueuedConnection);
            return false;
        }
    }
    if (fd_ < 0 || writeFailed_)
        return false;
    if (closing_)
        QMetaObject::invokeMethod(this, [this] { pump(false); }, Qt::QueuedConnection);
    return true;
}

// ─────────────────────────────────────────── receiving ───────────────────────────────────────────

Connection::ReadOutcome Connection::readSome(QString* violation) {
    char buf[kReadChunk];
    for (int round = 0; round < kMaxReadsPerWakeup && fd_ >= 0; ++round) {
        iovec iov{buf, sizeof(buf)};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * kMaxFdsPerMessage)];
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        const ssize_t n = ::recvmsg(fd_, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR) {
                --round;
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return ReadOutcome::Again;
            return ReadOutcome::Eof;  // ECONNRESET etc.: the stream is over
        }
        // Collect descriptors first: they belong to a frame starting within these bytes.
        for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0))
                continue;
            const std::size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (std::size_t i = 0; i < count; ++i) {
                int fd = -1;
                std::memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
                if (fd >= 0)
                    rxFds_.push_back(fd);
            }
        }
        if (msg.msg_flags & MSG_CTRUNC) {
            *violation = QStringLiteral("too many file descriptors in one ipc message");
            return ReadOutcome::Violation;
        }
        if (n == 0)
            return ReadOutcome::Eof;

        const Status fed = decoder_.feed(buf, static_cast<std::size_t>(n));
        ::explicit_bzero(buf, static_cast<std::size_t>(n));  // may have held a secret-bearing frame
        if (!fed) {
            *violation = QString::fromStdString(fed.error().message);
            return ReadOutcome::Violation;
        }
        while (decoder_.hasFrame()) {
            const std::size_t want = decoder_.nextFrameFdCount();
            if (rxFds_.size() < want) {
                *violation = QStringLiteral("ipc frame declares file descriptors that were not received");
                return ReadOutcome::Violation;
            }
            ReceivedMessage m;
            for (std::size_t i = 0; i < want; ++i) {
                m.fds.fds_[i] = rxFds_.front();
                rxFds_.pop_front();
            }
            m.fds.count_ = want;
            m.payload = decoder_.takeFrame();
            inbox_.push_back(std::move(m));
        }
        // Whatever is left may only belong to the frame currently being received.
        const std::size_t allowed = decoder_.partialFdAllowance();
        const bool headerKnown = decoder_.partialBytes() >= kFrameHeaderBytes;
        if (rxFds_.size() > allowed || (headerKnown && rxFds_.size() != allowed)) {
            *violation = QStringLiteral("file descriptors received outside an ipc frame that declares them");
            return ReadOutcome::Violation;
        }
    }
    return ReadOutcome::Again;
}

void Connection::pump(bool readable) {
    if (fd_ < 0)
        return;
    QPointer<Connection> self(this);
    if (!readable) {
        if (!writeSome()) {
            readable = true;  // drain what the peer sent, then report the close
        } else if (closing_ && out_.empty()) {
            handleClosed();
            return;
        } else {
            return;
        }
    }
    QString violation;
    const ReadOutcome outcome = readSome(&violation);
    if (outcome == ReadOutcome::Violation) {
        reject(violation);
        return;
    }
    dispatch();
    if (!self || fd_ < 0)
        return;
    if (outcome == ReadOutcome::Eof || writeFailed_)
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
        currentFds_.closeAll();  // unclaimed descriptors do not outlive their message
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
        if (fd_ < 0)
            return fail(ErrorCode::Unavailable, "ipc connection closed");
        const int left = timeoutMs < 0 ? -1 : static_cast<int>(timeoutMs - t.elapsed());
        if (timeoutMs >= 0 && left <= 0)
            return fail(ErrorCode::Timeout, "timed out waiting for ipc message");
        pollfd p{fd_, static_cast<short>(POLLIN | (out_.empty() ? 0 : POLLOUT)), 0};
        const int pr = ::poll(&p, 1, left);
        if (pr < 0 && errno != EINTR)
            return fail(ErrorCode::IoError, "poll failed");
        if (pr <= 0)
            continue;
        bool over = false;
        if ((p.revents & POLLOUT) && !writeSome())
            over = true;
        if ((p.revents & (POLLIN | POLLHUP | POLLERR)) || over) {
            QString violation;
            const ReadOutcome outcome = readSome(&violation);
            if (outcome == ReadOutcome::Violation) {
                reject(violation);
                if (!self)
                    return fail(ErrorCode::ProtocolError, "ipc protocol error");
                continue;
            }
            if (outcome == ReadOutcome::Eof || over) {
                handleClosed();
                if (!self)
                    return fail(ErrorCode::Unavailable, "ipc connection closed");
            }
        }
    }
}

Result<QByteArray> Connection::waitForMessage(int timeoutMs) {
    auto m = waitForMessageWithFds(timeoutMs);
    if (!m)
        return std::unexpected(m.error());
    return std::move(m->payload);  // m->fds closed here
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
    if (socket_)
        socket_->abort();
    teardown();
    inbox_.clear();
    onDisconnected();
}

void Connection::close() {
    if (socket_) {  // never got connected
        socket_->disconnectFromServer();
        return;
    }
    if (fd_ < 0 || closing_)
        return;
    closing_ = true;
    if (out_.empty() || !writeSome() || out_.empty())
        handleClosed();
    // otherwise the write notifier finishes the job (pump(false))
}

void Connection::abort() {
    if (socket_) {
        socket_->disconnect(this);
        socket_->abort();
    }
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
