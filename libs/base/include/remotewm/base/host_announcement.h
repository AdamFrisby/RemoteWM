#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace remotewm::discovery {

// A hint during interactive enrolment only. The sender address comes from the datagram.
// Never send a machine name, key, code or an instruction to connect.
inline constexpr std::uint16_t kPort = 47811;
inline constexpr std::string_view kPrefix = "RemoteWM/1 ";

inline std::string announcement(std::uint16_t port) {
    return std::string(kPrefix) + std::to_string(port);
}

inline std::optional<std::uint16_t> advertisedPort(std::string_view packet) {
    if (!packet.starts_with(kPrefix))
        return {};
    packet.remove_prefix(kPrefix.size());
    if (packet.empty() || packet.size() > 5 || packet.front() == '0')
        return {};
    std::uint16_t port = 0;
    const auto end = packet.data() + packet.size();
    const auto [pos, ec] = std::from_chars(packet.data(), end, port);
    if (ec != std::errc{} || pos != end || !port)
        return {};
    return port;
}

}  // namespace remotewm::discovery
