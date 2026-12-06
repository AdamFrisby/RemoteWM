#include "remotewm/wol/sender.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <thread>

#include "remotewm/base/posix.h"

namespace remotewm::wol {
namespace {

struct Fd {
    int fd = -1;
    ~Fd() {
        if (fd >= 0)
            ::close(fd);
    }
};

bool parseIpv4(const std::string& text, in_addr& out) {
    return ::inet_pton(AF_INET, text.c_str(), &out) == 1;
}

std::string ipToString(const in_addr& a) {
    char buf[INET_ADDRSTRLEN] = {};
    ::inet_ntop(AF_INET, &a, buf, sizeof buf);
    return buf;
}

void addUnique(std::vector<UdpTarget>& v, UdpTarget t) {
    if (std::ranges::find(v, t) == v.end())
        v.push_back(std::move(t));
}

// Sends one datagram. Returns errno (0 on success).
int sendDatagram(const UdpTarget& target, const std::vector<std::uint8_t>& packet,
                 const std::vector<BroadcastInterface>& ifaces) {
    Fd s{remotewm::posix::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)};
    if (s.fd < 0)
        return errno;
    int one = 1;
    if (::setsockopt(s.fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one) != 0)
        return errno;
    if (!target.interfaceName.empty()) {
        // Best effort: SO_BINDTODEVICE may need privileges on old kernels; binding to the
        // interface's local address below still selects the right source/egress in practice.
        (void)::setsockopt(s.fd, SOL_SOCKET, SO_BINDTODEVICE, target.interfaceName.c_str(),
                           static_cast<socklen_t>(target.interfaceName.size()));
        for (const auto& i : ifaces) {
            if (i.name != target.interfaceName)
                continue;
            sockaddr_in local{};
            local.sin_family = AF_INET;
            if (parseIpv4(i.localAddress, local.sin_addr))
                (void)::bind(s.fd, reinterpret_cast<const sockaddr*>(&local), sizeof local);
            break;
        }
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(target.port);
    if (!parseIpv4(target.address, dst.sin_addr))
        return EINVAL;
    ssize_t n;
    do {
        n = ::sendto(s.fd, packet.data(), packet.size(), remotewm::posix::kSendNoSignal,
                     reinterpret_cast<const sockaddr*>(&dst), sizeof dst);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return errno;
    if (static_cast<std::size_t>(n) != packet.size())
        return EMSGSIZE;
    return 0;
}

Status validateRequest(const WakeRequest& r) {
    if (auto s = r.mac.validateWakeTarget(); !s)
        return s;
    if (auto s = r.burst.validate(); !s)
        return s;
    if (r.ports.size() > 8)
        return fail(ErrorCode::InvalidArgument, "too many ports");
    for (auto p : r.ports)
        if (p == 0)
            return fail(ErrorCode::InvalidArgument, "port 0 is not valid");
    if (r.extraAddresses.size() > 32 || r.explicitTargets.size() > 32)
        return fail(ErrorCode::ResourceExhausted, "too many wake targets");
    return {};
}

void pass(const std::vector<UdpTarget>& targets, const std::vector<std::uint8_t>& packet,
          const std::vector<BroadcastInterface>& ifaces, PacketEmissionReport& report) {
    for (std::size_t i = 0; i < targets.size(); ++i) {
        int err = sendDatagram(targets[i], packet, ifaces);
        auto& te = report.targets[i];
        if (err == 0) {
            ++te.sent;
            ++report.packetsSent;
        } else {
            ++te.failed;
            ++report.packetsFailed;
            te.lastError = std::strerror(err);
        }
    }
    ++report.burstsCompleted;
}

Result<PacketEmissionReport> run(const WakeRequest& request, int bursts, const SleepFn& sleep) {
    auto targets = resolveTargets(request);
    if (!targets)
        return std::unexpected(targets.error());
    std::vector<BroadcastInterface> ifaces;
    if (auto i = enumerateBroadcastInterfaces())
        ifaces = std::move(*i);
    const auto packet = buildMagicPacket(request.mac, request.secureOn);
    PacketEmissionReport report;
    for (const auto& t : *targets)
        report.targets.push_back(TargetEmission{t, 0, 0, {}});
    for (int b = 0; b < bursts; ++b) {
        if (b > 0 && request.burst.interval.count() > 0) {
            if (sleep)
                sleep(request.burst.interval);
            else
                std::this_thread::sleep_for(request.burst.interval);
        }
        pass(*targets, packet, ifaces, report);
    }
    if (!report.anyPacketSent()) {
        std::string why = report.targets.empty() ? "no targets" : report.targets.front().lastError;
        return fail(ErrorCode::IoError, "no magic packet could be sent: " + why);
    }
    return report;
}

}  // namespace

Status BurstPolicy::validate() const {
    if (bursts < 1 || bursts > kMaxBursts)
        return fail(ErrorCode::InvalidArgument, "burst count out of range");
    if (interval.count() < 0 || interval > kMaxInterval)
        return fail(ErrorCode::InvalidArgument, "burst interval out of range");
    return {};
}

Result<std::vector<BroadcastInterface>> enumerateBroadcastInterfaces(std::string_view onlyInterface) {
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0)
        return fail(ErrorCode::IoError, std::string("getifaddrs: ") + std::strerror(errno));
    std::vector<BroadcastInterface> out;
    for (auto* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || !it->ifa_name)
            continue;
        if (!(it->ifa_flags & IFF_UP) || !(it->ifa_flags & IFF_BROADCAST) || (it->ifa_flags & IFF_LOOPBACK))
            continue;
        if (!it->ifa_broadaddr)
            continue;
        if (!onlyInterface.empty() && onlyInterface != it->ifa_name)
            continue;
        BroadcastInterface bi;
        bi.name = it->ifa_name;
        bi.localAddress = ipToString(reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr);
        bi.broadcastAddress = ipToString(reinterpret_cast<const sockaddr_in*>(it->ifa_broadaddr)->sin_addr);
        if (bi.broadcastAddress == "0.0.0.0")
            continue;
        out.push_back(std::move(bi));
    }
    ::freeifaddrs(list);
    if (!onlyInterface.empty() && out.empty())
        return fail(ErrorCode::NotFound, "interface not found or not broadcast-capable: " + std::string(onlyInterface));
    return out;
}

Result<std::vector<UdpTarget>> resolveTargets(const WakeRequest& request) {
    if (auto s = validateRequest(request); !s)
        return std::unexpected(s.error());
    std::vector<UdpTarget> targets;
    for (const auto& t : request.explicitTargets) {
        in_addr a{};
        if (!parseIpv4(t.address, a) || t.port == 0)
            return fail(ErrorCode::InvalidArgument, "invalid explicit wake target");
        addUnique(targets, t);
    }
    for (const auto& addr : request.extraAddresses) {
        in_addr a{};
        if (!parseIpv4(addr, a))
            return fail(ErrorCode::InvalidArgument, "wake address is not numeric IPv4: " + addr);
        for (auto port : request.ports)
            addUnique(targets, UdpTarget{addr, port, request.interfaceName});
    }
    if (request.interfaceBroadcasts || request.limitedBroadcast || !request.interfaceName.empty()) {
        auto ifaces = enumerateBroadcastInterfaces(request.interfaceName);
        if (!ifaces) {
            // An explicitly named interface that does not exist is a configuration error.
            if (!request.interfaceName.empty())
                return std::unexpected(ifaces.error());
        } else {
            for (const auto& i : *ifaces)
                for (auto port : request.ports) {
                    if (request.interfaceBroadcasts)
                        addUnique(targets, UdpTarget{i.broadcastAddress, port, i.name});
                    if (request.limitedBroadcast)
                        addUnique(targets, UdpTarget{"255.255.255.255", port, i.name});
                }
        }
    }
    if (targets.empty())
        return fail(ErrorCode::Unavailable, "no broadcast-capable interface or configured wake target");
    if (targets.size() > 256)
        return fail(ErrorCode::ResourceExhausted, "too many wake targets");
    return targets;
}

Result<PacketEmissionReport> sendOnce(const WakeRequest& request) {
    return run(request, 1, {});
}

Result<PacketEmissionReport> sendWake(const WakeRequest& request, const SleepFn& sleep) {
    return run(request, request.burst.bursts, sleep);
}

}  // namespace remotewm::wol
