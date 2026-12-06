// Vault-key sealing (design §15.2 item 2, §15.8, AUTH-002).
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "remotewm/base/result.h"
#include "remotewm/vault/secure_buffer.h"

namespace remotewm::vault {

class IKeySealer {
public:
    virtual ~IKeySealer() = default;
    virtual std::string_view name() const noexcept = 0;
    // Persist `vaultKey` under this sealer, replacing any previous sealed key.
    virtual Status seal(const SecureBuffer& vaultKey) = 0;
    // NotFound: nothing sealed. Unauthenticated: wrong passphrase / tampered blob.
    // Locked / Unavailable: the OS store is locked or absent.
    virtual Result<SecureBuffer> unseal() = 0;
    virtual Status erase() = 0;
};

// (1) Linux Secret Service via libsecret: the vault key lives in the user's
// default (login) keyring, which the OS session unlocks ("one unlock", §15.1).
class SecretServiceSealer final : public IKeySealer {
public:
    // `vaultName` distinguishes vaults/profiles (lookup attribute; not secret).
    explicit SecretServiceSealer(std::string vaultName = "default");
    // Ok if a Secret Service is reachable on the session bus. Unsupported when
    // built without libsecret; Unavailable when no bus/service is running.
    static Status probe();
    std::string_view name() const noexcept override { return "secret-service"; }
    Status seal(const SecureBuffer& vaultKey) override;
    Result<SecureBuffer> unseal() override;
    Status erase() override;

private:
    std::string vaultName_;
};

#ifdef _WIN32
// (1b) Windows DPAPI (ADR 0016): CryptProtectData in the user scope with application entropy; the blob is kept in
// `blobFile` (private to the user). Bound to the user's logon secret: an administrator password reset loses it.
class DpapiSealer final : public IKeySealer {
public:
    explicit DpapiSealer(std::filesystem::path blobFile);
    std::string_view name() const noexcept override { return "dpapi"; }
    Status seal(const SecureBuffer& vaultKey) override;
    Result<SecureBuffer> unseal() override;
    Status erase() override;

private:
    std::filesystem::path file_;
};
#endif

// The platform's own secure store: Secret Service (Linux), DPAPI (Windows; blob at <dataDir>/vault.key.dpapi).
// probeOsKeySealer(): Ok when it can be used now. osKeySealerName(): "Secret Service" / "DPAPI" for messages.
Status probeOsKeySealer();
std::unique_ptr<IKeySealer> makeOsKeySealer(const std::filesystem::path& dataDir, std::string vaultName = "default");
const char* osKeySealerName() noexcept;

// (2) Passphrase: Argon2id (libsodium pwhash) -> XChaCha20-Poly1305 key wrap,
// stored in a 0600 file. For the optional independent vault lock and headless use.
struct Argon2Params {
    std::uint64_t opsLimit;
    std::uint64_t memLimitBytes;
    static Argon2Params interactive() noexcept;  // libsodium INTERACTIVE
    static Argon2Params moderate() noexcept;     // libsodium MODERATE (default)
    static Argon2Params minimumForTests() noexcept;
};
using PassphraseProvider = std::function<Result<SecureBuffer>()>;

class PassphraseSealer final : public IKeySealer {
public:
    PassphraseSealer(std::filesystem::path sealedKeyFile, PassphraseProvider provider,
                     Argon2Params params = Argon2Params::moderate());
    std::string_view name() const noexcept override { return "passphrase"; }
    Status seal(const SecureBuffer& vaultKey) override;
    Result<SecureBuffer> unseal() override;
    Status erase() override;

private:
    std::filesystem::path file_;
    PassphraseProvider provider_;
    Argon2Params params_;
};

// (3) In-memory sealer for tests only: nothing persists beyond the process.
class MemoryKeySealer final : public IKeySealer {
public:
    std::string_view name() const noexcept override { return "memory-test"; }
    Status seal(const SecureBuffer& vaultKey) override;
    Result<SecureBuffer> unseal() override;
    Status erase() override;
    void setUnavailable(bool unavailable) noexcept { unavailable_ = unavailable; }

private:
    SecureBuffer key_;
    bool has_ = false;
    bool unavailable_ = false;
};

enum class SealerPreference {
    OsSecureStore,  // default: Secret Service; error if absent
    Passphrase,     // explicit user/enterprise choice (§15.8) or headless
};
struct SealerOptions {
    SealerPreference preference = SealerPreference::OsSecureStore;
    std::string vaultName = "default";
    std::filesystem::path dataDir;            // OsSecureStore on Windows: where the DPAPI blob lives
    std::filesystem::path passphraseKeyFile;  // required for Passphrase
    PassphraseProvider passphraseProvider;    // required for Passphrase
    Argon2Params argon2 = Argon2Params::moderate();
};
// Never falls back silently: OsSecureStore without a reachable Secret Service is
// ErrorCode::Unavailable (or Unsupported) with an actionable message; there is no
// plaintext or implicit-passphrase fallback.
Result<std::unique_ptr<IKeySealer>> selectSealer(const SealerOptions& options);

}  // namespace remotewm::vault
