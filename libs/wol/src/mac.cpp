#include "remotewm/wol/mac.h"

#include <algorithm>
#include <cstdio>

namespace remotewm::wol {
namespace {
int hexVal(char c) noexcept {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
}  // namespace

Result<MacAddress> MacAddress::parse(std::string_view text) {
    auto bad = [](const char* why) {
        return fail(ErrorCode::InvalidArgument, std::string("invalid MAC address: ") + why);
    };
    if (text.size() > 17)
        return bad("too long");
    char sep = 0;
    std::size_t group = 0;  // expected hex digits between separators
    if (text.size() == 17) {
        sep = text[2];
        group = 2;
        if (sep != ':' && sep != '-')
            return bad("bad separator");
    } else if (text.size() == 14) {
        sep = '.';
        group = 4;
    } else if (text.size() == 12) {
        sep = 0;
        group = 12;
    } else
        return bad("wrong length");

    std::string hex;
    hex.reserve(12);
    std::size_t inGroup = 0;
    for (char c : text) {
        if (inGroup == group) {
            if (sep == 0 || c != sep)
                return bad("bad separator");
            inGroup = 0;
            continue;
        }
        if (hexVal(c) < 0)
            return bad("non-hex digit");
        hex.push_back(c);
        ++inGroup;
    }
    if (hex.size() != 12 || inGroup != group)
        return bad("wrong length");
    MacAddress mac;
    for (std::size_t i = 0; i < 6; ++i)
        mac.bytes[i] = static_cast<std::uint8_t>((hexVal(hex[2 * i]) << 4) | hexVal(hex[2 * i + 1]));
    return mac;
}

std::string MacAddress::toString() const {
    char buf[18];
    std::snprintf(buf, sizeof buf, "%02x:%02x:%02x:%02x:%02x:%02x", bytes[0], bytes[1], bytes[2], bytes[3], bytes[4],
                  bytes[5]);
    return buf;
}

bool MacAddress::isZero() const noexcept {
    return std::ranges::all_of(bytes, [](auto b) { return b == 0; });
}
bool MacAddress::isBroadcast() const noexcept {
    return std::ranges::all_of(bytes, [](auto b) { return b == 0xFF; });
}
bool MacAddress::isMulticast() const noexcept {
    return (bytes[0] & 0x01) != 0;
}

Status MacAddress::validateWakeTarget() const {
    if (isZero())
        return fail(ErrorCode::InvalidArgument, "MAC address is all zeroes");
    if (isBroadcast())
        return fail(ErrorCode::InvalidArgument, "MAC address is the broadcast address");
    if (isMulticast())
        return fail(ErrorCode::InvalidArgument, "MAC address is a multicast/group address");
    return {};
}

}  // namespace remotewm::wol
