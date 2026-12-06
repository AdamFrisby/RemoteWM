// Builds either transport from one description (used by remotewm-stream-host and remotewm-stream-worker).
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "remotewm/stream/quic_transport.h"
#include "remotewm/stream/udp_transport.h"

namespace remotewm::stream {

struct TransportSpec {
    std::string kind = "udp";          // udp | quic
    std::string host = "0.0.0.0";
    std::uint16_t port = 47700;
    std::vector<std::uint8_t> psk;     // udp: 32-byte session secret
    UdpOptions udp;
    QuicOptions quic;
};

Result<std::unique_ptr<Transport>> makeServerTransport(const TransportSpec& s);
Result<std::unique_ptr<Transport>> makeClientTransport(const TransportSpec& s);
// True when the transport delivers Input / Config reliably (no app-level redundancy needed).
bool reliableControl(const TransportSpec& s);

}  // namespace remotewm::stream
