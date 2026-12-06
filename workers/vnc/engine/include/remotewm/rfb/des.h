// DES (FIPS 46-3) implemented from the standard, for legacy VNC Authentication only
// (RFC 6143 §7.2.2). Not a transport cipher; never treat it as encryption (design §26.4).
#pragma once
#include <array>
#include <cstdint>
#include <span>

namespace remotewm::rfb {

class Des {
public:
    explicit Des(const std::array<std::uint8_t, 8>& key) noexcept;
    ~Des();
    void encryptBlock(const std::uint8_t in[8], std::uint8_t out[8]) const noexcept;
    void decryptBlock(const std::uint8_t in[8], std::uint8_t out[8]) const noexcept;

private:
    std::array<std::uint64_t, 16> subkeys_{};
};

// VNC Authentication response: password truncated/zero-padded to 8 bytes, each key byte
// bit-reversed (the historical VNC quirk), then the 16-byte challenge is DES-ECB encrypted.
void vncAuthResponse(std::span<const std::uint8_t> password, const std::uint8_t challenge[16],
                     std::uint8_t response[16]) noexcept;

void secureZero(void* p, std::size_t n) noexcept;

}  // namespace remotewm::rfb
