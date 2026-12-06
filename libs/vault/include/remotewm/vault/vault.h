// Credential vault (design §15, §29.2; AUTH-001..007). A file separate from
// SQLite holding only AEAD ciphertext; non-secret credential metadata (username,
// scopes, policy) lives in libs/storage and is passed in by the caller.
//
// File format v1 (little-endian):
//   "RWMVAULT" (legacy "RWSVAULT" accepted on read) | u32 format=1 | vaultId[16] | u64 generation | u32 count
//   count x { u32 schema | u8 kind | recordId[16] | credentialId[16] | nonce[24] | u32 len | ct[len] }
//   mac[32] = keyed BLAKE2b over everything above (detects record removal/reordering/rollback-in-file)
// Record key and MAC key are derived from the sealed 256-bit vault key (libsodium crypto_kdf).
#pragma once
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"
#include "remotewm/vault/key_sealer.h"
#include "remotewm/vault/record_crypto.h"
#include "remotewm/vault/secure_buffer.h"

namespace remotewm::vault {

inline constexpr std::uint32_t kVaultFormatVersion = 1;

// §14.6 master lock policies.
enum class ControllerLockPolicy { ShieldedPersistence, DisconnectSensitive, DisconnectAll };

struct LockOutcome {
    bool keyRetained = false;                  // vault key still held by the broker
    bool disconnectSensitiveSessions = false;  // caller must drop sensitive transports + their secrets
    bool disconnectAllSessions = false;
};

// §15.4 scope, supplied by the caller from credential-profile metadata.
struct AccessRequest {
    EndpointId endpoint;                           // endpoint the requesting worker serves
    std::span<const EndpointId> allowedEndpoints;  // empty => nobody (fail closed)
    bool backgroundReconnectAllowed = false;       // may be released while the controller is locked
    bool reauthRequiredAfterLock = false;          // needs confirmUserPresence() after a controller lock
};

struct AccessContext {
    CredentialId credential;
    SecretKind kind;
    EndpointId endpoint;
    bool controllerLocked;
};
// Extra policy hook (user presence, audit, worker identity). Non-ok denies.
using AccessHook = std::function<Status(const AccessContext&)>;

struct RecordInfo {
    RecordId recordId;
    CredentialId credentialId;
    SecretKind kind;
    std::uint32_t schemaVersion;
};

struct VaultOptions {
    // §15.8 / enterprise: drop the key on every controller lock regardless of policy.
    bool alwaysPurgeOnControllerLock = false;
};

class Vault {
public:
    Vault(std::filesystem::path file, std::unique_ptr<IKeySealer> sealer, VaultOptions options = {});
    ~Vault();
    Vault(const Vault&) = delete;
    Vault& operator=(const Vault&) = delete;

    bool fileExists() const;
    // Generate a vault key, seal it, write an empty vault. AlreadyExists if the file exists.
    // Leaves the vault unlocked.
    Status create();
    // Unseal the key and load + authenticate the file. Unauthenticated on wrong key/tamper.
    Status unlock();
    // Zeroise and free key material. No plaintext is ever cached by the vault.
    void lock() noexcept;
    bool isUnlocked() const;

    // Upsert the (credential, kind) secret; durable before returning.
    Result<RecordId> put(const CredentialId& credential, SecretKind kind, const SecureBuffer& secret);
    // Scope-checked release. PermissionDenied: endpoint not allowed. Locked: vault/controller
    // locked or user presence required. NotFound: no such record.
    Result<SecureBuffer> get(const CredentialId& credential, SecretKind kind, const AccessRequest& request);
    Status remove(const CredentialId& credential, SecretKind kind);
    Status removeCredential(const CredentialId& credential);  // all kinds
    Result<std::vector<RecordInfo>> list() const;

    // New random vault key; every record re-encrypted with fresh nonces; new key sealed.
    Status rotateKey();
    // Re-seal the current key under a different sealer (e.g. enable the passphrase lock).
    Status changeSealer(std::unique_ptr<IKeySealer> newSealer);

    void setAccessHook(AccessHook hook);
    // Controller lock has priority over everything else (§14.6).
    LockOutcome onControllerLocked(ControllerLockPolicy policy);
    void onControllerUnlocked();
    void confirmUserPresence();  // clears the post-lock re-authorisation requirement
    bool controllerLocked() const;

private:
    struct Keys;
    Status persistLocked(const std::vector<SealedRecord>& records, const Keys& keys, std::uint64_t generation);
    void lockLocked() noexcept;

    std::filesystem::path file_;
    std::unique_ptr<IKeySealer> sealer_;
    VaultOptions options_;
    mutable std::mutex mutex_;
    std::unique_ptr<Keys> keys_;
    Uuid vaultId_{};
    std::uint64_t generation_ = 0;
    std::vector<SealedRecord> records_;
    AccessHook hook_;
    bool controllerLocked_ = false;
    bool reauthPending_ = false;
};

}  // namespace remotewm::vault
