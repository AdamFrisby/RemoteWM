// remotewm::vault tests. Requirement mapping (design §37.5):
//   AUTH-001 stored only through the broker ........ Vault.PutGet*, Vault.Persists*
//   AUTH-002 vault key sealed via native store ...... SecretService.*, Sealer.Select*, Passphrase.*
//   AUTH-003 no plaintext at rest ................... Scan.*
//   AUTH-004 no secrets in logs/argv/env ............ Scan.LogsNeverContainSecret, OneShot.* (fd only)
//   AUTH-005 worker gets only its credential ........ Scope.*
//   AUTH-006 authenticated one-shot local IPC ....... OneShot.*
//   AUTH-007 buffers zeroised ....................... SecureBuffer.*, Vault.Lock*
//   AUTH-015 user-presence re-authorisation ......... ControllerLock.*
#include "remotewm/vault/vault.h"

#include <gtest/gtest.h>

#ifdef _WIN32
#include <windows.h>
// after windows.h
#include <aclapi.h>
#else
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "remotewm/base/log.h"
#include "remotewm/vault/atomic_file.h"
#include "remotewm/vault/key_sealer.h"
#include "remotewm/vault/one_shot_channel.h"
#include "remotewm/vault/record_crypto.h"
#include "remotewm/vault/secure_buffer.h"

using namespace remotewm;
using namespace remotewm::vault;
namespace fs = std::filesystem;

namespace {

const std::string kSecret = "correct-horse-battery-staple-9f3a!";

SecureBuffer sb(std::string_view s) {
    return std::move(*SecureBuffer::copyFromText(s));
}
bool eq(const SecureBuffer& b, std::string_view s) {
    return b.constantTimeEquals({reinterpret_cast<const std::uint8_t*>(s.data()), s.size()});
}
std::vector<std::uint8_t> slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
void spit(const fs::path& p, const std::vector<std::uint8_t>& b) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}
bool contains(const std::vector<std::uint8_t>& hay, std::string_view needle) {
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end()) != hay.end();
}

class TempDir : public ::testing::Test {
protected:
    void SetUp() override {
#ifdef _WIN32
        dir = fs::temp_directory_path() / ("remotewm-vault-" + Uuid::generate().toString());
        ASSERT_TRUE(fs::create_directories(dir));
#else
        std::string tmpl = (fs::temp_directory_path() / "remotewm-vault-XXXXXX").string();
        ASSERT_NE(::mkdtemp(tmpl.data()), nullptr);
        dir = tmpl;
#endif
        file = dir / "vault.remotewmv";
    }
    void TearDown() override {
        testhooks::failNextWriteAfter(std::nullopt);
        testhooks::leavePartialTempOnFault(false);
        fs::remove_all(dir);
    }
    // Vault with a shared in-memory sealer that outlives individual Vault objects.
    struct SharedSealer : IKeySealer {
        explicit SharedSealer(MemoryKeySealer* s) : inner(s) {}
        std::string_view name() const noexcept override { return "shared-memory-test"; }
        Status seal(const SecureBuffer& k) override { return inner->seal(k); }
        Result<SecureBuffer> unseal() override { return inner->unseal(); }
        Status erase() override { return inner->erase(); }
        MemoryKeySealer* inner;
    };
    std::unique_ptr<Vault> open() { return std::make_unique<Vault>(file, std::make_unique<SharedSealer>(&mem)); }
    AccessRequest req(const EndpointId& ep) {
        allow = {ep};
        return AccessRequest{ep, allow, false, false};
    }
    fs::path dir, file;
    MemoryKeySealer mem;
    std::vector<EndpointId> allow;
};
using VaultTest = TempDir;
using ScopeTest = TempDir;
using ControllerLockTest = TempDir;
using ScanTest = TempDir;
using AtomicTest = TempDir;
using PassphraseTest = TempDir;

struct Fixture {
    SecureBuffer key = std::move(*SecureBuffer::random(kVaultKeyBytes));
    Uuid vaultId = Uuid::generate();
    RecordHeader header{kRecordSchemaVersion, SecretKind::Password, RecordId::generate(), CredentialId::generate()};
};

}  // namespace

// ---------- SecureBuffer (AUTH-007) ----------

TEST(SecureBuffer, MoveOnlyAndNoStringConversion) {
    static_assert(!std::is_copy_constructible_v<SecureBuffer>);
    static_assert(!std::is_copy_assignable_v<SecureBuffer>);
    static_assert(std::is_nothrow_move_constructible_v<SecureBuffer>);
    static_assert(!std::is_convertible_v<SecureBuffer, std::string>);
    static_assert(!std::is_constructible_v<std::string, SecureBuffer>);
    SecureBuffer a = sb("abc");
    SecureBuffer b = std::move(a);
    EXPECT_TRUE(a.empty());  // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(a.data(), nullptr);
    EXPECT_TRUE(eq(b, "abc"));
}

TEST(SecureBuffer, WipeZeroisesAndCompareIsExact) {
    SecureBuffer a = sb(kSecret);
    SecureBuffer b = sb(kSecret);
    EXPECT_TRUE(a.constantTimeEquals(b));
    EXPECT_FALSE(a.constantTimeEquals(sb(kSecret + "x")));
    b.data()[3] ^= 1;
    EXPECT_FALSE(a.constantTimeEquals(b));
    a.wipe();
    EXPECT_EQ(a.size(), kSecret.size());
    EXPECT_TRUE(std::all_of(a.span().begin(), a.span().end(), [](std::uint8_t c) { return c == 0; }));
    a.release();
    EXPECT_TRUE(a.empty());
    auto r = SecureBuffer::random(32);
    ASSERT_TRUE(r);
    EXPECT_FALSE(std::all_of(r->span().begin(), r->span().end(), [](std::uint8_t c) { return c == 0; }));
}

// ---------- Record AEAD ----------

TEST(RecordAead, RoundTripIncludingEmptyAndLarge) {
    Fixture f;
    for (std::size_t n : {std::size_t{0}, std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{5000}}) {
        std::string s(n, 'k');
        auto sealed = sealRecord(f.key, f.vaultId, f.header, sb(s));
        ASSERT_TRUE(sealed) << sealed.error().message;
        EXPECT_EQ(sealed->ciphertext.size() % 64, 16u);  // padded: length does not leak
        auto plain = openRecord(f.key, f.vaultId, *sealed);
        ASSERT_TRUE(plain) << plain.error().message;
        EXPECT_TRUE(eq(*plain, s));
    }
}

TEST(RecordAead, NoncesAreRandomPerSeal) {
    Fixture f;
    auto a = sealRecord(f.key, f.vaultId, f.header, sb(kSecret));
    auto b = sealRecord(f.key, f.vaultId, f.header, sb(kSecret));
    ASSERT_TRUE(a && b);
    EXPECT_NE(a->nonce, b->nonce);
    EXPECT_NE(a->ciphertext, b->ciphertext);
}

TEST(RecordAead, EveryCiphertextAndNonceBitFlipDetected) {
    Fixture f;
    auto sealed = sealRecord(f.key, f.vaultId, f.header, sb(kSecret));
    ASSERT_TRUE(sealed);
    for (std::size_t i = 0; i < sealed->ciphertext.size(); ++i) {
        auto t = *sealed;
        t.ciphertext[i] ^= static_cast<std::uint8_t>(1u << (i % 8));
        auto r = openRecord(f.key, f.vaultId, t);
        ASSERT_FALSE(r) << "ciphertext byte " << i;
        EXPECT_EQ(r.error().code, ErrorCode::Unauthenticated);
    }
    for (std::size_t i = 0; i < sealed->nonce.size(); ++i) {
        auto t = *sealed;
        t.nonce[i] ^= 0x80;
        ASSERT_FALSE(openRecord(f.key, f.vaultId, t)) << "nonce byte " << i;
    }
    auto trunc = *sealed;
    trunc.ciphertext.pop_back();
    EXPECT_FALSE(openRecord(f.key, f.vaultId, trunc));
}

TEST(RecordAead, AssociatedDataBindingDetected) {
    Fixture f;
    auto sealed = sealRecord(f.key, f.vaultId, f.header, sb(kSecret));
    ASSERT_TRUE(sealed);
    auto t = *sealed;
    t.header.recordId = RecordId::generate();
    EXPECT_FALSE(openRecord(f.key, f.vaultId, t));
    t = *sealed;
    t.header.credentialId = CredentialId::generate();
    EXPECT_FALSE(openRecord(f.key, f.vaultId, t));
    t = *sealed;
    t.header.kind = SecretKind::VncPassword;
    EXPECT_FALSE(openRecord(f.key, f.vaultId, t));
    t = *sealed;
    t.header.credentialId.value.bytes[0] ^= 1;  // single AD bit
    EXPECT_FALSE(openRecord(f.key, f.vaultId, t));
    t = *sealed;
    t.header.schemaVersion = 2;  // unknown schema is refused outright
    EXPECT_FALSE(openRecord(f.key, f.vaultId, t));
    EXPECT_FALSE(openRecord(f.key, Uuid::generate(), *sealed));  // other vault
    EXPECT_TRUE(openRecord(f.key, f.vaultId, *sealed));
}

TEST(RecordAead, WrongKeyRejected) {
    Fixture f;
    auto sealed = sealRecord(f.key, f.vaultId, f.header, sb(kSecret));
    ASSERT_TRUE(sealed);
    auto other = SecureBuffer::random(kVaultKeyBytes);
    auto r = openRecord(*other, f.vaultId, *sealed);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::Unauthenticated);
    EXPECT_FALSE(openRecord(sb("short"), f.vaultId, *sealed));
}

TEST(RecordAead, SwappingCiphertextBetweenRecordsRejected) {
    Fixture f;
    RecordHeader h2 = f.header;
    h2.recordId = RecordId::generate();
    h2.credentialId = CredentialId::generate();
    auto a = sealRecord(f.key, f.vaultId, f.header, sb("secret-A"));
    auto b = sealRecord(f.key, f.vaultId, h2, sb("secret-B"));
    ASSERT_TRUE(a && b);
    std::swap(a->nonce, b->nonce);
    std::swap(a->ciphertext, b->ciphertext);  // attacker moves B's secret under A's ids
    EXPECT_FALSE(openRecord(f.key, f.vaultId, *a));
    EXPECT_FALSE(openRecord(f.key, f.vaultId, *b));
}

// ---------- Vault ----------

TEST_F(VaultTest, PutGetRemoveListAllKinds) {
    auto v = open();
    ASSERT_TRUE(v->create());
    EXPECT_TRUE(v->isUnlocked());
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    ASSERT_TRUE(v->put(cred, SecretKind::DomainSecret, sb("dom")));
    ASSERT_TRUE(v->put(cred, SecretKind::VncPassword, sb("vncpw")));
    ASSERT_TRUE(v->put(cred, SecretKind::KeyMaterial, sb(std::string(3000, '\x07'))));
    auto first = v->list();
    ASSERT_TRUE(first);
    EXPECT_EQ(first->size(), 4u);
    auto got = v->get(cred, SecretKind::Password, req(ep));
    ASSERT_TRUE(got) << got.error().message;
    EXPECT_TRUE(eq(*got, kSecret));
    // upsert replaces and re-ids
    auto id2 = v->put(cred, SecretKind::Password, sb("new-password"));
    ASSERT_TRUE(id2);
    EXPECT_EQ(v->list()->size(), 4u);
    EXPECT_TRUE(eq(*v->get(cred, SecretKind::Password, req(ep)), "new-password"));
    ASSERT_TRUE(v->remove(cred, SecretKind::VncPassword));
    EXPECT_EQ(v->get(cred, SecretKind::VncPassword, req(ep)).error().code, ErrorCode::NotFound);
    ASSERT_TRUE(v->removeCredential(cred));
    EXPECT_TRUE(v->list()->empty());
    EXPECT_EQ(v->create().error().code, ErrorCode::AlreadyExists);
}

TEST_F(VaultTest, PersistsAcrossRestartAndUnlock) {  // M0.6 "restart and unlock works"
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    {
        auto v = open();
        ASSERT_TRUE(v->create());
        ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    }
    auto v = open();
    EXPECT_FALSE(v->isUnlocked());
    EXPECT_EQ(v->get(cred, SecretKind::Password, req(ep)).error().code, ErrorCode::Locked);
    ASSERT_TRUE(v->unlock());
    EXPECT_TRUE(eq(*v->get(cred, SecretKind::Password, req(ep)), kSecret));
}

TEST_F(VaultTest, LockDropsKeysAndRefusesEverything) {  // AUTH-007
    auto v = open();
    ASSERT_TRUE(v->create());
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    v->lock();
    EXPECT_FALSE(v->isUnlocked());
    EXPECT_EQ(v->get(cred, SecretKind::Password, req(ep)).error().code, ErrorCode::Locked);
    EXPECT_EQ(v->put(cred, SecretKind::Password, sb("x")).error().code, ErrorCode::Locked);
    EXPECT_EQ(v->list().error().code, ErrorCode::Locked);
    EXPECT_EQ(v->remove(cred, SecretKind::Password).error().code, ErrorCode::Locked);
    EXPECT_EQ(v->rotateKey().error().code, ErrorCode::Locked);
    // If the OS store is gone (session locked), unlock fails honestly and stays locked.
    mem.setUnavailable(true);
    EXPECT_EQ(v->unlock().error().code, ErrorCode::Unavailable);
    EXPECT_FALSE(v->isUnlocked());
    mem.setUnavailable(false);
    ASSERT_TRUE(v->unlock());
    EXPECT_TRUE(eq(*v->get(cred, SecretKind::Password, req(ep)), kSecret));
}

#ifndef _WIN32  // POSIX modes; the Windows DACL equivalent is AtomicFile.WindowsPrivateDacl
TEST_F(VaultTest, FileIs0600AndLoosePermissionsRefused) {
    auto v = open();
    ASSERT_TRUE(v->create());
    ASSERT_TRUE(v->put(CredentialId::generate(), SecretKind::Password, sb(kSecret)));
    struct stat st{};
    ASSERT_EQ(::stat(file.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    v->lock();
    ASSERT_EQ(::chmod(file.c_str(), 0644), 0);
    EXPECT_EQ(v->unlock().error().code, ErrorCode::PermissionDenied);
    ASSERT_EQ(::chmod(file.c_str(), 0600), 0);
    EXPECT_TRUE(v->unlock());
}
#endif

TEST_F(VaultTest, FileTamperTruncationAndWrongKeyDetected) {
    auto v = open();
    ASSERT_TRUE(v->create());
    auto c1 = CredentialId::generate(), c2 = CredentialId::generate();
    ASSERT_TRUE(v->put(c1, SecretKind::Password, sb("secret-A")));
    ASSERT_TRUE(v->put(c2, SecretKind::Password, sb("secret-B")));
    v->lock();
    const auto good = slurp(file);
    // Every single-bit flip anywhere in the file (header, ids, nonces, ciphertext, MAC).
    for (std::size_t i = 0; i < good.size(); ++i) {
        auto bad = good;
        bad[i] ^= static_cast<std::uint8_t>(1u << (i % 8));
        spit(file, bad);
#ifndef _WIN32
        ::chmod(file.c_str(), 0600);
#endif
        ASSERT_FALSE(v->unlock()) << "flip at byte " << i;
        ASSERT_FALSE(v->isUnlocked());
    }
    for (std::size_t cut : {std::size_t{0}, std::size_t{7}, std::size_t{40}, good.size() / 2, good.size() - 1}) {
        spit(file, std::vector<std::uint8_t>(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(cut)));
        EXPECT_FALSE(v->unlock()) << "truncated to " << cut;
    }
    spit(file, good);
    MemoryKeySealer other;
    ASSERT_TRUE(other.seal(*SecureBuffer::random(kVaultKeyBytes)));
    Vault wrong(file, std::make_unique<SharedSealer>(&other));
    EXPECT_EQ(wrong.unlock().error().code, ErrorCode::Unauthenticated);
    EXPECT_TRUE(v->unlock());
}

TEST_F(VaultTest, RotateKeyReencryptsAndOldKeyStopsWorking) {
    auto v = open();
    ASSERT_TRUE(v->create());
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    auto oldKey = mem.unseal();
    const auto before = slurp(file);
    ASSERT_TRUE(v->rotateKey());
    auto newKey = mem.unseal();
    EXPECT_FALSE(oldKey->constantTimeEquals(*newKey));
    EXPECT_NE(before, slurp(file));
    EXPECT_TRUE(eq(*v->get(cred, SecretKind::Password, req(ep)), kSecret));
    v->lock();
    ASSERT_TRUE(v->unlock());
    EXPECT_TRUE(eq(*v->get(cred, SecretKind::Password, req(ep)), kSecret));
    MemoryKeySealer stale;
    ASSERT_TRUE(stale.seal(*oldKey));
    Vault old(file, std::make_unique<SharedSealer>(&stale));
    EXPECT_EQ(old.unlock().error().code, ErrorCode::Unauthenticated);
}

TEST_F(VaultTest, ChangeSealerToPassphrase) {  // §15.8
    auto v = open();
    ASSERT_TRUE(v->create());
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    auto provider = [] { return SecureBuffer::copyFromText("vault passphrase"); };
    ASSERT_TRUE(v->changeSealer(
        std::make_unique<PassphraseSealer>(dir / "key.seal", provider, Argon2Params::minimumForTests())));
    EXPECT_EQ(mem.unseal().error().code, ErrorCode::NotFound);  // old seal erased
    v->lock();
    ASSERT_TRUE(v->unlock());
    EXPECT_TRUE(eq(*v->get(cred, SecretKind::Password, req(ep)), kSecret));
}

// ---------- Scope (AUTH-005, §15.4, M0.6 "worker cannot request another endpoint's credential") ----------

TEST_F(ScopeTest, EndpointAllowlistEnforcedAtGet) {
    auto v = open();
    ASSERT_TRUE(v->create());
    auto cred = CredentialId::generate();
    ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    auto epA = EndpointId::generate(), epB = EndpointId::generate();
    std::vector<EndpointId> allowed{epA};
    EXPECT_TRUE(v->get(cred, SecretKind::Password, {epA, allowed, false, false}));
    auto denied = v->get(cred, SecretKind::Password, {epB, allowed, false, false});
    ASSERT_FALSE(denied);
    EXPECT_EQ(denied.error().code, ErrorCode::PermissionDenied);
    // Empty allowlist and nil endpoint fail closed.
    EXPECT_EQ(v->get(cred, SecretKind::Password, {epA, {}, false, false}).error().code, ErrorCode::PermissionDenied);
    std::vector<EndpointId> nil{EndpointId{}};
    EXPECT_EQ(v->get(cred, SecretKind::Password, {EndpointId{}, nil, false, false}).error().code,
              ErrorCode::PermissionDenied);
}

TEST_F(ScopeTest, AccessHookCanDeny) {
    auto v = open();
    ASSERT_TRUE(v->create());
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    int calls = 0;
    v->setAccessHook([&](const AccessContext& c) -> Status {
        ++calls;
        EXPECT_EQ(c.credential, cred);
        return fail(ErrorCode::PermissionDenied, "user presence missing");
    });
    EXPECT_EQ(v->get(cred, SecretKind::Password, req(ep)).error().code, ErrorCode::PermissionDenied);
    EXPECT_EQ(calls, 1);
    v->setAccessHook({});
    EXPECT_TRUE(v->get(cred, SecretKind::Password, req(ep)));
}

// ---------- Controller lock (§14.6, AUTH-015, M0.6 "lock callback") ----------

TEST_F(ControllerLockTest, ShieldedPersistenceRetainsKeyButGatesRelease) {
    auto v = open();
    ASSERT_TRUE(v->create());
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    std::vector<EndpointId> allowed{ep};
    AccessRequest plain{ep, allowed, false, false};
    AccessRequest background{ep, allowed, true, false};
    AccessRequest production{ep, allowed, true, true};

    auto out = v->onControllerLocked(ControllerLockPolicy::ShieldedPersistence);
    EXPECT_TRUE(out.keyRetained);
    EXPECT_FALSE(out.disconnectSensitiveSessions);
    EXPECT_FALSE(out.disconnectAllSessions);
    EXPECT_TRUE(v->isUnlocked());
    EXPECT_TRUE(v->controllerLocked());
    EXPECT_EQ(v->get(cred, SecretKind::Password, plain).error().code, ErrorCode::Locked);
    EXPECT_TRUE(v->get(cred, SecretKind::Password, background));  // background reconnect allowed
    EXPECT_EQ(v->get(cred, SecretKind::Password, production).error().code, ErrorCode::Locked);
    v->confirmUserPresence();  // ignored while still locked
    v->onControllerUnlocked();
    EXPECT_TRUE(v->get(cred, SecretKind::Password, plain));
    EXPECT_EQ(v->get(cred, SecretKind::Password, production).error().code, ErrorCode::Locked);
    v->confirmUserPresence();
    EXPECT_TRUE(v->get(cred, SecretKind::Password, production));
}

TEST_F(ControllerLockTest, DisconnectPoliciesAndForcedPurge) {
    auto v = open();
    ASSERT_TRUE(v->create());
    auto sens = v->onControllerLocked(ControllerLockPolicy::DisconnectSensitive);
    EXPECT_TRUE(sens.keyRetained);
    EXPECT_TRUE(sens.disconnectSensitiveSessions);
    EXPECT_FALSE(sens.disconnectAllSessions);
    v->onControllerUnlocked();
    auto all = v->onControllerLocked(ControllerLockPolicy::DisconnectAll);
    EXPECT_FALSE(all.keyRetained);
    EXPECT_TRUE(all.disconnectAllSessions);
    EXPECT_FALSE(v->isUnlocked());
    v->onControllerUnlocked();
    ASSERT_TRUE(v->unlock());

    Vault strict(dir / "strict.remotewmv", std::make_unique<MemoryKeySealer>(), VaultOptions{true});
    ASSERT_TRUE(strict.create());
    EXPECT_FALSE(strict.onControllerLocked(ControllerLockPolicy::ShieldedPersistence).keyRetained);
    EXPECT_FALSE(strict.isUnlocked());
}

// ---------- Atomic writes ----------

TEST_F(AtomicTest, PartialWriteLeavesPreviousVaultIntact) {
    auto v = open();
    ASSERT_TRUE(v->create());
    auto c1 = CredentialId::generate(), c2 = CredentialId::generate();
    auto ep = EndpointId::generate();
    ASSERT_TRUE(v->put(c1, SecretKind::Password, sb("secret-A")));
    const auto before = slurp(file);

    for (bool leaveTemp : {false, true}) {
        testhooks::leavePartialTempOnFault(leaveTemp);  // true == crash mid-write, temp left behind
        testhooks::failNextWriteAfter(before.size() / 2);
        auto r = v->put(c2, SecretKind::Password, sb("secret-B"));
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().code, ErrorCode::IoError);
        EXPECT_EQ(slurp(file), before);
        // In-memory state did not advance past what is durable.
        EXPECT_EQ(v->list()->size(), 1u);
        EXPECT_EQ(v->get(c2, SecretKind::Password, req(ep)).error().code, ErrorCode::NotFound);
    }
    std::size_t temps = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (e.path().filename().string().find(".tmp.") != std::string::npos) {
            ++temps;
#ifndef _WIN32  // POSIX modes (Windows: a private DACL, see AtomicFile.WindowsPrivateDacl)
            EXPECT_EQ(fs::status(e.path()).permissions() & fs::perms::mask,
                      fs::perms::owner_read | fs::perms::owner_write);
#endif
        }
    }
    EXPECT_EQ(temps, 1u);  // only the simulated-crash leftover; the clean failure removed its temp

    auto fresh = open();  // "restart" after the crash
    ASSERT_TRUE(fresh->unlock());
    EXPECT_TRUE(eq(*fresh->get(c1, SecretKind::Password, req(ep)), "secret-A"));
    ASSERT_TRUE(fresh->put(c2, SecretKind::Password, sb("secret-B")));
}

TEST_F(AtomicTest, FailedRotationKeepsOldKeyUsable) {
    auto v = open();
    ASSERT_TRUE(v->create());
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    testhooks::failNextWriteAfter(10);
    EXPECT_FALSE(v->rotateKey());
    EXPECT_TRUE(eq(*v->get(cred, SecretKind::Password, req(ep)), kSecret));
    auto fresh = open();
    ASSERT_TRUE(fresh->unlock());  // sealed key was rolled back to the one matching the file
    EXPECT_TRUE(eq(*fresh->get(cred, SecretKind::Password, req(ep)), kSecret));
}

// ---------- Sealers (AUTH-002) ----------

TEST_F(PassphraseTest, RoundTripWrongPassphraseAndTamper) {
    const fs::path keyFile = dir / "key.seal";
    std::string pass = "open sesame";
    auto provider = [&] { return SecureBuffer::copyFromText(pass); };
    PassphraseSealer sealer(keyFile, provider, Argon2Params::minimumForTests());
    EXPECT_EQ(sealer.unseal().error().code, ErrorCode::NotFound);
    auto key = SecureBuffer::random(kVaultKeyBytes);
    ASSERT_TRUE(sealer.seal(*key));
#ifndef _WIN32
    struct stat st{};
    ASSERT_EQ(::stat(keyFile.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
#endif
    auto back = sealer.unseal();
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_TRUE(back->constantTimeEquals(*key));

    const auto blob = slurp(keyFile);
    EXPECT_FALSE(contains(blob, pass));
    EXPECT_EQ(std::search(blob.begin(), blob.end(), key->span().begin(), key->span().end()), blob.end());

    pass = "open sesamf";
    auto wrong = sealer.unseal();
    ASSERT_FALSE(wrong);
    EXPECT_EQ(wrong.error().code, ErrorCode::Unauthenticated);
    pass = "open sesame";

    for (std::size_t i : {std::size_t{30}, std::size_t{50}, blob.size() - 1}) {  // salt, nonce, tag
        auto bad = blob;
        bad[i] ^= 1;
        spit(keyFile, bad);
        EXPECT_FALSE(sealer.unseal()) << i;
    }
    auto dos = blob;
    dos[27] = 0x7f;  // absurd Argon2 memory limit must be rejected before any allocation
    spit(keyFile, dos);
    EXPECT_EQ(sealer.unseal().error().code, ErrorCode::ProtocolError);
    spit(keyFile, blob);
    ASSERT_TRUE(sealer.erase());
    EXPECT_EQ(sealer.unseal().error().code, ErrorCode::NotFound);

    pass.clear();
    EXPECT_FALSE(sealer.seal(*key));  // empty passphrase refused
}

TEST_F(PassphraseTest, VaultEndToEndWithPassphraseSealer) {
    std::string pass = "hunter2 but longer";
    auto provider = [&] { return SecureBuffer::copyFromText(pass); };
    auto make = [&] {
        return std::make_unique<Vault>(
            file, std::make_unique<PassphraseSealer>(dir / "key.seal", provider, Argon2Params::minimumForTests()));
    };
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    {
        auto v = make();
        ASSERT_TRUE(v->create());
        ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    }
    auto v = make();
    pass = "wrong";
    EXPECT_EQ(v->unlock().error().code, ErrorCode::Unauthenticated);
    EXPECT_FALSE(v->isUnlocked());
    pass = "hunter2 but longer";
    ASSERT_TRUE(v->unlock());
    EXPECT_TRUE(eq(*v->get(cred, SecretKind::Password, req(ep)), kSecret));
}

TEST(Sealer, SelectNeverFallsBackSilently) {
    SealerOptions bad;
    bad.preference = SealerPreference::Passphrase;  // missing file/provider
    EXPECT_EQ(selectSealer(bad).error().code, ErrorCode::InvalidArgument);

    SealerOptions os;  // default: OS secure store
    os.passphraseKeyFile = "/nonexistent/should-not-be-used";
    os.passphraseProvider = [] { return SecureBuffer::copyFromText("x"); };
    auto probe = probeOsKeySealer();
    auto sel = selectSealer(os);
    if (probe) {
        ASSERT_TRUE(sel);
#ifdef _WIN32
        EXPECT_EQ((*sel)->name(), "dpapi");
#else
        EXPECT_EQ((*sel)->name(), "secret-service");
#endif
    } else {
        // No Secret Service: an honest error, NOT a passphrase/plaintext fallback.
        ASSERT_FALSE(sel);
        EXPECT_TRUE(sel.error().code == ErrorCode::Unavailable || sel.error().code == ErrorCode::Unsupported);
        EXPECT_NE(sel.error().message.find("Secret Service"), std::string::npos);
    }
}

#ifndef _WIN32  // Secret Service (Linux); DPAPI: PassphraseTest.DpapiSealUnsealEraseAndTamper
TEST(SecretService, SealUnsealEraseAgainstRealKeyring) {  // AUTH-002
    if (auto st = SecretServiceSealer::probe(); !st) {
        GTEST_SKIP() << "no Secret Service on the session bus: " << st.error().message;
    }
    SecretServiceSealer sealer("remotewm-vault-unit-test-" + std::to_string(::getpid()));
    auto key = SecureBuffer::random(kVaultKeyBytes);
    auto st = sealer.seal(*key);
    if (!st && st.error().code == ErrorCode::Locked)
        GTEST_SKIP() << "keyring is locked";
    ASSERT_TRUE(st) << st.error().message;
    auto back = sealer.unseal();
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_TRUE(back->constantTimeEquals(*key));
    SecretServiceSealer other("remotewm-vault-unit-test-other-" + std::to_string(::getpid()));
    EXPECT_EQ(other.unseal().error().code, ErrorCode::NotFound);

    // Whole vault through the OS store, across a simulated restart.
    std::string tmpl = (fs::temp_directory_path() / "remotewm-vault-ss-XXXXXX").string();
    ASSERT_NE(::mkdtemp(tmpl.data()), nullptr);
    const fs::path file = fs::path(tmpl) / "vault.remotewmv";
    const std::string name = "remotewm-vault-unit-test-e2e-" + std::to_string(::getpid());
    auto cred = CredentialId::generate();
    auto ep = EndpointId::generate();
    std::vector<EndpointId> allowed{ep};
    {
        Vault v(file, std::make_unique<SecretServiceSealer>(name));
        ASSERT_TRUE(v.create());
        ASSERT_TRUE(v.put(cred, SecretKind::Password, sb(kSecret)));
    }
    {
        Vault v(file, std::make_unique<SecretServiceSealer>(name));
        auto u = v.unlock();
        ASSERT_TRUE(u) << u.error().message;
        EXPECT_TRUE(eq(*v.get(cred, SecretKind::Password, {ep, allowed, false, false}), kSecret));
    }
    EXPECT_TRUE(SecretServiceSealer(name).erase());
    fs::remove_all(tmpl);
    ASSERT_TRUE(sealer.erase());
    EXPECT_EQ(sealer.unseal().error().code, ErrorCode::NotFound);
}
#endif

// ---------- One-shot delivery (AUTH-005/006, §15.3) ----------

TEST(OneShot, DeliversExactlyOnce) {
    auto ch = createOneShotChannel();
    ASSERT_TRUE(ch);
#ifdef _WIN32
    DWORD flags = 0;
    ASSERT_TRUE(::GetHandleInformation(LongToHandle(ch->workerEnd.get()), &flags));
    EXPECT_EQ(flags & HANDLE_FLAG_INHERIT, 0u);  // not inheritable until allowInherit()
    HANDLE spyHandle = nullptr;
    ASSERT_TRUE(::DuplicateHandle(::GetCurrentProcess(), LongToHandle(ch->workerEnd.get()), ::GetCurrentProcess(),
                                  &spyHandle, 0, FALSE, DUPLICATE_SAME_ACCESS));
    UniqueFd spy(HandleToLong(spyHandle));  // a second reader on the same pipe
#else
    EXPECT_NE(::fcntl(ch->workerEnd.get(), F_GETFD) & FD_CLOEXEC, 0);
    EXPECT_NE(::fcntl(ch->brokerEnd.get(), F_GETFD) & FD_CLOEXEC, 0);
    UniqueFd spy(::dup(ch->workerEnd.get()));  // a second reader on the same socket
#endif
    ASSERT_TRUE(deliverSecret(std::move(ch->brokerEnd), sb(kSecret)));
    EXPECT_FALSE(ch->brokerEnd.valid());  // NOLINT: consumed, cannot deliver twice
    EXPECT_EQ(deliverSecret(std::move(ch->brokerEnd), sb(kSecret)).error().code, ErrorCode::InvalidArgument);
    auto got = receiveSecret(std::move(ch->workerEnd));
    ASSERT_TRUE(got) << got.error().message;
    EXPECT_TRUE(eq(*got, kSecret));
    EXPECT_FALSE(ch->workerEnd.valid());  // NOLINT
    auto again = receiveSecret(std::move(spy));
    ASSERT_FALSE(again);  // nothing left: the secret existed on the wire once
    EXPECT_EQ(again.error().code, ErrorCode::Unavailable);
}

#ifndef _WIN32  // fork(); the Windows worker path is covered by the broker tests in libs/ipc and vault_ipc
TEST(OneShot, CrossProcessViaInheritedHandleOnly) {
    auto ch = createOneShotChannel();
    ASSERT_TRUE(ch);
    int report[2];
    ASSERT_EQ(::pipe(report), 0);
    pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {  // mock worker: has only the inherited fd
        ch->brokerEnd.reset();
        ::close(report[0]);
        auto got = receiveSecret(std::move(ch->workerEnd));
        char ok = (got && eq(*got, kSecret)) ? 'Y' : 'N';
        (void)!::write(report[1], &ok, 1);
        ::_exit(0);
    }
    ::close(report[1]);
    ch->workerEnd.reset();
    ASSERT_TRUE(deliverSecret(std::move(ch->brokerEnd), sb(kSecret)));
    char ok = 0;
    ASSERT_EQ(::read(report[0], &ok, 1), 1);
    ::close(report[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    EXPECT_EQ(ok, 'Y');
}
#endif

TEST(OneShot, RejectsMalformedOversizedTruncatedAndExtraData) {
#ifdef _WIN32
    auto raw = [](const std::vector<std::uint8_t>& bytes, std::size_t max = kMaxOneShotSecretBytes) {
        HANDLE r = nullptr, w = nullptr;
        EXPECT_TRUE(::CreatePipe(&r, &w, nullptr, 4096));
        DWORD n = 0;
        EXPECT_TRUE(::WriteFile(w, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr));
        ::CloseHandle(w);
        return receiveSecret(UniqueFd(HandleToLong(r)), max, std::chrono::seconds(2));
    };
#else
    auto raw = [](const std::vector<std::uint8_t>& bytes, std::size_t max = kMaxOneShotSecretBytes) {
        int sv[2];
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv), 0);
        EXPECT_EQ(::write(sv[0], bytes.data(), bytes.size()), static_cast<ssize_t>(bytes.size()));
        ::close(sv[0]);
        return receiveSecret(UniqueFd(sv[1]), max, std::chrono::seconds(2));
    };
#endif
    EXPECT_EQ(raw({'X', 'W', 'S', '1', 1, 0, 0, 0, 'a'}).error().code, ErrorCode::ProtocolError);
    EXPECT_EQ(raw({'R', 'W', 'M', '1', 0xff, 0xff, 0xff, 0x7f}).error().code, ErrorCode::ResourceExhausted);
    EXPECT_EQ(raw({'R', 'W', 'M', '1', 4, 0, 0, 0, 'a', 'b', 'c', 'd'}, 3).error().code, ErrorCode::ResourceExhausted);
    EXPECT_EQ(raw({'R', 'W', 'M', '1', 4, 0, 0, 0, 'a'}).error().code, ErrorCode::ProtocolError);
    EXPECT_EQ(raw({'R', 'W', 'M', '1', 1, 0, 0, 0, 'a', 'b'}).error().code, ErrorCode::ProtocolError);
    EXPECT_EQ(raw({'R', 'W'}).error().code, ErrorCode::ProtocolError);
    EXPECT_TRUE(raw({'R', 'W', 'M', '1', 0, 0, 0, 0}));  // empty secret is legal
}

TEST(OneShot, ReceiverTimesOutAndSenderSeesDeadPeer) {
    auto ch = createOneShotChannel();
    ASSERT_TRUE(ch);
    auto r = receiveSecret(std::move(ch->workerEnd), kMaxOneShotSecretBytes, std::chrono::milliseconds(50));
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::Timeout);
    // worker end is now closed: delivery must fail, not block or SIGPIPE.
    auto big = SecureBuffer::random(kMaxOneShotSecretBytes);
    EXPECT_FALSE(deliverSecret(std::move(ch->brokerEnd), *big, std::chrono::milliseconds(500)));
}

#ifdef _WIN32
// ---------- Windows (ADR 0016): DPAPI sealer and private files ----------

TEST_F(PassphraseTest, DpapiSealUnsealEraseAndTamper) {
    const fs::path blobFile = dir / "vault.key.dpapi";
    DpapiSealer sealer(blobFile);
    EXPECT_EQ(sealer.unseal().error().code, ErrorCode::NotFound);
    auto key = SecureBuffer::random(kVaultKeyBytes);
    ASSERT_TRUE(sealer.seal(*key));
    auto back = sealer.unseal();
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_TRUE(back->constantTimeEquals(*key));
    auto blob = slurp(blobFile);
    EXPECT_EQ(std::search(blob.begin(), blob.end(), key->span().begin(), key->span().end()), blob.end());
    blob[blob.size() / 2] ^= 0x40;
    spit(blobFile, blob);  // truncating the existing file keeps its private DACL
    // Windows' DPAPI blobs carry a MAC. Wine's (the CI runner) do not, so only check this natively.
    if (!::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "wine_get_version"))
        EXPECT_EQ(sealer.unseal().error().code, ErrorCode::Unauthenticated);
    ASSERT_TRUE(sealer.erase());
    EXPECT_EQ(sealer.unseal().error().code, ErrorCode::NotFound);
    EXPECT_EQ(makeOsKeySealer(dir)->name(), "dpapi");
}

TEST_F(AtomicTest, WindowsPrivateDacl) {
    const fs::path p = dir / "private.bin";
    const std::vector<std::uint8_t> bytes{1, 2, 3, 4};
    ASSERT_TRUE(writeFileAtomic(p, bytes));
    auto back = readPrivateFile(p, 64);
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, bytes);
    // The same file readable by Everyone: refused.
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    std::wstring native = p.wstring();
    ASSERT_EQ(::GetNamedSecurityInfoW(native.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &acl,
                                      nullptr, &sd),
              ERROR_SUCCESS);
    wchar_t everyone[] = L"EVERYONE";
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = GENERIC_READ;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_NAME;
    ea.Trustee.ptstrName = everyone;
    PACL loose = nullptr;
    ASSERT_EQ(::SetEntriesInAclW(1, &ea, acl, &loose), ERROR_SUCCESS);
    ASSERT_EQ(::SetNamedSecurityInfoW(native.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, loose,
                                      nullptr),
              ERROR_SUCCESS);
    ::LocalFree(loose);
    ::LocalFree(sd);
    EXPECT_EQ(readPrivateFile(p, 64).error().code, ErrorCode::PermissionDenied);
}
#endif

// ---------- Scans (AUTH-003, AUTH-004; Epic 1.4 "no secret in log/database scans") ----------

TEST_F(ScanTest, VaultFileAndTempFilesNeverContainPlaintext) {
    auto v = open();
    ASSERT_TRUE(v->create());
    auto cred = CredentialId::generate();
    const std::string keyBlob = "-----BEGIN PRIVATE KEY-----MIIEvQIBADANBgkqhkiG9w0BAQEFAASC";
    ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
    ASSERT_TRUE(v->put(cred, SecretKind::VncPassword, sb("vncSecr3t")));
    ASSERT_TRUE(v->put(cred, SecretKind::KeyMaterial, sb(keyBlob)));
    // Leave a crash-style partial temp file of a write that includes the secrets.
    testhooks::leavePartialTempOnFault(true);
    testhooks::failNextWriteAfter(slurp(file).size() - 8);
    EXPECT_FALSE(v->put(cred, SecretKind::DomainSecret, sb("CORP-domain-secret")));
    testhooks::leavePartialTempOnFault(false);
    ASSERT_TRUE(v->put(cred, SecretKind::DomainSecret, sb("CORP-domain-secret")));
    ASSERT_TRUE(v->rotateKey());
    auto master = mem.unseal();

    std::size_t files = 0;
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
        if (!e.is_regular_file())
            continue;
        ++files;
        const auto bytes = slurp(e.path());
        for (std::string_view needle :
             {std::string_view(kSecret), std::string_view("vncSecr3t"), std::string_view(keyBlob),
              std::string_view("CORP-domain-secret"), std::string_view(kSecret).substr(0, 12)}) {
            EXPECT_FALSE(contains(bytes, needle)) << e.path();
        }
        EXPECT_EQ(std::search(bytes.begin(), bytes.end(), master->span().begin(), master->span().end()), bytes.end())
            << "vault key found in " << e.path();
    }
    EXPECT_EQ(files, 2u);  // vault + one crash leftover
}

TEST_F(ScanTest, LogsNeverContainSecret) {
    std::string captured;
    log::setLevel(log::Level::Trace);
    log::setSink([&](log::Level, std::string_view, std::string_view, const std::string& line) { captured += line; });
    {
        auto v = open();
        ASSERT_TRUE(v->create());
        auto cred = CredentialId::generate();
        auto ep = EndpointId::generate();
        ASSERT_TRUE(v->put(cred, SecretKind::Password, sb(kSecret)));
        EXPECT_TRUE(v->get(cred, SecretKind::Password, req(ep)));
        EXPECT_FALSE(v->get(cred, SecretKind::Password, {ep, {}, false, false}));
        ASSERT_TRUE(v->rotateKey());
        v->onControllerLocked(ControllerLockPolicy::DisconnectAll);
        ASSERT_TRUE(v->unlock());
        auto ch = createOneShotChannel();
        ASSERT_TRUE(
            deliverSecret(std::move(ch->brokerEnd), *v->get(cred, SecretKind::Password, {ep, allow, true, false})));
        EXPECT_TRUE(receiveSecret(std::move(ch->workerEnd)));
    }
    log::setSink({});
    EXPECT_FALSE(captured.empty());
    EXPECT_EQ(captured.find(kSecret), std::string::npos);
    EXPECT_EQ(captured.find(kSecret.substr(0, 10)), std::string::npos);
}
