/* Darwin shim for Linux-only POSIX extensions used by the PORTABLE modules remotewm-host builds on (libs/seamless
 * AgentClient, apps/companion TLS + client, hosts/remotewm-host/common, libs/wol, libs/projection). Force-included into
 * every C++ translation unit by hosts/remotewm-host/macos/build.sh (CMAKE_CXX_FLAGS "-include ..."), never into
 * Objective-C++ and never on Linux / Windows.
 *
 * STOPGAP: those modules belong to other streams. The proper fix is to make them portable at the call sites
 * (fcntl(FD_CLOEXEC/O_NONBLOCK) after socket()/accept(), SO_NOSIGPIPE, a pipe or kqueue EVFILT_USER instead of
 * eventfd, arc4random_buf / getentropy instead of getrandom); see hosts/remotewm-host/macos/README.md "Needed elsewhere".
 * When they are, delete this directory and the flags in build.sh.
 *
 *   SOCK_CLOEXEC / SOCK_NONBLOCK  flag bits stripped by wrappers around socket() / socketpair() and applied with
 *                                 fcntl; every wrapped socket also gets SO_NOSIGPIPE (Darwin's per-socket answer
 *                                 to MSG_NOSIGNAL)
 *   MSG_NOSIGNAL                  0 when the SDK lacks it (SO_NOSIGPIPE above covers it)
 *   accept4, pipe2, getrandom     inline equivalents
 *   eventfd                       include/sys/eventfd.h
 */
#ifndef REMOTEWM_DARWIN_POSIX_SHIM_H
#define REMOTEWM_DARWIN_POSIX_SHIM_H
#if defined(__APPLE__) && defined(__cplusplus)
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0x10000000
#endif
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 0x20000000
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static inline int remotewm_shim_apply(int fd, int flags) {
    if (fd < 0) return fd;
    if (flags & SOCK_CLOEXEC) (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (flags & SOCK_NONBLOCK) (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    return fd;
}
static inline int remotewm_shim_socket(int domain, int type, int protocol) {
    return remotewm_shim_apply(socket(domain, type & ~(SOCK_CLOEXEC | SOCK_NONBLOCK), protocol), type);
}
static inline int remotewm_shim_socketpair(int domain, int type, int protocol, int sv[2]) {
    const int rc = socketpair(domain, type & ~(SOCK_CLOEXEC | SOCK_NONBLOCK), protocol, sv);
    if (rc == 0) {
        remotewm_shim_apply(sv[0], type);
        remotewm_shim_apply(sv[1], type);
    }
    return rc;
}
static inline int accept4(int fd, struct sockaddr* addr, socklen_t* len, int flags) {
    return remotewm_shim_apply(accept(fd, addr, len), flags);
}
static inline int pipe2(int fds[2], int flags) {
    if (pipe(fds) != 0) return -1;
    for (int i = 0; i < 2; ++i) {
        if (flags & O_CLOEXEC) (void)fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        if (flags & O_NONBLOCK) (void)fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK);
    }
    return 0;
}
static inline ssize_t getrandom(void* buf, size_t len, unsigned int flags) {
    (void)flags;
    arc4random_buf(buf, len);
    return (ssize_t)len;
}
/* Function-like macros: only `socket(` / `socketpair(` calls are renamed (members such as WaitSocket::socket are
 * not followed by a parenthesis). Defined after the wrappers so these call the real functions. */
#define socket(d, t, p) remotewm_shim_socket(d, t, p)
#define socketpair(d, t, p, sv) remotewm_shim_socketpair(d, t, p, sv)
#endif
#endif
