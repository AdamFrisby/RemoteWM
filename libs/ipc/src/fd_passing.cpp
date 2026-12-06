#include "remotewm/ipc/fd_passing.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace remotewm::ipc {

namespace {
constexpr char kMarker = 'F';
constexpr int kMaxFdsAccepted = 8;  // room to detect (and close) unexpected extras
}  // namespace

Result<std::pair<int, int>> makeSocketPair() {
    int sv[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
        return fail(ErrorCode::IoError, "socketpair failed");
    return std::pair<int, int>{sv[0], sv[1]};
}

Status sendFd(int socketFd, int fdToSend) {
    if (socketFd < 0 || fdToSend < 0)
        return fail(ErrorCode::InvalidArgument, "invalid fd");
    char byte = kMarker;
    iovec iov{&byte, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
    std::memset(control, 0, sizeof(control));
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), &fdToSend, sizeof(int));
    for (;;) {
        const ssize_t n = ::sendmsg(socketFd, &msg, MSG_NOSIGNAL);
        if (n == 1)
            return {};
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd p{socketFd, POLLOUT, 0};
            if (::poll(&p, 1, 5000) <= 0)
                return fail(ErrorCode::Timeout, "fd send timed out");
            continue;
        }
        return fail(ErrorCode::IoError, "sendmsg(SCM_RIGHTS) failed");
    }
}

Result<int> recvFd(int socketFd, int timeoutMs) {
    if (socketFd < 0)
        return fail(ErrorCode::InvalidArgument, "invalid fd");
    for (;;) {
        pollfd p{socketFd, POLLIN, 0};
        const int pr = ::poll(&p, 1, timeoutMs);
        if (pr < 0 && errno == EINTR)
            continue;
        if (pr < 0)
            return fail(ErrorCode::IoError, "poll failed");
        if (pr == 0)
            return fail(ErrorCode::Timeout, "timed out waiting for fd");

        char byte = 0;
        iovec iov{&byte, 1};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * kMaxFdsAccepted)];
        std::memset(control, 0, sizeof(control));
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        const ssize_t n = ::recvmsg(socketFd, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n < 0)
            return fail(ErrorCode::IoError, "recvmsg failed");
        if (n == 0)
            return fail(ErrorCode::Unavailable, "peer closed before sending fd");

        int fds[kMaxFdsAccepted];
        int count = 0;
        for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
                continue;
            const std::size_t bytes = c->cmsg_len - CMSG_LEN(0);
            const int n_fds = static_cast<int>(bytes / sizeof(int));
            for (int i = 0; i < n_fds; ++i) {
                int fd = -1;
                std::memcpy(&fd, CMSG_DATA(c) + static_cast<std::size_t>(i) * sizeof(int), sizeof(int));
                if (count < kMaxFdsAccepted)
                    fds[count++] = fd;
                else
                    ::close(fd);
            }
        }
        const bool truncated = (msg.msg_flags & MSG_CTRUNC) != 0;
        if (count != 1 || truncated || byte != kMarker) {
            for (int i = 0; i < count; ++i)
                ::close(fds[i]);
            return fail(ErrorCode::ProtocolError, "expected exactly one passed fd");
        }
        return fds[0];
    }
}

Status setInheritable(int fd, bool inheritable) {
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0)
        return fail(ErrorCode::IoError, "fcntl(F_GETFD) failed");
    const int next = inheritable ? (flags & ~FD_CLOEXEC) : (flags | FD_CLOEXEC);
    if (::fcntl(fd, F_SETFD, next) != 0)
        return fail(ErrorCode::IoError, "fcntl(F_SETFD) failed");
    return {};
}

}  // namespace remotewm::ipc
