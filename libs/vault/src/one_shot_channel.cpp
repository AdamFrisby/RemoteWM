#include "remotewm/vault/one_shot_channel.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>

namespace remotewm::vault {
namespace {
constexpr std::uint8_t kFrameMagic[4] = {'R', 'W', 'M', '1'};
using Clock = std::chrono::steady_clock;

Status waitFor(int fd, short events, Clock::time_point deadline) {
    for (;;) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0)
            return fail(ErrorCode::Timeout, "one-shot channel timed out");
        struct pollfd p{fd, events, 0};
        int r = ::poll(&p, 1, static_cast<int>(std::min<long long>(left, 60000)));
        if (r > 0)
            return {};
        if (r < 0 && errno != EINTR)
            return fail(ErrorCode::IoError, "poll failed");
    }
}

Status writeAll(int fd, const std::uint8_t* p, std::size_t n, Clock::time_point deadline) {
    while (n) {
        if (auto st = waitFor(fd, POLLOUT, deadline); !st)
            return st;
        ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return fail(ErrorCode::Unavailable, "one-shot channel peer closed");
        }
        p += w;
        n -= static_cast<std::size_t>(w);
    }
    return {};
}

// Reads exactly n bytes; Ok(false) means clean EOF before the first byte.
Result<bool> readExact(int fd, std::uint8_t* p, std::size_t n, Clock::time_point deadline) {
    std::size_t got = 0;
    while (got < n) {
        if (auto st = waitFor(fd, POLLIN, deadline); !st)
            return std::unexpected(st.error());
        ssize_t r = ::recv(fd, p + got, n - got, MSG_DONTWAIT);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return fail(ErrorCode::IoError, "one-shot channel read failed");
        }
        if (r == 0) {
            if (got == 0)
                return false;
            return fail(ErrorCode::ProtocolError, "one-shot channel truncated");
        }
        got += static_cast<std::size_t>(r);
    }
    return true;
}
}  // namespace

void UniqueFd::reset(int fd) noexcept {
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = fd;
}

Result<OneShotChannel> createOneShotChannel() {
    int sv[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        return fail(ErrorCode::IoError, "socketpair failed");
    }
    OneShotChannel ch;
    ch.brokerEnd.reset(sv[0]);
    ch.workerEnd.reset(sv[1]);
    // One direction only: broker never reads, worker never writes.
    ::shutdown(sv[0], SHUT_RD);
    ::shutdown(sv[1], SHUT_WR);
    return ch;
}

Status allowInherit(const UniqueFd& fd) {
    int flags = ::fcntl(fd.get(), F_GETFD);
    if (flags < 0 || ::fcntl(fd.get(), F_SETFD, flags & ~FD_CLOEXEC) != 0) {
        return fail(ErrorCode::IoError, "fcntl failed");
    }
    return {};
}

Status deliverSecret(UniqueFd brokerEnd, const SecureBuffer& secret, std::chrono::milliseconds timeout) {
    if (!brokerEnd.valid())
        return fail(ErrorCode::InvalidArgument, "channel already consumed");
    if (secret.size() > kMaxOneShotSecretBytes)
        return fail(ErrorCode::ResourceExhausted, "secret too large");
    struct ucred cred{};
    socklen_t len = sizeof cred;
    if (::getsockopt(brokerEnd.get(), SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.uid != ::geteuid()) {
        return fail(ErrorCode::PermissionDenied, "one-shot channel peer identity check failed");
    }
    const auto deadline = Clock::now() + timeout;
    std::uint8_t header[8];
    std::memcpy(header, kFrameMagic, 4);
    const auto n = static_cast<std::uint32_t>(secret.size());
    for (int i = 0; i < 4; ++i)
        header[4 + i] = static_cast<std::uint8_t>(n >> (8 * i));
    if (auto st = writeAll(brokerEnd.get(), header, sizeof header, deadline); !st)
        return st;
    if (auto st = writeAll(brokerEnd.get(), secret.data(), secret.size(), deadline); !st)
        return st;
    ::shutdown(brokerEnd.get(), SHUT_WR);
    brokerEnd.reset();
    return {};
}

Result<SecureBuffer> receiveSecret(UniqueFd workerEnd, std::size_t maxBytes, std::chrono::milliseconds timeout) {
    if (!workerEnd.valid())
        return fail(ErrorCode::InvalidArgument, "channel already consumed");
    const auto deadline = Clock::now() + timeout;
    std::uint8_t header[8];
    auto h = readExact(workerEnd.get(), header, sizeof header, deadline);
    if (!h)
        return std::unexpected(h.error());
    if (!*h)
        return fail(ErrorCode::Unavailable, "one-shot channel closed without a secret (already consumed?)");
    if (std::memcmp(header, kFrameMagic, 4) != 0)
        return fail(ErrorCode::ProtocolError, "one-shot frame magic");
    std::uint32_t n = 0;
    for (int i = 0; i < 4; ++i)
        n |= static_cast<std::uint32_t>(header[4 + i]) << (8 * i);
    if (n > maxBytes || n > kMaxOneShotSecretBytes)
        return fail(ErrorCode::ResourceExhausted, "one-shot secret too large");
    auto buf = SecureBuffer::allocate(n);
    if (!buf)
        return buf;
    if (n) {
        auto r = readExact(workerEnd.get(), buf->data(), n, deadline);
        if (!r)
            return std::unexpected(r.error());
        if (!*r)
            return fail(ErrorCode::ProtocolError, "one-shot channel truncated");
    }
    std::uint8_t extra = 0;
    auto tail = readExact(workerEnd.get(), &extra, 1, deadline);
    if (!tail)
        return std::unexpected(tail.error());
    if (*tail)
        return fail(ErrorCode::ProtocolError, "one-shot channel carried more than one secret");
    workerEnd.reset();
    return buf;
}

Result<SecureBuffer> receiveCredentialOneShot(int fd, std::chrono::milliseconds timeout) {
    UniqueFd owned(fd);  // closed on every path below
    if (fd < 0)
        return fail(ErrorCode::InvalidArgument, "no credential descriptor");
    struct stat st{};
    int type = 0;
    socklen_t len = sizeof type;
    struct sockaddr_storage addr{};
    socklen_t addrLen = sizeof addr;
    if (::fstat(fd, &st) != 0 || !S_ISSOCK(st.st_mode) || ::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 ||
        type != SOCK_STREAM || ::getsockname(fd, reinterpret_cast<struct sockaddr*>(&addr), &addrLen) != 0 ||
        addr.ss_family != AF_UNIX) {
        return fail(ErrorCode::ProtocolError, "credential descriptor is not a one-shot channel");
    }
    struct ucred cred{};
    len = sizeof cred;
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.uid != ::geteuid()) {
        return fail(ErrorCode::PermissionDenied, "one-shot channel peer identity check failed");
    }
    // Never leak the descriptor into children, whatever the sender did.
    if (int flags = ::fcntl(fd, F_GETFD); flags >= 0)
        ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    return receiveSecret(std::move(owned), kMaxCredentialOneShotBytes, timeout);
}

}  // namespace remotewm::vault
