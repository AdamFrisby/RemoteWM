#include "remotewm/wol/packet.h"

#include <algorithm>
#include <charconv>

namespace remotewm::wol {

Result<SecureOnPassword> SecureOnPassword::parse(std::string_view text) {
    SecureOnPassword pw;
    if (auto mac = MacAddress::parse(text)) {
        pw.bytes = mac->bytes;
        pw.length = 6;
        return pw;
    }
    // dotted decimal, exactly 4 octets
    std::size_t idx = 0;
    const char* p = text.data();
    const char* end = text.data() + text.size();
    while (idx < 4) {
        unsigned v = 0;
        auto [next, ec] = std::from_chars(p, end, v);
        if (ec != std::errc{} || v > 255 || next == p)
            break;
        pw.bytes[idx++] = static_cast<std::uint8_t>(v);
        p = next;
        if (idx < 4) {
            if (p == end || *p != '.')
                break;
            ++p;
        }
    }
    if (idx == 4 && p == end) {
        pw.length = 4;
        return pw;
    }
    return fail(ErrorCode::InvalidArgument, "invalid SecureOn password format");
}

std::vector<std::uint8_t> buildMagicPacket(const MacAddress& mac, const std::optional<SecureOnPassword>& secureOn) {
    std::vector<std::uint8_t> out;
    out.reserve(kMagicPacketSize + 6);
    out.insert(out.end(), 6, 0xFF);
    for (int i = 0; i < 16; ++i)
        out.insert(out.end(), mac.bytes.begin(), mac.bytes.end());
    if (secureOn) {
        auto v = secureOn->view();
        out.insert(out.end(), v.begin(), v.end());
    }
    return out;
}

bool isMagicPacketFor(std::span<const std::uint8_t> data, const MacAddress& mac) noexcept {
    if (data.size() < kMagicPacketSize)
        return false;
    for (std::size_t i = 0; i < 6; ++i)
        if (data[i] != 0xFF)
            return false;
    for (std::size_t r = 0; r < 16; ++r)
        if (!std::equal(mac.bytes.begin(), mac.bytes.end(), data.begin() + 6 + static_cast<std::ptrdiff_t>(r * 6)))
            return false;
    return true;
}

}  // namespace remotewm::wol
