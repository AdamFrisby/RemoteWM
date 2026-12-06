#include <sodium.h>

#include <cerrno>
#include <cstring>
#include <vector>

#include "remotewm/base/log.h"
#include "remotewm/vault/atomic_file.h"
#include "remotewm/vault/key_sealer.h"
#include "remotewm/vault/record_crypto.h"

namespace remotewm::vault {
namespace {
constexpr char kSealMagic[8] = {'R', 'W', 'M', 'K', 'S', 'E', 'A', 'L'};
// Sealed key files written before the RemoteWM rename (the magic is AEAD associated data, so it is read as stored).
constexpr char kLegacySealMagic[8] = {'R', 'W', 'S', 'K', 'S', 'E', 'A', 'L'};
constexpr std::uint32_t kSealVersion = 1;
constexpr std::size_t kSaltBytes = crypto_pwhash_SALTBYTES;  // 16
constexpr std::size_t kSealAdBytes = 8 + 4 + 8 + 8 + kSaltBytes;
constexpr std::size_t kSealFileBytes =
    kSealAdBytes + kNonceBytes + kVaultKeyBytes + crypto_aead_xchacha20poly1305_ietf_ABYTES;
// Bounds on attacker-controlled KDF cost read from disk (DoS guard, §32.5).
constexpr std::uint64_t kMaxOps = 16;
constexpr std::uint64_t kMaxMem = 2ull * 1024 * 1024 * 1024;

void putLe(std::uint8_t* p, std::uint64_t v, int n) {
    for (int i = 0; i < n; ++i)
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
std::uint64_t getLe(const std::uint8_t* p, int n) {
    std::uint64_t v = 0;
    for (int i = 0; i < n; ++i)
        v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    return v;
}

Result<SecureBuffer> deriveKek(const SecureBuffer& pass, const std::uint8_t* salt, const Argon2Params& p) {
    auto kek = SecureBuffer::allocate(kVaultKeyBytes);
    if (!kek)
        return kek;
    if (crypto_pwhash(kek->data(), kek->size(), reinterpret_cast<const char*>(pass.data()), pass.size(), salt,
                      p.opsLimit, static_cast<std::size_t>(p.memLimitBytes), crypto_pwhash_ALG_ARGON2ID13) != 0) {
        return fail(ErrorCode::ResourceExhausted, "Argon2id key derivation failed (memory limit?)");
    }
    return kek;
}
}  // namespace

Argon2Params Argon2Params::interactive() noexcept {
    return {crypto_pwhash_OPSLIMIT_INTERACTIVE, crypto_pwhash_MEMLIMIT_INTERACTIVE};
}
Argon2Params Argon2Params::moderate() noexcept {
    return {crypto_pwhash_OPSLIMIT_MODERATE, crypto_pwhash_MEMLIMIT_MODERATE};
}
Argon2Params Argon2Params::minimumForTests() noexcept {
    return {crypto_pwhash_OPSLIMIT_MIN, crypto_pwhash_MEMLIMIT_MIN};
}

PassphraseSealer::PassphraseSealer(std::filesystem::path sealedKeyFile, PassphraseProvider provider,
                                   Argon2Params params)
    : file_(std::move(sealedKeyFile)), provider_(std::move(provider)), params_(params) {}

Status PassphraseSealer::seal(const SecureBuffer& vaultKey) {
    if (!ensureCryptoInit())
        return fail(ErrorCode::Internal, "libsodium init failed");
    if (vaultKey.size() != kVaultKeyBytes)
        return fail(ErrorCode::InvalidArgument, "bad vault key size");
    if (!provider_)
        return fail(ErrorCode::InvalidArgument, "no passphrase provider");
    if (params_.opsLimit < crypto_pwhash_OPSLIMIT_MIN || params_.opsLimit > kMaxOps ||
        params_.memLimitBytes < crypto_pwhash_MEMLIMIT_MIN || params_.memLimitBytes > kMaxMem) {
        return fail(ErrorCode::InvalidArgument, "Argon2 parameters out of range");
    }
    auto pass = provider_();
    if (!pass)
        return std::unexpected(pass.error());
    if (pass->empty())
        return fail(ErrorCode::InvalidArgument, "empty passphrase refused");

    std::vector<std::uint8_t> blob(kSealFileBytes);
    std::uint8_t* p = blob.data();
    std::memcpy(p, kSealMagic, 8);
    putLe(p + 8, kSealVersion, 4);
    putLe(p + 12, params_.opsLimit, 8);
    putLe(p + 20, params_.memLimitBytes, 8);
    randombytes_buf(p + 28, kSaltBytes);
    std::uint8_t* nonce = p + kSealAdBytes;
    randombytes_buf(nonce, kNonceBytes);
    auto kek = deriveKek(*pass, p + 28, params_);
    if (!kek)
        return std::unexpected(kek.error());
    unsigned long long clen = 0;
    crypto_aead_xchacha20poly1305_ietf_encrypt(nonce + kNonceBytes, &clen, vaultKey.data(), vaultKey.size(), p,
                                               kSealAdBytes, nullptr, nonce, kek->data());
    return writeFileAtomic(file_, blob);
}

Result<SecureBuffer> PassphraseSealer::unseal() {
    if (!ensureCryptoInit())
        return fail(ErrorCode::Internal, "libsodium init failed");
    if (!provider_)
        return fail(ErrorCode::InvalidArgument, "no passphrase provider");
    auto blob = readPrivateFile(file_, 4096);
    if (!blob)
        return std::unexpected(blob.error());
    if (blob->size() != kSealFileBytes ||
        (std::memcmp(blob->data(), kSealMagic, 8) != 0 && std::memcmp(blob->data(), kLegacySealMagic, 8) != 0)) {
        return fail(ErrorCode::ProtocolError, "sealed key file malformed");
    }
    const std::uint8_t* p = blob->data();
    if (getLe(p + 8, 4) != kSealVersion)
        return fail(ErrorCode::Unsupported, "sealed key file version");
    Argon2Params params{getLe(p + 12, 8), getLe(p + 20, 8)};
    if (params.opsLimit < crypto_pwhash_OPSLIMIT_MIN || params.opsLimit > kMaxOps ||
        params.memLimitBytes < crypto_pwhash_MEMLIMIT_MIN || params.memLimitBytes > kMaxMem) {
        return fail(ErrorCode::ProtocolError, "sealed key file KDF parameters out of range");
    }
    auto pass = provider_();
    if (!pass)
        return std::unexpected(pass.error());
    auto kek = deriveKek(*pass, p + 28, params);
    if (!kek)
        return std::unexpected(kek.error());
    auto key = SecureBuffer::allocate(kVaultKeyBytes);
    if (!key)
        return key;
    const std::uint8_t* nonce = p + kSealAdBytes;
    unsigned long long mlen = 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(key->data(), &mlen, nullptr, nonce + kNonceBytes,
                                                   kSealFileBytes - kSealAdBytes - kNonceBytes, p, kSealAdBytes, nonce,
                                                   kek->data()) != 0 ||
        mlen != kVaultKeyBytes) {
        return fail(ErrorCode::Unauthenticated, "wrong passphrase or sealed key tampered");
    }
    return key;
}

Status PassphraseSealer::erase() {
    std::error_code ec;
    std::filesystem::remove(file_, ec);
    if (ec)
        return fail(ErrorCode::IoError, "unlink sealed key file");
    return {};
}

Status MemoryKeySealer::seal(const SecureBuffer& vaultKey) {
    if (unavailable_)
        return fail(ErrorCode::Unavailable, "test sealer unavailable");
    auto c = vaultKey.clone();
    if (!c)
        return std::unexpected(c.error());
    key_ = std::move(*c);
    has_ = true;
    return {};
}
Result<SecureBuffer> MemoryKeySealer::unseal() {
    if (unavailable_)
        return fail(ErrorCode::Unavailable, "test sealer unavailable");
    if (!has_)
        return fail(ErrorCode::NotFound, "no sealed key");
    return key_.clone();
}
Status MemoryKeySealer::erase() {
    key_.release();
    has_ = false;
    return {};
}

#ifdef _WIN32
Status probeOsKeySealer() {
    return {};
}
std::unique_ptr<IKeySealer> makeOsKeySealer(const std::filesystem::path& dataDir, std::string /*vaultName*/) {
    return std::make_unique<DpapiSealer>(dataDir / "vault.key.dpapi");
}
const char* osKeySealerName() noexcept {
    return "DPAPI";
}
#else
Status probeOsKeySealer() {
    return SecretServiceSealer::probe();
}
std::unique_ptr<IKeySealer> makeOsKeySealer(const std::filesystem::path& /*dataDir*/, std::string vaultName) {
    return std::make_unique<SecretServiceSealer>(std::move(vaultName));
}
const char* osKeySealerName() noexcept {
    return "Secret Service";
}
#endif

Result<std::unique_ptr<IKeySealer>> selectSealer(const SealerOptions& options) {
    switch (options.preference) {
        case SealerPreference::OsSecureStore: {
            if (auto st = probeOsKeySealer(); !st) {
                log::warn("vault", "sealer.os_store_unavailable", {{"reason", st.error().message}});
                return fail(st.error().code,
                            std::string("No OS secret store (") + osKeySealerName() +
                                ") is available: " + st.error().message +
                                ". Credentials will not be saved. Start a keyring service or explicitly "
                                "enable the RemoteWM passphrase vault lock.");
            }
            return makeOsKeySealer(options.dataDir, options.vaultName);
        }
        case SealerPreference::Passphrase:
            if (options.passphraseKeyFile.empty() || !options.passphraseProvider) {
                return fail(ErrorCode::InvalidArgument, "passphrase sealer needs a key file and a passphrase provider");
            }
            return std::make_unique<PassphraseSealer>(options.passphraseKeyFile, options.passphraseProvider,
                                                      options.argon2);
    }
    return fail(ErrorCode::InvalidArgument, "unknown sealer preference");
}

}  // namespace remotewm::vault
