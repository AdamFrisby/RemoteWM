// Secret-bearing memory (design §15.2 items 6-7, §32.5, AUTH-007).
// Backed by sodium_malloc: mlock'd where the OS allows, guard pages, canary,
// zeroised on free. Move-only; deliberately no std::string conversion.
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "remotewm/base/result.h"

namespace remotewm::vault {

class SecureBuffer {
public:
    SecureBuffer() noexcept = default;
    ~SecureBuffer();
    SecureBuffer(SecureBuffer&& other) noexcept;
    SecureBuffer& operator=(SecureBuffer&& other) noexcept;
    SecureBuffer(const SecureBuffer&) = delete;
    SecureBuffer& operator=(const SecureBuffer&) = delete;

    static Result<SecureBuffer> allocate(std::size_t size);  // zero-filled
    static Result<SecureBuffer> random(std::size_t size);    // CSPRNG-filled
    static Result<SecureBuffer> copyFrom(std::span<const std::uint8_t> bytes);
    // Ingest only (e.g. from a prompt). The caller still owns/zeroises the source.
    static Result<SecureBuffer> copyFromText(std::string_view text);

    Result<SecureBuffer> clone() const;  // explicit copy

    std::uint8_t* data() noexcept { return data_; }
    const std::uint8_t* data() const noexcept { return data_; }
    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    std::span<std::uint8_t> span() noexcept { return {data_, size_}; }
    std::span<const std::uint8_t> span() const noexcept { return {data_, size_}; }

    // Constant-time for equal sizes; size mismatch returns false (size is not secret).
    bool constantTimeEquals(const SecureBuffer& other) const noexcept;
    bool constantTimeEquals(std::span<const std::uint8_t> other) const noexcept;

    void wipe() noexcept;     // zero contents, keep allocation
    void release() noexcept;  // zero + free; becomes empty
    // Logical shrink (no reallocation); the tail is zeroised.
    void truncate(std::size_t newSize) noexcept;

private:
    std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
};

// Zeroise arbitrary memory in a way the optimiser cannot elide.
void secureZero(void* p, std::size_t n) noexcept;
// Idempotent libsodium initialisation; false if libsodium cannot initialise.
bool ensureCryptoInit() noexcept;

}  // namespace remotewm::vault
