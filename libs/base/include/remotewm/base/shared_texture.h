#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace remotewm {
// Optional frame-ring extension. Never accept handle values or arbitrary object names from a worker.
struct SharedTexture {
    std::array<std::uint8_t, 16> nonce{};
    std::uint64_t key = 0;
    std::uint32_t gpuOnly = 0;

    std::wstring name() const {
        std::wstring out = L"Local\\RemoteWM-video-";
        constexpr wchar_t digits[] = L"0123456789abcdef";
        for (auto byte : nonce) {
            out += digits[byte >> 4];
            out += digits[byte & 15];
        }
        return out;
    }
};
}  // namespace remotewm
