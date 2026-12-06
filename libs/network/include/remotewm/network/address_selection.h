// Ordered address candidates for an endpoint (design §18.4, NET-001):
//   1. known overlay/private (VPN) addresses, 2. LAN address appropriate to the active
//   network, 3. configured DNS name; user order is preserved inside each class.
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/network/probe.h"

namespace remotewm::network {

enum class AddressKind { Overlay, Lan, Dns };

struct AddressCandidate {
    std::string host;  // numeric address or DNS name
    AddressKind kind = AddressKind::Lan;
    auto operator<=>(const AddressCandidate&) const = default;
};

struct LocalSubnet {
    std::uint32_t address = 0;  // host byte order IPv4
    int prefixLength = 0;
    bool contains(std::uint32_t hostOrderIp) const noexcept;
    static std::optional<LocalSubnet> parse(const std::string& cidr);  // "192.168.1.10/24"
};

// Up, non-loopback IPv4 subnets of this machine (getifaddrs).
Result<std::vector<LocalSubnet>> localSubnets();

// Stable ordering. A numeric LAN candidate that is on-link for one of `activeSubnets` is
// "appropriate to the active network"; LAN candidates that are not on-link are tried last
// (they may still be routable) rather than dropped. Duplicates are removed.
std::vector<AddressCandidate> orderCandidates(const std::vector<AddressCandidate>& candidates,
                                              const std::vector<LocalSubnet>& activeSubnets);

struct SelectedAddress {
    AddressCandidate candidate;
    ProbeResult probe;
    std::size_t attempts = 0;
};

using ProbeFn = std::function<Result<ProbeResult>(const std::string& host, std::uint16_t port, const ProbeOptions&)>;

// Probes ordered candidates sequentially and returns the first whose service port accepts.
// Unavailable if none does; InvalidArgument for an empty list. Blocking: run off the core loop.
Result<SelectedAddress> selectAddress(const std::vector<AddressCandidate>& candidates,
                                      const std::vector<LocalSubnet>& activeSubnets, std::uint16_t port,
                                      const ProbeOptions& options = {}, const ProbeFn& probe = {});

}  // namespace remotewm::network
