// Windows half of remotewm/base/net.h and remotewm/base/posix.h (ADR 0016).
#include <winsock2.h>
// after winsock2.h
#include <bcrypt.h>
#include <iphlpapi.h>

#include <cerrno>
#include <cstdint>
#include <mutex>

#include "remotewm/base/net.h"
#include "remotewm/base/posix.h"

namespace remotewm::net {

namespace {
int translate(int wsa) noexcept {
    switch (wsa) {
        case 0:
            return 0;
        case WSAEWOULDBLOCK:
            return EWOULDBLOCK;
        case WSAEINPROGRESS:
        case WSAEALREADY:
            return EINPROGRESS;
        case WSAEINTR:
            return EINTR;
        case WSAECONNREFUSED:
            return ECONNREFUSED;
        case WSAECONNRESET:
            return ECONNRESET;
        case WSAECONNABORTED:
            return ECONNABORTED;
        case WSAETIMEDOUT:
            return ETIMEDOUT;
        case WSAENETUNREACH:
            return ENETUNREACH;
        case WSAEHOSTUNREACH:
            return EHOSTUNREACH;
        case WSAEADDRINUSE:
            return EADDRINUSE;
        case WSAEADDRNOTAVAIL:
            return EADDRNOTAVAIL;
        case WSAENOTCONN:
            return ENOTCONN;
        case WSAEISCONN:
            return EISCONN;
        case WSAEMSGSIZE:
            return EMSGSIZE;
        case WSAENOBUFS:
            return ENOBUFS;
        case WSAEMFILE:
            return EMFILE;
        case WSAEACCES:
            return EACCES;
        case WSAEINVAL:
            return EINVAL;
        case WSAEBADF:
        case WSAENOTSOCK:
            return EBADF;
        case WSAESHUTDOWN:
            return EPIPE;
        case WSAEAFNOSUPPORT:
            return EAFNOSUPPORT;
        default:
            return EIO;
    }
}
}  // namespace

bool startup() noexcept {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        WSADATA data;
        ok = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    });
    return ok;
}
int poll(PollFd* fds, std::size_t count, int timeoutMs) noexcept {
    if (count == 0) {
        ::Sleep(timeoutMs < 0 ? INFINITE : static_cast<DWORD>(timeoutMs));
        return 0;
    }
    return ::WSAPoll(fds, static_cast<ULONG>(count), timeoutMs);
}
int closeSocket(int fd) noexcept {
    return ::closesocket(static_cast<SOCKET>(fd)) == 0 ? 0 : -1;
}
long sendSome(int fd, const void* data, std::size_t len) noexcept {
    const int n = ::send(static_cast<SOCKET>(fd), static_cast<const char*>(data),
                         len > 0x7fffffff ? 0x7fffffff : static_cast<int>(len), 0);
    return n == SOCKET_ERROR ? -1 : n;
}
long recvSome(int fd, void* data, std::size_t len) noexcept {
    const int n = ::recv(static_cast<SOCKET>(fd), static_cast<char*>(data),
                         len > 0x7fffffff ? 0x7fffffff : static_cast<int>(len), 0);
    return n == SOCKET_ERROR ? -1 : n;
}
bool setNonBlocking(int fd, bool nonBlocking) noexcept {
    u_long mode = nonBlocking ? 1 : 0;
    return ::ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &mode) == 0;
}
int lastError() noexcept {
    return translate(::WSAGetLastError());
}
int fromNativeError(int code) noexcept {
    return translate(code);
}
std::string errorText(int err) {
    switch (err) {
        case EWOULDBLOCK:
            return "operation would block";
        case EINPROGRESS:
            return "operation in progress";
        case ECONNREFUSED:
            return "connection refused";
        case ECONNRESET:
            return "connection reset by peer";
        case ETIMEDOUT:
            return "connection timed out";
        case ENETUNREACH:
            return "network unreachable";
        case EHOSTUNREACH:
            return "host unreachable";
        default:
            return "socket error " + std::to_string(err);
    }
}

std::vector<Ipv4Interface> ipv4Interfaces(int* error) {
    std::vector<Ipv4Interface> out;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 4 && rc == ERROR_BUFFER_OVERFLOW; ++tries) {
        buf.resize(size);
        rc = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                    nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) {
        if (error)
            *error = EIO;
        return out;
    }
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp)
            continue;
        std::string name;
        if (a->FriendlyName) {
            const int n = ::WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, nullptr, 0, nullptr, nullptr);
            if (n > 1) {
                name.resize(static_cast<std::size_t>(n - 1));
                ::WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, name.data(), n, nullptr, nullptr);
            }
        }
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET)
                continue;
            Ipv4Interface i;
            i.name = name;
            i.address = ntohl(reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
            const unsigned prefix = u->OnLinkPrefixLength > 32 ? 32 : u->OnLinkPrefixLength;
            i.netmask = prefix == 0 ? 0 : (0xffffffffu << (32 - prefix));
            i.loopback = a->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
            i.broadcastCapable = !i.loopback && prefix < 31;
            if (i.broadcastCapable)
                i.broadcast = (i.address & i.netmask) | ~i.netmask;
            out.push_back(std::move(i));
        }
    }
    if (error)
        *error = 0;
    return out;
}

}  // namespace remotewm::net

namespace remotewm::posix {

int socket(int domain, int type, int protocol, int flags) noexcept {
    if (!net::startup())
        return -1;
    const SOCKET s = ::WSASocketW(domain, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET)
        return -1;
    if ((flags & kNonblock) && !net::setNonBlocking(static_cast<int>(s), true)) {
        ::closesocket(s);
        return -1;
    }
    return static_cast<int>(s);
}

int accept(int listenFd, sockaddr* addr, net::SockLen* len, int flags) noexcept {
    const SOCKET s = ::accept(static_cast<SOCKET>(listenFd), addr, len);
    if (s == INVALID_SOCKET)
        return -1;
    ::SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);
    // An accepted socket inherits the listener's non-blocking mode: set it explicitly either way.
    if (!net::setNonBlocking(static_cast<int>(s), (flags & kNonblock) != 0)) {
        ::closesocket(s);
        return -1;
    }
    return static_cast<int>(s);
}

int socketpair(int /*domain*/, int type, int protocol, int sv[2]) noexcept {
    // Loopback TCP pair. The accepted end is checked against the connecting end's local address, so no other
    // local process can slip into the pair between listen() and accept().
    const int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP, 0);
    if (listener < 0)
        return -1;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int alen = sizeof a;
    int c = -1, s = -1;
    const auto L = static_cast<SOCKET>(listener);
    bool ok = ::bind(L, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && ::listen(L, 1) == 0 &&
              ::getsockname(L, reinterpret_cast<sockaddr*>(&a), &alen) == 0;
    if (ok) {
        c = socket(AF_INET, type == SOCK_DGRAM ? SOCK_STREAM : type, protocol == 0 ? IPPROTO_TCP : protocol, 0);
        ok = c >= 0 && ::connect(static_cast<SOCKET>(c), reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    }
    if (ok) {
        sockaddr_in peer{}, mine{};
        int plen = sizeof peer, mlen = sizeof mine;
        s = accept(listener, reinterpret_cast<sockaddr*>(&peer), &plen, 0);
        ok = s >= 0 && ::getsockname(static_cast<SOCKET>(c), reinterpret_cast<sockaddr*>(&mine), &mlen) == 0 &&
             peer.sin_port == mine.sin_port && peer.sin_addr.s_addr == mine.sin_addr.s_addr;
    }
    ::closesocket(L);
    if (!ok) {
        if (c >= 0)
            ::closesocket(static_cast<SOCKET>(c));
        if (s >= 0)
            ::closesocket(static_cast<SOCKET>(s));
        return -1;
    }
    int one = 1;
    ::setsockopt(static_cast<SOCKET>(c), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    ::setsockopt(static_cast<SOCKET>(s), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    sv[0] = c;
    sv[1] = s;
    return 0;
}

bool randomBytes(void* buf, std::size_t len) noexcept {
    auto* p = static_cast<unsigned char*>(buf);
    while (len > 0) {
        const ULONG chunk = len > 0x40000000 ? 0x40000000 : static_cast<ULONG>(len);
        if (!BCRYPT_SUCCESS(::BCryptGenRandom(nullptr, p, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
            return false;
        p += chunk;
        len -= chunk;
    }
    return true;
}

bool openWake(WakeFd& w) noexcept {
    int sv[2];
    if (socketpair(AF_INET, SOCK_STREAM, 0, sv) != 0)
        return false;
    net::setNonBlocking(sv[0], true);
    net::setNonBlocking(sv[1], true);
    w.readFd = sv[0];
    w.writeFd = sv[1];
    return true;
}
void signalWake(const WakeFd& w) noexcept {
    const char one = 1;
    if (w.writeFd >= 0)
        (void)::send(static_cast<SOCKET>(w.writeFd), &one, 1, 0);  // a full buffer is already readable
}
void drainWake(const WakeFd& w) noexcept {
    char buf[64];
    if (w.readFd >= 0)
        while (::recv(static_cast<SOCKET>(w.readFd), buf, sizeof buf, 0) > 0) {
        }
}
void closeWake(WakeFd& w) noexcept {
    if (w.writeFd >= 0 && w.writeFd != w.readFd)
        ::closesocket(static_cast<SOCKET>(w.writeFd));
    if (w.readFd >= 0)
        ::closesocket(static_cast<SOCKET>(w.readFd));
    w.readFd = w.writeFd = -1;
}

}  // namespace remotewm::posix
