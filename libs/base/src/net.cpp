#include "remotewm/base/net.h"

#include <ifaddrs.h>
#include <net/if.h>

#include <cerrno>
#include <cstring>

#include "remotewm/base/posix.h"

namespace remotewm::net {

bool startup() noexcept {
    return true;
}
int poll(PollFd* fds, std::size_t count, int timeoutMs) noexcept {
    return ::poll(fds, static_cast<nfds_t>(count), timeoutMs);
}
int closeSocket(int fd) noexcept {
    return ::close(fd);
}
long sendSome(int fd, const void* data, std::size_t len) noexcept {
    return static_cast<long>(::send(fd, data, len, posix::kSendNoSignal));
}
long recvSome(int fd, void* data, std::size_t len) noexcept {
    return static_cast<long>(::recv(fd, data, len, 0));
}
bool setNonBlocking(int fd, bool nonBlocking) noexcept {
    const int fl = ::fcntl(fd, F_GETFL);
    if (fl < 0)
        return false;
    return ::fcntl(fd, F_SETFL, nonBlocking ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)) == 0;
}
int lastError() noexcept {
    return errno;
}
int fromNativeError(int code) noexcept {
    return code;
}
std::string errorText(int err) {
    return std::strerror(err);
}
std::vector<Ipv4Interface> ipv4Interfaces(int* error) {
    std::vector<Ipv4Interface> out;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) {
        if (error)
            *error = errno;
        return out;
    }
    for (auto* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || !it->ifa_name || !(it->ifa_flags & IFF_UP))
            continue;
        Ipv4Interface i;
        i.name = it->ifa_name;
        i.address = ntohl(reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr);
        if (it->ifa_netmask)
            i.netmask = ntohl(reinterpret_cast<const sockaddr_in*>(it->ifa_netmask)->sin_addr.s_addr);
        i.loopback = (it->ifa_flags & IFF_LOOPBACK) != 0;
        i.broadcastCapable = (it->ifa_flags & IFF_BROADCAST) != 0 && it->ifa_broadaddr;
        if (i.broadcastCapable)
            i.broadcast = ntohl(reinterpret_cast<const sockaddr_in*>(it->ifa_broadaddr)->sin_addr.s_addr);
        out.push_back(std::move(i));
    }
    ::freeifaddrs(list);
    if (error)
        *error = 0;
    return out;
}

}  // namespace remotewm::net
