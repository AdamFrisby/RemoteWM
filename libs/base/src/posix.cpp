#include "remotewm/base/posix.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>

#ifdef __linux__
#include <sys/eventfd.h>
#include <sys/random.h>
#endif

namespace remotewm::posix {

// ------------------------------------------------------------------------------------------ portable ----
namespace portable {
namespace {
// Close-on-exec, optionally non-blocking, and (where the system has it) no SIGPIPE on writes to a dead peer.
int finish(int fd, int flags, bool isSocket) noexcept {
    if (fd < 0)
        return fd;
    bool ok = ::fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
    if (ok && (flags & kNonblock)) {
        const int fl = ::fcntl(fd, F_GETFL);
        ok = fl >= 0 && ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
    }
#ifdef SO_NOSIGPIPE
    if (ok && isSocket) {
        int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#else
    (void)isSocket;
#endif
    if (!ok) {
        const int err = errno;
        ::close(fd);
        errno = err;
        return -1;
    }
    return fd;
}
}  // namespace

int socket(int domain, int type, int protocol, int flags) noexcept {
    return finish(::socket(domain, type, protocol), flags, true);
}
int accept(int listenFd, sockaddr* addr, socklen_t* len, int flags) noexcept {
    return finish(::accept(listenFd, addr, len), flags, true);
}
int socketpair(int domain, int type, int protocol, int sv[2]) noexcept {
    if (::socketpair(domain, type, protocol, sv) != 0)
        return -1;
    if (finish(sv[0], 0, true) < 0) {
        ::close(sv[1]);
        return -1;
    }
    if (finish(sv[1], 0, true) < 0) {
        ::close(sv[0]);
        return -1;
    }
    return 0;
}
int pipe(int fds[2], int flags) noexcept {
    if (::pipe(fds) != 0)
        return -1;
    if (finish(fds[0], flags, false) < 0) {
        ::close(fds[1]);
        return -1;
    }
    if (finish(fds[1], flags, false) < 0) {
        ::close(fds[0]);
        return -1;
    }
    return 0;
}
bool randomBytes(void* buf, std::size_t len) noexcept {
    ::arc4random_buf(buf, len);  // macOS / BSD; glibc >= 2.36 (backed by getrandom); cannot fail
    return true;
}
bool openWake(WakeFd& w) noexcept {
    int fds[2];
    if (pipe(fds, kNonblock) != 0)
        return false;
    w.readFd = fds[0];
    w.writeFd = fds[1];
    return true;
}
void signalWake(const WakeFd& w) noexcept {
    const char one = 1;
    if (w.writeFd >= 0)
        (void)!::write(w.writeFd, &one, 1);  // a full pipe is already readable: EAGAIN is fine
}
void drainWake(const WakeFd& w) noexcept {
    char buf[64];
    if (w.readFd >= 0)
        while (::read(w.readFd, buf, sizeof buf) > 0) {
        }
}
}  // namespace portable

// ------------------------------------------------------------------------------------------- public ----
#ifdef __linux__
int socket(int domain, int type, int protocol, int flags) noexcept {
    return ::socket(domain, type | SOCK_CLOEXEC | ((flags & kNonblock) ? SOCK_NONBLOCK : 0), protocol);
}
int accept(int listenFd, sockaddr* addr, socklen_t* len, int flags) noexcept {
    return ::accept4(listenFd, addr, len, SOCK_CLOEXEC | ((flags & kNonblock) ? SOCK_NONBLOCK : 0));
}
int socketpair(int domain, int type, int protocol, int sv[2]) noexcept {
    return ::socketpair(domain, type | SOCK_CLOEXEC, protocol, sv);
}
int pipe(int fds[2], int flags) noexcept {
    return ::pipe2(fds, O_CLOEXEC | ((flags & kNonblock) ? O_NONBLOCK : 0));
}
bool randomBytes(void* buf, std::size_t len) noexcept {
    auto* p = static_cast<unsigned char*>(buf);
    while (len > 0) {
        const ssize_t n = ::getrandom(p, len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        p += n;
        len -= static_cast<std::size_t>(n);
    }
    return true;
}
bool openWake(WakeFd& w) noexcept {
    w.readFd = w.writeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    return w.readFd >= 0;
}
void signalWake(const WakeFd& w) noexcept {
    const std::uint64_t one = 1;
    if (w.writeFd >= 0)
        (void)!::write(w.writeFd, &one, sizeof one);
}
void drainWake(const WakeFd& w) noexcept {
    std::uint64_t v;
    if (w.readFd >= 0)
        (void)!::read(w.readFd, &v, sizeof v);
}
#else
int socket(int domain, int type, int protocol, int flags) noexcept {
    return portable::socket(domain, type, protocol, flags);
}
int accept(int listenFd, sockaddr* addr, socklen_t* len, int flags) noexcept {
    return portable::accept(listenFd, addr, len, flags);
}
int socketpair(int domain, int type, int protocol, int sv[2]) noexcept {
    return portable::socketpair(domain, type, protocol, sv);
}
int pipe(int fds[2], int flags) noexcept {
    return portable::pipe(fds, flags);
}
bool randomBytes(void* buf, std::size_t len) noexcept {
    return portable::randomBytes(buf, len);
}
bool openWake(WakeFd& w) noexcept {
    return portable::openWake(w);
}
void signalWake(const WakeFd& w) noexcept {
    portable::signalWake(w);
}
void drainWake(const WakeFd& w) noexcept {
    portable::drainWake(w);
}
#endif

void closeWake(WakeFd& w) noexcept {
    if (w.writeFd >= 0 && w.writeFd != w.readFd)
        ::close(w.writeFd);
    if (w.readFd >= 0)
        ::close(w.readFd);
    w.readFd = w.writeFd = -1;
}

}  // namespace remotewm::posix
