// Direct Wake-on-LAN sender (design §18.2). Sends UDP magic packets to subnet
// broadcast / directed broadcast / optional unicast targets.
//
// IMPORTANT (WOL-002, §49.1): the result of every function here describes PACKET
// EMISSION only. A successful send is never evidence that the endpoint woke; wake
// completion is decided by remotewm::network reachability probes (WOL-003).
#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/wol/mac.h"
#include "remotewm/wol/packet.h"

namespace remotewm::wol {

struct UdpTarget {
    std::string address;  // numeric IPv4 (broadcast, directed broadcast or unicast)
    std::uint16_t port = 9;
    std::string interfaceName;  // optional: emit through this interface
    auto operator<=>(const UdpTarget&) const = default;
};

struct BroadcastInterface {
    std::string name;
    std::string localAddress;
    std::string broadcastAddress;
};

// Up, broadcast-capable, non-loopback IPv4 interfaces (getifaddrs). If `onlyInterface`
// is non-empty only that interface is returned (NotFound if absent/unsuitable).
Result<std::vector<BroadcastInterface>> enumerateBroadcastInterfaces(std::string_view onlyInterface = {});

struct BurstPolicy {
    int bursts = 3;                              // how many times the full target set is sent
    std::chrono::milliseconds interval{150};     // gap between bursts
    static constexpr int kMaxBursts = 20;
    static constexpr std::chrono::milliseconds kMaxInterval{5000};
    Status validate() const;
};

struct WakeRequest {
    MacAddress mac;
    std::optional<SecureOnPassword> secureOn;
    std::vector<std::uint16_t> ports{9, 7};
    std::string interfaceName;                 // empty = every broadcast-capable interface
    bool interfaceBroadcasts = true;           // per-interface subnet (directed) broadcast
    bool limitedBroadcast = false;             // also 255.255.255.255
    std::vector<std::string> extraAddresses;   // configured directed broadcast / unicast (numeric IPv4)
    std::vector<UdpTarget> explicitTargets;    // fully specified targets (address+port), used verbatim
    BurstPolicy burst;
};

struct TargetEmission {
    UdpTarget target;
    int sent = 0;
    int failed = 0;
    std::string lastError;  // errno text only
};

// Packet emission outcome. Deliberately has no notion of "woke".
struct PacketEmissionReport {
    int packetsSent = 0;
    int packetsFailed = 0;
    int burstsCompleted = 0;
    std::vector<TargetEmission> targets;
    bool anyPacketSent() const noexcept { return packetsSent > 0; }
};

// Expands a request into concrete UDP targets (deduplicated). Fails with
// InvalidArgument for a bad MAC/ports/addresses, NotFound for an unknown interface,
// Unavailable if no target can be derived.
Result<std::vector<UdpTarget>> resolveTargets(const WakeRequest& request);

// One pass over all targets; never sleeps.
Result<PacketEmissionReport> sendOnce(const WakeRequest& request);

using SleepFn = std::function<void(std::chrono::milliseconds)>;
// Full burst policy. Blocks for (bursts-1)*interval: call from a worker thread
// (see remotewm::network::AsyncRunner), never from the core event loop.
// Returns an error only if nothing could be attempted or every send failed (IoError).
Result<PacketEmissionReport> sendWake(const WakeRequest& request, const SleepFn& sleep = {});

}  // namespace remotewm::wol
