// Small POSIX helpers for the calls that differ between Linux and other POSIX systems (macOS): close-on-exec /
// non-blocking sockets and pipes without SOCK_CLOEXEC / accept4 / pipe2, a wake-up descriptor without eventfd,
// random bytes without getrandom, and sends that never raise SIGPIPE. On Linux they are the native calls; the
// portable versions (namespace `portable`, plain POSIX + arc4random_buf) are what other systems use and are
// compiled and unit-tested on Linux too. On Windows (ADR 0016) socket / accept / socketpair / randomBytes and the wake
// descriptor exist too (Winsock, non-inheritable handles, a loopback TCP pair, BCryptGenRandom); pipe() does not.
#pragma once
#include <sys/types.h>

#include <cstddef>

#include "remotewm/base/net.h"

namespace remotewm::posix {

// Flags for ::send / ::sendto / ::sendmsg: MSG_NOSIGNAL where it exists. Elsewhere 0, and every socket created
// by the helpers below carries SO_NOSIGPIPE instead.
#ifdef MSG_NOSIGNAL
inline constexpr int kSendNoSignal = MSG_NOSIGNAL;
#else
inline constexpr int kSendNoSignal = 0;
#endif

inline constexpr int kNonblock = 1;  // `flags` bit; close-on-exec is always set

// All return -1 with errno set on failure, like the calls they wrap. Every descriptor is close-on-exec.
int socket(int domain, int type, int protocol, int flags = 0) noexcept;
int accept(int listenFd, sockaddr* addr, net::SockLen* len, int flags = 0) noexcept;
// Windows: AF_INET loopback TCP pair whatever `domain` says (AF_UNIX has no socketpair there).
int socketpair(int domain, int type, int protocol, int sv[2]) noexcept;
#ifndef _WIN32
int pipe(int fds[2], int flags = 0) noexcept;
#endif

// Fills `len` bytes from the system CSPRNG (getrandom on Linux, arc4random_buf elsewhere).
bool randomBytes(void* buf, std::size_t len) noexcept;

// A wake-up descriptor: readFd polls readable after signalWake() until drainWake(). An eventfd on Linux
// (readFd == writeFd), a non-blocking pipe elsewhere. signalWake() is async-signal-safe and thread-safe.
struct WakeFd {
    int readFd = -1;
    int writeFd = -1;
    bool valid() const noexcept { return readFd >= 0; }
};
bool openWake(WakeFd& w) noexcept;
void signalWake(const WakeFd& w) noexcept;
void drainWake(const WakeFd& w) noexcept;
void closeWake(WakeFd& w) noexcept;

#ifndef _WIN32
// The non-Linux implementations, for tests on Linux.
namespace portable {
int socket(int domain, int type, int protocol, int flags = 0) noexcept;
int accept(int listenFd, sockaddr* addr, socklen_t* len, int flags = 0) noexcept;
int socketpair(int domain, int type, int protocol, int sv[2]) noexcept;
int pipe(int fds[2], int flags = 0) noexcept;
bool randomBytes(void* buf, std::size_t len) noexcept;
bool openWake(WakeFd& w) noexcept;
void signalWake(const WakeFd& w) noexcept;
void drainWake(const WakeFd& w) noexcept;
}  // namespace portable
#endif

}  // namespace remotewm::posix
