// Per-record AEAD (design §15.2 item 3, §29.2): XChaCha20-Poly1305-IETF with a
// random 192-bit nonce. Associated data binds the record to its vault, record
// id, credential id, kind and schema version so ciphertexts cannot be swapped
// between records, credentials or vaults.
#pragma once
#include <array>
#include <cstdint>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"
#include "remotewm/vault/secure_buffer.h"

namespace remotewm::vault {

inline constexpr std::uint32_t kRecordSchemaVersion = 1;
inline constexpr std::size_t kVaultKeyBytes = 32;
inline constexpr std::size_t kNonceBytes = 24;
inline constexpr std::size_t kMaxSecretBytes = 256 * 1024;  // key blobs included

enum class SecretKind : std::uint8_t {
    Password = 1,      // RDP / OS account password
    DomainSecret = 2,  // optional domain/realm-bound secret
    VncPassword = 3,   // may differ from the OS account (§15.6)
    KeyMaterial = 4,   // opaque key blob (private key, client cert key, ...)
};
bool isValidSecretKind(std::uint8_t raw) noexcept;

using RecordId = TypedId<struct VaultRecordIdTag>;

struct RecordHeader {
    std::uint32_t schemaVersion = kRecordSchemaVersion;
    SecretKind kind = SecretKind::Password;
    RecordId recordId;
    CredentialId credentialId;
    bool operator==(const RecordHeader&) const = default;
};

struct SealedRecord {
    RecordHeader header;
    std::array<std::uint8_t, kNonceBytes> nonce{};
    std::vector<std::uint8_t> ciphertext;  // padded plaintext + 16-byte tag
};

// `key` must be kVaultKeyBytes. Plaintext is length-padded (ISO/IEC 7816-4, 64-byte
// blocks) before encryption so ciphertext length does not reveal password length.
Result<SealedRecord> sealRecord(const SecureBuffer& key, const Uuid& vaultId,
                                const RecordHeader& header, const SecureBuffer& plaintext);
// Unauthenticated on any tamper / wrong key / wrong binding. Never returns partial plaintext.
Result<SecureBuffer> openRecord(const SecureBuffer& key, const Uuid& vaultId,
                                const SealedRecord& record);

}  // namespace remotewm::vault
