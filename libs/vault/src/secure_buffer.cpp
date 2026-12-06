#include "remotewm/vault/secure_buffer.h"

#include <sodium.h>

#include <cstring>
#include <utility>

namespace remotewm::vault {

bool ensureCryptoInit() noexcept {
    static const bool ok = sodium_init() >= 0;
    return ok;
}

void secureZero(void* p, std::size_t n) noexcept {
    if (p && n)
        sodium_memzero(p, n);
}

SecureBuffer::~SecureBuffer() {
    release();
}

SecureBuffer::SecureBuffer(SecureBuffer&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)) {}

SecureBuffer& SecureBuffer::operator=(SecureBuffer&& other) noexcept {
    if (this != &other) {
        release();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
    }
    return *this;
}

Result<SecureBuffer> SecureBuffer::allocate(std::size_t size) {
    if (!ensureCryptoInit())
        return fail(ErrorCode::Internal, "libsodium init failed");
    SecureBuffer b;
    if (size == 0)
        return b;
    // sodium_malloc: guard pages + canary, attempts mlock and MADV_DONTDUMP.
    void* p = sodium_malloc(size);
    if (!p)
        return fail(ErrorCode::ResourceExhausted, "secure allocation failed");
    sodium_memzero(p, size);
    b.data_ = static_cast<std::uint8_t*>(p);
    b.size_ = size;
    return b;
}

Result<SecureBuffer> SecureBuffer::random(std::size_t size) {
    auto b = allocate(size);
    if (b && size)
        randombytes_buf(b->data_, size);
    return b;
}

Result<SecureBuffer> SecureBuffer::copyFrom(std::span<const std::uint8_t> bytes) {
    auto b = allocate(bytes.size());
    if (b && !bytes.empty())
        std::memcpy(b->data_, bytes.data(), bytes.size());
    return b;
}

Result<SecureBuffer> SecureBuffer::copyFromText(std::string_view text) {
    return copyFrom({reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
}

Result<SecureBuffer> SecureBuffer::clone() const {
    return copyFrom(span());
}

bool SecureBuffer::constantTimeEquals(std::span<const std::uint8_t> other) const noexcept {
    if (other.size() != size_)
        return false;
    if (size_ == 0)
        return true;
    return sodium_memcmp(data_, other.data(), size_) == 0;
}

bool SecureBuffer::constantTimeEquals(const SecureBuffer& other) const noexcept {
    return constantTimeEquals(other.span());
}

void SecureBuffer::wipe() noexcept {
    if (data_)
        sodium_memzero(data_, size_);
}

void SecureBuffer::truncate(std::size_t newSize) noexcept {
    if (newSize >= size_)
        return;
    sodium_memzero(data_ + newSize, size_ - newSize);
    size_ = newSize;
    // Keep data_ so sodium_free still releases the original allocation.
}

void SecureBuffer::release() noexcept {
    if (data_)
        sodium_free(data_);  // zeroises before unmapping
    data_ = nullptr;
    size_ = 0;
}

}  // namespace remotewm::vault
