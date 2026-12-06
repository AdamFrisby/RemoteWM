// Socket portability (ADR 0016): the BSD socket headers on POSIX, Winsock 2 on Windows, plus the few calls whose
// names or error reporting differ. Sockets stay `int` everywhere: a Winsock SOCKET is a kernel handle and its value
// fits in 32 bits (the same contract as HandleToLong), so `int fd` APIs need no change; -1 is INVALID_SOCKET.
#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace remotewm::net {

#ifdef _WIN32
using PollFd = WSAPOLLFD;
using SockLen = int;
#else
using PollFd = ::pollfd;
using SockLen = socklen_t;
#endif

// Winsock needs WSAStartup before the first socket call; idempotent and thread-safe, a no-op on POSIX.
bool startup() noexcept;

inline PollFd pollFd(int fd, short events) noexcept {
    PollFd p{};
#ifdef _WIN32
    p.fd = fd < 0 ? INVALID_SOCKET : static_cast<SOCKET>(fd);
#else
    p.fd = fd;
#endif
    p.events = events;
    return p;
}
// poll(2) / WSAPoll. Returns like poll(2); errors are reported through lastError().
int poll(PollFd* fds, std::size_t count, int timeoutMs) noexcept;

int closeSocket(int fd) noexcept;
// send / recv on a socket without SIGPIPE (MSG_NOSIGNAL / SO_NOSIGPIPE on POSIX; Windows has no SIGPIPE).
long sendSome(int fd, const void* data, std::size_t len) noexcept;
long recvSome(int fd, void* data, std::size_t len) noexcept;
bool setNonBlocking(int fd, bool nonBlocking) noexcept;

// The last socket error as an errno value (EAGAIN, EINPROGRESS, EINTR, ECONNREFUSED, ECONNRESET, ETIMEDOUT, ... —
// Winsock codes are translated), and its text.
int lastError() noexcept;
// A socket error code from the system (SO_ERROR, WSAGetLastError) as an errno value; identity on POSIX.
int fromNativeError(int code) noexcept;
std::string errorText(int err);
inline bool wouldBlock(int err) noexcept {
    return err == EAGAIN || err == EWOULDBLOCK;
}

// Up IPv4 interfaces (getifaddrs / GetAdaptersAddresses). Addresses in host byte order; broadcast 0 when the
// interface has none. Empty on error (errno-style code in *error when given).
struct Ipv4Interface {
    std::string name;  // ifa_name on POSIX, the adapter's friendly name (UTF-8) on Windows
    std::uint32_t address = 0;
    std::uint32_t netmask = 0;
    std::uint32_t broadcast = 0;
    bool loopback = false;
    bool broadcastCapable = false;
};
std::vector<Ipv4Interface> ipv4Interfaces(int* error = nullptr);

}  // namespace remotewm::net
