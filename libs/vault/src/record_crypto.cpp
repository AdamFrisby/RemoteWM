#include "remotewm/vault/record_crypto.h"

#include <sodium.h>

#include <cstring>

namespace remotewm::vault {
namespace {
constexpr std::size_t kPadBlock = 64;
constexpr char kAdDomain[8] = {'R', 'W', 'S', 'V', 'R', 'E', 'C', '1'};
constexpr std::size_t kAdBytes = 8 + 16 + 4 + 1 + 16 + 16;

std::array<std::uint8_t, kAdBytes> buildAd(const Uuid& vaultId, const RecordHeader& h) {
    std::array<std::uint8_t, kAdBytes> ad{};
    std::size_t o = 0;
    std::memcpy(ad.data() + o, kAdDomain, 8);
    o += 8;
    std::memcpy(ad.data() + o, vaultId.bytes.data(), 16);
    o += 16;
    for (int i = 0; i < 4; ++i)
        ad[o++] = static_cast<std::uint8_t>(h.schemaVersion >> (8 * i));
    ad[o++] = static_cast<std::uint8_t>(h.kind);
    std::memcpy(ad.data() + o, h.recordId.value.bytes.data(), 16);
    o += 16;
    std::memcpy(ad.data() + o, h.credentialId.value.bytes.data(), 16);
    return ad;
}
}  // namespace

bool isValidSecretKind(std::uint8_t raw) noexcept {
    return raw >= 1 && raw <= 4;
}

Result<SealedRecord> sealRecord(const SecureBuffer& key, const Uuid& vaultId, const RecordHeader& header,
                                const SecureBuffer& plaintext) {
    if (!ensureCryptoInit())
        return fail(ErrorCode::Internal, "libsodium init failed");
    if (key.size() != kVaultKeyBytes)
        return fail(ErrorCode::InvalidArgument, "bad key size");
    if (plaintext.size() > kMaxSecretBytes)
        return fail(ErrorCode::ResourceExhausted, "secret too large");
    if (header.schemaVersion != kRecordSchemaVersion)
        return fail(ErrorCode::Unsupported, "record schema version");
    if (!isValidSecretKind(static_cast<std::uint8_t>(header.kind)))
        return fail(ErrorCode::InvalidArgument, "secret kind");

    const std::size_t paddedCap = (plaintext.size() / kPadBlock + 1) * kPadBlock;
    auto padded = SecureBuffer::allocate(paddedCap);
    if (!padded)
        return std::unexpected(padded.error());
    if (!plaintext.empty())
        std::memcpy(padded->data(), plaintext.data(), plaintext.size());
    std::size_t paddedLen = 0;
    if (sodium_pad(&paddedLen, padded->data(), plaintext.size(), kPadBlock, paddedCap) != 0 || paddedLen != paddedCap) {
        return fail(ErrorCode::Internal, "padding failed");
    }

    SealedRecord out;
    out.header = header;
    randombytes_buf(out.nonce.data(), out.nonce.size());
    out.ciphertext.resize(paddedLen + crypto_aead_xchacha20poly1305_ietf_ABYTES);
    const auto ad = buildAd(vaultId, header);
    unsigned long long clen = 0;
    crypto_aead_xchacha20poly1305_ietf_encrypt(out.ciphertext.data(), &clen, padded->data(), paddedLen, ad.data(),
                                               ad.size(), nullptr, out.nonce.data(), key.data());
    out.ciphertext.resize(static_cast<std::size_t>(clen));
    return out;
}

Result<SecureBuffer> openRecord(const SecureBuffer& key, const Uuid& vaultId, const SealedRecord& record) {
    if (!ensureCryptoInit())
        return fail(ErrorCode::Internal, "libsodium init failed");
    if (key.size() != kVaultKeyBytes)
        return fail(ErrorCode::InvalidArgument, "bad key size");
    if (record.header.schemaVersion != kRecordSchemaVersion)
        return fail(ErrorCode::Unsupported, "record schema version");
    const std::size_t tag = crypto_aead_xchacha20poly1305_ietf_ABYTES;
    if (record.ciphertext.size() < tag + kPadBlock || record.ciphertext.size() > kMaxSecretBytes + kPadBlock + tag) {
        return fail(ErrorCode::ProtocolError, "ciphertext size out of range");
    }
    auto plain = SecureBuffer::allocate(record.ciphertext.size() - tag);
    if (!plain)
        return std::unexpected(plain.error());
    const auto ad = buildAd(vaultId, record.header);
    unsigned long long mlen = 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(plain->data(), &mlen, nullptr, record.ciphertext.data(),
                                                   record.ciphertext.size(), ad.data(), ad.size(), record.nonce.data(),
                                                   key.data()) != 0) {
        return fail(ErrorCode::Unauthenticated, "record authentication failed");
    }
    std::size_t unpadded = 0;
    if (sodium_unpad(&unpadded, plain->data(), static_cast<std::size_t>(mlen), kPadBlock) != 0) {
        return fail(ErrorCode::ProtocolError, "record padding invalid");
    }
    plain->truncate(unpadded);
    return std::move(*plain);
}

}  // namespace remotewm::vault
