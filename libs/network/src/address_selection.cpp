#include "remotewm/network/address_selection.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstring>

namespace remotewm::network {
namespace {
std::optional<std::uint32_t> parseIpv4(const std::string& s) {
    in_addr a{};
    if (::inet_pton(AF_INET, s.c_str(), &a) != 1)
        return std::nullopt;
    return ntohl(a.s_addr);
}
std::uint32_t maskFor(int prefix) noexcept {
    return prefix <= 0 ? 0u : (prefix >= 32 ? 0xFFFFFFFFu : ~((1u << (32 - prefix)) - 1u));
}
}  // namespace

bool LocalSubnet::contains(std::uint32_t ip) const noexcept {
    const auto m = maskFor(prefixLength);
    return (ip & m) == (address & m);
}

std::optional<LocalSubnet> LocalSubnet::parse(const std::string& cidr) {
    auto slash = cidr.find('/');
    if (slash == std::string::npos)
        return std::nullopt;
    auto ip = parseIpv4(cidr.substr(0, slash));
    int prefix = -1;
    const char* b = cidr.data() + slash + 1;
    const char* e = cidr.data() + cidr.size();
    auto [p, ec] = std::from_chars(b, e, prefix);
    if (!ip || ec != std::errc{} || p != e || prefix < 0 || prefix > 32)
        return std::nullopt;
    return LocalSubnet{*ip, prefix};
}

Result<std::vector<LocalSubnet>> localSubnets() {
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0)
        return fail(ErrorCode::IoError, std::string("getifaddrs: ") + std::strerror(errno));
    std::vector<LocalSubnet> out;
    for (auto* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || !it->ifa_netmask || it->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK))
            continue;
        auto addr = ntohl(reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr);
        auto mask = ntohl(reinterpret_cast<const sockaddr_in*>(it->ifa_netmask)->sin_addr.s_addr);
        out.push_back(LocalSubnet{addr, std::popcount(mask)});
    }
    ::freeifaddrs(list);
    return out;
}

std::vector<AddressCandidate> orderCandidates(const std::vector<AddressCandidate>& candidates,
                                              const std::vector<LocalSubnet>& activeSubnets) {
    auto rank = [&](const AddressCandidate& c) {
        switch (c.kind) {
            case AddressKind::Overlay:
                return 0;
            case AddressKind::Lan: {
                auto ip = parseIpv4(c.host);
                // Non-numeric LAN names cannot be judged; treat as appropriate.
                bool onLink =
                    !ip || std::ranges::any_of(activeSubnets, [&](const LocalSubnet& s) { return s.contains(*ip); });
                return onLink ? 1 : 3;
            }
            case AddressKind::Dns:
                return 2;
        }
        return 3;
    };
    std::vector<AddressCandidate> out;
    for (const auto& c : candidates)
        if (!c.host.empty() && std::ranges::find(out, c) == out.end())
            out.push_back(c);
    std::ranges::stable_sort(out, [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
    return out;
}

Result<SelectedAddress> selectAddress(const std::vector<AddressCandidate>& candidates,
                                      const std::vector<LocalSubnet>& activeSubnets, std::uint16_t port,
                                      const ProbeOptions& options, const ProbeFn& probe) {
    auto ordered = orderCandidates(candidates, activeSubnets);
    if (ordered.empty())
        return fail(ErrorCode::InvalidArgument, "no address candidates");
    if (ordered.size() > 32)
        return fail(ErrorCode::ResourceExhausted, "too many address candidates");
    std::size_t attempts = 0;
    for (const auto& c : ordered) {
        ++attempts;
        auto r = probe ? probe(c.host, port, options) : tcpProbe(c.host, port, options);
        if (!r)
            continue;
        if (r->serviceReachable())
            return SelectedAddress{c, *r, attempts};
    }
    return fail(ErrorCode::Unavailable, "no address candidate accepted a connection on the protocol port");
}

}  // namespace remotewm::network
