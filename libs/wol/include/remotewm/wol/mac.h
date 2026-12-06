// MAC address model for Wake-on-LAN (design §18.2, WOL-001).
#pragma once
#include <array>
#include <compare>
#include <cstdint>
#include <string>
#include <string_view>

#include "remotewm/base/result.h"

namespace remotewm::wol {

struct MacAddress {
    std::array<std::uint8_t, 6> bytes{};

    // Accepts aa:bb:cc:dd:ee:ff, AA-BB-CC-DD-EE-FF, aabb.ccdd.eeff and aabbccddeeff.
    // Mixed separators, wrong length and non-hex input are rejected.
    static Result<MacAddress> parse(std::string_view text);

    std::string toString() const;  // canonical lowercase, colon separated
    bool isZero() const noexcept;
    bool isBroadcast() const noexcept;
    bool isMulticast() const noexcept;  // group bit set (includes broadcast)
    // A wake target must be a unicast, non-zero station address.
    Status validateWakeTarget() const;

    auto operator<=>(const MacAddress&) const = default;
};

}  // namespace remotewm::wol
