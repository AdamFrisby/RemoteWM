// Magic packet construction (AMD Magic Packet format): 6 x 0xFF, 16 x MAC,
// optionally followed by a 6-byte (or 4-byte) SecureOn password.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/wol/mac.h"

namespace remotewm::wol {

inline constexpr std::size_t kMagicPacketSize = 102;

struct SecureOnPassword {
    std::array<std::uint8_t, 6> bytes{};
    std::uint8_t length = 6;  // 6 (standard) or 4 (some NICs)

    // "aa:bb:cc:dd:ee:ff" style (6 bytes) or dotted IPv4 style "1.2.3.4" (4 bytes).
    static Result<SecureOnPassword> parse(std::string_view text);
    std::span<const std::uint8_t> view() const noexcept { return {bytes.data(), length}; }
};

// Never fails for a syntactically valid MAC; policy validation is the sender's job.
std::vector<std::uint8_t> buildMagicPacket(const MacAddress& mac,
                                           const std::optional<SecureOnPassword>& secureOn = std::nullopt);

// True if `data` is a well-formed magic packet for `mac` (ignores trailing password).
bool isMagicPacketFor(std::span<const std::uint8_t> data, const MacAddress& mac) noexcept;

}  // namespace remotewm::wol
