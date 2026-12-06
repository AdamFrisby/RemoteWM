#include "remotewm/host/net.h"

#include <mutex>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "remotewm/base/posix.h"
#endif

namespace remotewm::host::net {

#ifdef _WIN32

bool init() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    });
    return ok;
}

void closeSocket(SocketHandle s) {
    if (s != kInvalidSocket) ::closesocket(static_cast<SOCKET>(s));
}

bool setNonBlocking(SocketHandle s) {
    u_long on = 1;
    return ::ioctlsocket(static_cast<SOCKET>(s), FIONBIO, &on) == 0;
}

void shutdownWrite(SocketHandle s) { ::shutdown(static_cast<SOCKET>(s), SD_SEND); }

bool socketPair(SocketHandle out[2]) {
    out[0] = out[1] = kInvalidSocket;
    if (!init()) return false;
    SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    BOOL exclusive = TRUE;  // nobody may bind the same port while we listen on it
    ::setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof exclusive);
    int len = sizeof addr;
    if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) != 0 || ::listen(listener, 4) != 0) {
        ::closesocket(listener);
        return false;
    }
    SOCKET client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool ok = client != INVALID_SOCKET && ::connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0;
    sockaddr_in mine{};
    int mineLen = sizeof mine;
    ok = ok && ::getsockname(client, reinterpret_cast<sockaddr*>(&mine), &mineLen) == 0;
    SOCKET server = INVALID_SOCKET;
    for (int attempt = 0; ok && attempt < 8 && server == INVALID_SOCKET; ++attempt) {
        // Blocks at most until our own connection is queued (it already is: connect() returned).
        sockaddr_in peer{};
        int peerLen = sizeof peer;
        SOCKET s = ::accept(listener, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (s == INVALID_SOCKET) break;
        if (peer.sin_port == mine.sin_port && peer.sin_addr.s_addr == mine.sin_addr.s_addr) server = s;
        else ::closesocket(s);  // someone else raced in: never hand them our stream
    }
    ::closesocket(listener);
    if (!ok || server == INVALID_SOCKET) {
        if (client != INVALID_SOCKET) ::closesocket(client);
        if (server != INVALID_SOCKET) ::closesocket(server);
        return false;
    }
    BOOL one = TRUE;
    ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    ::setsockopt(server, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    out[0] = static_cast<SocketHandle>(client);
    out[1] = static_cast<SocketHandle>(server);
    return true;
}

Io sendSome(SocketHandle s, const void* data, std::size_t size) {
    const int n = ::send(static_cast<SOCKET>(s), static_cast<const char*>(data), static_cast<int>(std::min<std::size_t>(size, 1u << 30)), 0);
    if (n >= 0) return {IoStatus::Ok, static_cast<std::size_t>(n)};
    const int e = WSAGetLastError();
    if (e == WSAEWOULDBLOCK || e == WSAEINTR) return {IoStatus::WouldBlock, 0};
    return {e == WSAECONNRESET || e == WSAESHUTDOWN || e == WSAECONNABORTED ? IoStatus::Closed : IoStatus::Error, 0};
}

Io recvSome(SocketHandle s, void* data, std::size_t size) {
    const int n = ::recv(static_cast<SOCKET>(s), static_cast<char*>(data), static_cast<int>(std::min<std::size_t>(size, 1u << 30)), 0);
    if (n > 0) return {IoStatus::Ok, static_cast<std::size_t>(n)};
    if (n == 0) return {IoStatus::Closed, 0};
    const int e = WSAGetLastError();
    if (e == WSAEWOULDBLOCK || e == WSAEINTR) return {IoStatus::WouldBlock, 0};
    return {e == WSAECONNRESET || e == WSAECONNABORTED ? IoStatus::Closed : IoStatus::Error, 0};
}

#else

bool init() { return true; }

void closeSocket(SocketHandle s) {
    if (s >= 0) ::close(static_cast<int>(s));
}

bool setNonBlocking(SocketHandle s) {
    const int fd = static_cast<int>(s);
    const int fl = ::fcntl(fd, F_GETFL, 0);
    return fl >= 0 && ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

void shutdownWrite(SocketHandle s) { ::shutdown(static_cast<int>(s), SHUT_WR); }

bool socketPair(SocketHandle out[2]) {
    int fds[2];
    if (remotewm::posix::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return false;
    out[0] = fds[0];
    out[1] = fds[1];
    return true;
}

Io sendSome(SocketHandle s, const void* data, std::size_t size) {
    for (;;) {
        const ssize_t n = ::send(static_cast<int>(s), data, size, remotewm::posix::kSendNoSignal);
        if (n >= 0) return {IoStatus::Ok, static_cast<std::size_t>(n)};
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return {IoStatus::WouldBlock, 0};
        return {errno == EPIPE || errno == ECONNRESET ? IoStatus::Closed : IoStatus::Error, 0};
    }
}

Io recvSome(SocketHandle s, void* data, std::size_t size) {
    for (;;) {
        const ssize_t n = ::recv(static_cast<int>(s), data, size, 0);
        if (n > 0) return {IoStatus::Ok, static_cast<std::size_t>(n)};
        if (n == 0) return {IoStatus::Closed, 0};
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return {IoStatus::WouldBlock, 0};
        return {errno == ECONNRESET ? IoStatus::Closed : IoStatus::Error, 0};
    }
}

#endif

}  // namespace remotewm::host::net
