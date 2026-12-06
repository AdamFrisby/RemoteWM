#include "remotewm/vault/vault.h"

#include <sodium.h>

#include <algorithm>
#include <cstring>

#include "remotewm/base/log.h"
#include "remotewm/vault/atomic_file.h"

namespace remotewm::vault {
namespace {
constexpr char kMagic[8] = {'R', 'W', 'M', 'V', 'A', 'U', 'L', 'T'};
// Files written before the RemoteWM rename; accepted on read and rewritten with kMagic on the next save.
constexpr char kLegacyMagic[8] = {'R', 'W', 'S', 'V', 'A', 'U', 'L', 'T'};
constexpr std::size_t kHeaderBytes = 8 + 4 + 16 + 8 + 4;
constexpr std::size_t kRecordFixedBytes = 4 + 1 + 16 + 16 + kNonceBytes + 4;
constexpr std::size_t kMacBytes = 32;
constexpr std::uint32_t kMaxRecords = 65536;
constexpr std::size_t kMaxFileBytes = 256u * 1024 * 1024;
constexpr std::size_t kMaxCiphertext = kMaxSecretBytes + 64 + 16;

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void putBytes(std::vector<std::uint8_t>& out, const std::uint8_t* p, std::size_t n) {
    out.insert(out.end(), p, p + n);
}

struct Reader {
    const std::uint8_t* p;
    std::size_t left;
    bool take(std::uint8_t* dst, std::size_t n) {
        if (n > left)
            return false;
        std::memcpy(dst, p, n);
        p += n;
        left -= n;
        return true;
    }
    bool u32(std::uint32_t& v) {
        std::uint8_t b[4];
        if (!take(b, 4))
            return false;
        v = static_cast<std::uint32_t>(b[0]) | static_cast<std::uint32_t>(b[1]) << 8 |
            static_cast<std::uint32_t>(b[2]) << 16 | static_cast<std::uint32_t>(b[3]) << 24;
        return true;
    }
    bool u64(std::uint64_t& v) {
        std::uint32_t lo = 0, hi = 0;
        if (!u32(lo) || !u32(hi))
            return false;
        v = static_cast<std::uint64_t>(hi) << 32 | lo;
        return true;
    }
};
}  // namespace

struct Vault::Keys {
    SecureBuffer master;
    SecureBuffer record;
    SecureBuffer mac;

    static Result<std::unique_ptr<Keys>> derive(SecureBuffer master) {
        if (master.size() != kVaultKeyBytes)
            return fail(ErrorCode::ProtocolError, "sealed vault key has wrong size");
        auto k = std::make_unique<Keys>();
        auto r = SecureBuffer::allocate(kVaultKeyBytes);
        auto m = SecureBuffer::allocate(kMacBytes);
        if (!r)
            return std::unexpected(r.error());
        if (!m)
            return std::unexpected(m.error());
        crypto_kdf_derive_from_key(r->data(), r->size(), 1, "rwsvrenc", master.data());
        crypto_kdf_derive_from_key(m->data(), m->size(), 2, "rwsvfmac", master.data());
        k->master = std::move(master);
        k->record = std::move(*r);
        k->mac = std::move(*m);
        return k;
    }
};

Vault::Vault(std::filesystem::path file, std::unique_ptr<IKeySealer> sealer, VaultOptions options)
    : file_(std::move(file)), sealer_(std::move(sealer)), options_(options) {}

Vault::~Vault() {
    lock();
}

bool Vault::fileExists() const {
    std::error_code ec;
    return std::filesystem::exists(file_, ec);
}

bool Vault::isUnlocked() const {
    std::lock_guard lock(mutex_);
    return keys_ != nullptr;
}

bool Vault::controllerLocked() const {
    std::lock_guard lock(mutex_);
    return controllerLocked_;
}

void Vault::lockLocked() noexcept {
    keys_.reset();  // SecureBuffer destructors zeroise + unmap
    records_.clear();
    records_.shrink_to_fit();
}

void Vault::lock() noexcept {
    std::lock_guard lock(mutex_);
    if (keys_)
        log::info("vault", "vault.locked");
    lockLocked();
}

Status Vault::persistLocked(const std::vector<SealedRecord>& records, const Keys& keys, std::uint64_t generation) {
    if (records.size() > kMaxRecords)
        return fail(ErrorCode::ResourceExhausted, "too many vault records");
    std::vector<std::uint8_t> out;
    putBytes(out, reinterpret_cast<const std::uint8_t*>(kMagic), 8);
    put32(out, kVaultFormatVersion);
    putBytes(out, vaultId_.bytes.data(), 16);
    put64(out, generation);
    put32(out, static_cast<std::uint32_t>(records.size()));
    for (const auto& r : records) {
        put32(out, r.header.schemaVersion);
        out.push_back(static_cast<std::uint8_t>(r.header.kind));
        putBytes(out, r.header.recordId.value.bytes.data(), 16);
        putBytes(out, r.header.credentialId.value.bytes.data(), 16);
        putBytes(out, r.nonce.data(), r.nonce.size());
        put32(out, static_cast<std::uint32_t>(r.ciphertext.size()));
        putBytes(out, r.ciphertext.data(), r.ciphertext.size());
    }
    std::uint8_t mac[kMacBytes];
    crypto_generichash(mac, sizeof mac, out.data(), out.size(), keys.mac.data(), keys.mac.size());
    putBytes(out, mac, sizeof mac);
    return writeFileAtomic(file_, out);
}

Status Vault::create() {
    std::lock_guard lock(mutex_);
    if (!ensureCryptoInit())
        return fail(ErrorCode::Internal, "libsodium init failed");
    if (!sealer_)
        return fail(ErrorCode::InvalidArgument, "no key sealer");
    if (fileExists())
        return fail(ErrorCode::AlreadyExists, "vault file already exists");
    auto master = SecureBuffer::random(kVaultKeyBytes);
    if (!master)
        return std::unexpected(master.error());
    if (auto st = sealer_->seal(*master); !st)
        return st;
    auto keys = Keys::derive(std::move(*master));
    if (!keys)
        return std::unexpected(keys.error());
    vaultId_ = Uuid::generate();
    if (auto st = persistLocked({}, **keys, 1); !st)
        return st;
    generation_ = 1;
    records_.clear();
    keys_ = std::move(*keys);
    log::info("vault", "vault.created", {{"sealer", sealer_->name()}});
    return {};
}

Status Vault::unlock() {
    std::lock_guard lock(mutex_);
    if (keys_)
        return {};
    if (!ensureCryptoInit())
        return fail(ErrorCode::Internal, "libsodium init failed");
    if (!sealer_)
        return fail(ErrorCode::InvalidArgument, "no key sealer");
    auto bytes = readPrivateFile(file_, kMaxFileBytes);
    if (!bytes)
        return std::unexpected(bytes.error());
    auto master = sealer_->unseal();
    if (!master)
        return std::unexpected(master.error());
    auto keys = Keys::derive(std::move(*master));
    if (!keys)
        return std::unexpected(keys.error());

    if (bytes->size() < kHeaderBytes + kMacBytes ||
        (std::memcmp(bytes->data(), kMagic, 8) != 0 && std::memcmp(bytes->data(), kLegacyMagic, 8) != 0)) {
        return fail(ErrorCode::ProtocolError, "vault file malformed or truncated");
    }
    const std::size_t bodyLen = bytes->size() - kMacBytes;
    std::uint8_t mac[kMacBytes];
    crypto_generichash(mac, sizeof mac, bytes->data(), bodyLen, (*keys)->mac.data(), (*keys)->mac.size());
    if (sodium_memcmp(mac, bytes->data() + bodyLen, kMacBytes) != 0) {
        log::warn("vault", "vault.unlock_failed", {{"reason", "authentication"}});
        return fail(ErrorCode::Unauthenticated, "vault file authentication failed (wrong key, truncated or tampered)");
    }
    Reader rd{bytes->data() + 8, bodyLen - 8};
    std::uint32_t format = 0, count = 0;
    std::uint64_t generation = 0;
    Uuid vaultId;
    if (!rd.u32(format))
        return fail(ErrorCode::ProtocolError, "vault header");
    if (format != kVaultFormatVersion)
        return fail(ErrorCode::Unsupported, "vault format version");
    if (!rd.take(vaultId.bytes.data(), 16) || !rd.u64(generation) || !rd.u32(count) || count > kMaxRecords) {
        return fail(ErrorCode::ProtocolError, "vault header");
    }
    std::vector<SealedRecord> records;
    records.reserve(std::min<std::size_t>(count, rd.left / kRecordFixedBytes));
    for (std::uint32_t i = 0; i < count; ++i) {
        SealedRecord r;
        std::uint8_t kind = 0;
        std::uint32_t len = 0;
        if (!rd.u32(r.header.schemaVersion) || !rd.take(&kind, 1) ||
            !rd.take(r.header.recordId.value.bytes.data(), 16) ||
            !rd.take(r.header.credentialId.value.bytes.data(), 16) || !rd.take(r.nonce.data(), r.nonce.size()) ||
            !rd.u32(len) || len > kMaxCiphertext || len > rd.left || !isValidSecretKind(kind)) {
            return fail(ErrorCode::ProtocolError, "vault record malformed");
        }
        r.header.kind = static_cast<SecretKind>(kind);
        r.ciphertext.resize(len);
        if (len && !rd.take(r.ciphertext.data(), len))
            return fail(ErrorCode::ProtocolError, "vault record malformed");
        records.push_back(std::move(r));
    }
    if (rd.left != 0)
        return fail(ErrorCode::ProtocolError, "trailing bytes in vault file");

    vaultId_ = vaultId;
    generation_ = generation;
    records_ = std::move(records);
    keys_ = std::move(*keys);
    log::info("vault", "vault.unlocked", {{"sealer", sealer_->name()}, {"records", records_.size()}});
    return {};
}

Result<RecordId> Vault::put(const CredentialId& credential, SecretKind kind, const SecureBuffer& secret) {
    std::lock_guard lock(mutex_);
    if (!keys_)
        return fail(ErrorCode::Locked, "vault is locked");
    if (credential.isNil())
        return fail(ErrorCode::InvalidArgument, "nil credential id");
    RecordHeader h;
    h.kind = kind;
    h.recordId = RecordId::generate();  // fresh id per write: old ciphertext cannot be replayed into the slot
    h.credentialId = credential;
    auto sealed = sealRecord(keys_->record, vaultId_, h, secret);
    if (!sealed)
        return std::unexpected(sealed.error());
    auto next = records_;
    std::erase_if(next,
                  [&](const SealedRecord& r) { return r.header.credentialId == credential && r.header.kind == kind; });
    next.push_back(std::move(*sealed));
    if (auto st = persistLocked(next, *keys_, generation_ + 1); !st)
        return std::unexpected(st.error());
    ++generation_;
    records_ = std::move(next);
    log::info("vault", "vault.record_stored", {{"credential", credential.toString()}});
    return h.recordId;
}

Result<SecureBuffer> Vault::get(const CredentialId& credential, SecretKind kind, const AccessRequest& request) {
    std::lock_guard lock(mutex_);
    if (!keys_)
        return fail(ErrorCode::Locked, "vault is locked");
    auto deny = [&](ErrorCode code, const char* reason) -> Result<SecureBuffer> {
        log::warn(
            "vault", "vault.access_denied",
            {{"credential", credential.toString()}, {"endpoint", request.endpoint.toString()}, {"reason", reason}});
        return fail(code, reason);
    };
    // §15.4 / AUTH-005: a worker only ever gets the credential scoped to its endpoint.
    if (request.endpoint.isNil() || std::find(request.allowedEndpoints.begin(), request.allowedEndpoints.end(),
                                              request.endpoint) == request.allowedEndpoints.end()) {
        return deny(ErrorCode::PermissionDenied, "credential not scoped to this endpoint");
    }
    if (controllerLocked_ && (!request.backgroundReconnectAllowed || request.reauthRequiredAfterLock)) {
        return deny(ErrorCode::Locked, "controller is locked");
    }
    if (reauthPending_ && request.reauthRequiredAfterLock) {
        return deny(ErrorCode::Locked, "user presence required after controller lock");
    }
    if (hook_) {
        if (auto st = hook_({credential, kind, request.endpoint, controllerLocked_}); !st) {
            return deny(st.error().code, "denied by access policy hook");
        }
    }
    auto it = std::find_if(records_.begin(), records_.end(), [&](const SealedRecord& r) {
        return r.header.credentialId == credential && r.header.kind == kind;
    });
    if (it == records_.end())
        return fail(ErrorCode::NotFound, "no such secret record");
    return openRecord(keys_->record, vaultId_, *it);
}

Status Vault::remove(const CredentialId& credential, SecretKind kind) {
    std::lock_guard lock(mutex_);
    if (!keys_)
        return fail(ErrorCode::Locked, "vault is locked");
    auto next = records_;
    if (std::erase_if(next, [&](const SealedRecord& r) {
            return r.header.credentialId == credential && r.header.kind == kind;
        }) == 0) {
        return fail(ErrorCode::NotFound, "no such secret record");
    }
    if (auto st = persistLocked(next, *keys_, generation_ + 1); !st)
        return st;
    ++generation_;
    records_ = std::move(next);
    return {};
}

Status Vault::removeCredential(const CredentialId& credential) {
    std::lock_guard lock(mutex_);
    if (!keys_)
        return fail(ErrorCode::Locked, "vault is locked");
    auto next = records_;
    if (std::erase_if(next, [&](const SealedRecord& r) { return r.header.credentialId == credential; }) == 0) {
        return fail(ErrorCode::NotFound, "no such credential");
    }
    if (auto st = persistLocked(next, *keys_, generation_ + 1); !st)
        return st;
    ++generation_;
    records_ = std::move(next);
    return {};
}

Result<std::vector<RecordInfo>> Vault::list() const {
    std::lock_guard lock(mutex_);
    if (!keys_)
        return fail(ErrorCode::Locked, "vault is locked");
    std::vector<RecordInfo> out;
    out.reserve(records_.size());
    for (const auto& r : records_) {
        out.push_back({r.header.recordId, r.header.credentialId, r.header.kind, r.header.schemaVersion});
    }
    return out;
}

Status Vault::rotateKey() {
    std::lock_guard lock(mutex_);
    if (!keys_)
        return fail(ErrorCode::Locked, "vault is locked");
    auto master = SecureBuffer::random(kVaultKeyBytes);
    if (!master)
        return std::unexpected(master.error());
    auto masterForSeal = master->clone();
    if (!masterForSeal)
        return std::unexpected(masterForSeal.error());
    auto keys = Keys::derive(std::move(*master));
    if (!keys)
        return std::unexpected(keys.error());
    std::vector<SealedRecord> next;
    next.reserve(records_.size());
    for (const auto& r : records_) {
        auto plain = openRecord(keys_->record, vaultId_, r);
        if (!plain)
            return std::unexpected(plain.error());
        auto sealed = sealRecord((*keys)->record, vaultId_, r.header, *plain);
        if (!sealed)
            return std::unexpected(sealed.error());
        next.push_back(std::move(*sealed));
    }
    // Seal first, then replace the file; if the file write fails, restore the old sealed key.
    // (A crash exactly between the two steps needs the old key: see module notes.)
    if (auto st = sealer_->seal(*masterForSeal); !st)
        return st;
    if (auto st = persistLocked(next, **keys, generation_ + 1); !st) {
        if (auto back = sealer_->seal(keys_->master); !back) {
            log::error("vault", "vault.rotate_rollback_failed", {{"reason", back.error().message}});
        }
        return st;
    }
    ++generation_;
    records_ = std::move(next);
    keys_ = std::move(*keys);
    log::info("vault", "vault.key_rotated", {{"records", records_.size()}});
    return {};
}

Status Vault::changeSealer(std::unique_ptr<IKeySealer> newSealer) {
    std::lock_guard lock(mutex_);
    if (!keys_)
        return fail(ErrorCode::Locked, "vault is locked");
    if (!newSealer)
        return fail(ErrorCode::InvalidArgument, "no key sealer");
    if (auto st = newSealer->seal(keys_->master); !st)
        return st;
    if (auto st = sealer_->erase(); !st) {
        log::warn("vault", "vault.old_sealer_erase_failed", {{"reason", st.error().message}});
    }
    sealer_ = std::move(newSealer);
    log::info("vault", "vault.sealer_changed", {{"sealer", sealer_->name()}});
    return {};
}

void Vault::setAccessHook(AccessHook hook) {
    std::lock_guard lock(mutex_);
    hook_ = std::move(hook);
}

LockOutcome Vault::onControllerLocked(ControllerLockPolicy policy) {
    std::lock_guard lock(mutex_);
    controllerLocked_ = true;
    reauthPending_ = true;
    LockOutcome out;
    out.disconnectAllSessions = policy == ControllerLockPolicy::DisconnectAll;
    out.disconnectSensitiveSessions = policy != ControllerLockPolicy::ShieldedPersistence;
    if (policy == ControllerLockPolicy::DisconnectAll || options_.alwaysPurgeOnControllerLock)
        lockLocked();
    out.keyRetained = keys_ != nullptr;
    log::info("vault", "vault.controller_locked", {{"key_retained", out.keyRetained}});
    return out;
}

void Vault::onControllerUnlocked() {
    std::lock_guard lock(mutex_);
    controllerLocked_ = false;
}

void Vault::confirmUserPresence() {
    std::lock_guard lock(mutex_);
    if (!controllerLocked_)
        reauthPending_ = false;
}

}  // namespace remotewm::vault
