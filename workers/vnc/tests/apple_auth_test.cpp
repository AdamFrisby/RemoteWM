// macOS Screen Sharing support: Apple authentication (security types 30 and 33), the approval wait, tolerated
// extension messages, and the engine against the synthetic server's Apple modes.
//
// Test vectors: AES-128 from FIPS-197 appendix C.1, MD5 from RFC 1321 appendix A.5. The type-30 vector was
// derived independently with Python (int pow, hashlib.md5, pyca/cryptography AES-ECB) from the RFC 2409 group 2
// prime and fixed exponents chosen so the shared secret starts with a zero byte (exercises the left padding).
#include "remotewm/rfb/apple_auth.h"

#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

#include "remotewm/rfb/client.h"
#include "remotewm/rfb/memory_sink.h"
#include "remotewm/rfb_testing/synthetic_server.h"
#include "test_support.h"

using namespace remotewm;
using namespace remotewm::rfb;
using namespace remotewm::rfb::test;
using ms = std::chrono::milliseconds;

namespace {

std::vector<std::uint8_t> hex(std::string_view h) {
    std::vector<std::uint8_t> v;
    for (std::size_t i = 0; i + 1 < h.size(); i += 2)
        v.push_back(static_cast<std::uint8_t>(std::stoi(std::string(h.substr(i, 2)), nullptr, 16)));
    return v;
}
std::span<const std::uint8_t> bytes(std::string_view s) {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

constexpr std::string_view kGroup2 =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DDEF9519B3CD3A43"
    "1B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B"
    "1FE649286651ECE65381FFFFFFFFFFFFFFFF";
constexpr std::string_view kServerPub =
    "c94acdbbdf4ba49711101dc87688d58e9beba392f43f616fc89d876dc7eda619a7bbefbb193f9867d76467a251fb7af217f94789d634afc0"
    "2e1a6602735dcf116db1e94e7e7af30f87f16339e1e3a7c645400ad1de5b7c3db60a222fc3faf9f1f42cc192a91897790fb1524271c62743"
    "6b9481078e2fe55374f463869c338cac";
constexpr std::string_view kServerPriv =
    "4363dbb26b77fdf00ef1cb048468ccd59d9bed7d49c98304f8e44ee491e9a9e3f7e65d3f06b7a8a9a34bbc82089f212d0df76d8fa999233d"
    "04cca1f151cc43294363dbb26b77fdf00ef1cb048468ccd59d9bed7d49c98304f8e44ee491e9a9e3f7e65d3f06b7a8a9a34bbc82089f212d"
    "0df76d8fa999233d04cca1f151cc432b";
constexpr std::string_view kClientPriv =
    "3eeeb7bb0959e2c6234d0a8cc795a1a208e489bd690027538faac8455cd9616bb1e8150f13e0c35c31094c7c0bc4c82e032ee18218f9117a"
    "4587fec9932e38393eeeb7bb0959e2c6234d0a8cc795a1a208e489bd690027538faac8455cd9616bb1e8150f13e0c35c31094c7c0bc4c82e"
    "032ee18218f9117a4587fec9932e384c";
constexpr std::string_view kClientPub =
    "c04f1616806ccf9a6b52ef59f0615e7c2794fc80067b18abefdeba13ec1872de7c348f6c7c5826965d69b3a2db36b154bec6037ccaa7fd38"
    "ea13157252ecd0d9bed7bf3fc515fd644fd3f6aaf6d6f8a229f8387263dbd99c1ba8b386faf2238dc40fc92d7b9c191f412bc4c51b80dfad"
    "204efd4e1c72e98bd0f7642ea34b8192";
constexpr std::string_view kKey = "df7dec39db010281cd0a9f26dc320044";
constexpr std::string_view kEncrypted =
    "dd12fb9707171bbf6a54958983bfa5e2c6d04338475d175f710a6a8c5f148b295766825217c854e4d9c116c7163258453728c0f61ecdb991"
    "82951aa814a95250b69afd7a053d11795fe6f28952aa55e4e16b165e09af2196c7707c80388e7e8b81b92743586075453710eb6be9fb7def"
    "2181f6e5c84efbf169aea4fd35297392";

std::array<std::uint8_t, 128> vectorFill() {
    std::array<std::uint8_t, 128> f{};
    for (std::size_t i = 0; i < f.size(); ++i)
        f[i] = static_cast<std::uint8_t>((i * 37 + 11) & 0xFF);
    return f;
}

apple::DhServerParams group2(std::string_view pub = kServerPub) {
    return {2, hex(kGroup2), hex(pub)};
}

}  // namespace

// ---------------------------------------------------------------- primitives / vectors

TEST(AppleAuth, Aes128Fips197AppendixC1) {
    const auto key = hex("000102030405060708090a0b0c0d0e0f");
    const auto pt = hex("00112233445566778899aabbccddeeff");
    std::array<std::uint8_t, 16> ct{}, back{};
    ASSERT_TRUE(apple::aes128Ecb(std::span<const std::uint8_t, 16>(key.data(), 16), pt, ct, true));
    EXPECT_EQ(std::vector<std::uint8_t>(ct.begin(), ct.end()), hex("69c4e0d86a7b0430d8cdb78070b4c55a"));
    ASSERT_TRUE(apple::aes128Ecb(std::span<const std::uint8_t, 16>(key.data(), 16), ct, back, false));
    EXPECT_EQ(std::vector<std::uint8_t>(back.begin(), back.end()), pt);
    std::array<std::uint8_t, 15> odd{};
    EXPECT_FALSE(apple::aes128Ecb(std::span<const std::uint8_t, 16>(key.data(), 16), odd, ct, true));
}

TEST(AppleAuth, Md5Rfc1321) {
    const auto d = apple::md5(bytes("abc"));
    EXPECT_EQ(std::vector<std::uint8_t>(d.begin(), d.end()), hex("900150983cd24fb0d6963f7d28e17f72"));
    const auto e = apple::md5({});
    EXPECT_EQ(std::vector<std::uint8_t>(e.begin(), e.end()), hex("d41d8cd98f00b204e9800998ecf8427e"));
}

TEST(AppleAuth, CredentialBlockLayout) {
    const auto fill = vectorFill();
    std::array<std::uint8_t, 128> out{};
    ASSERT_TRUE(apple::packCredentials("alice", bytes("pw"), fill, out));
    EXPECT_EQ(std::memcmp(out.data(), "alice", 5), 0);
    EXPECT_EQ(out[5], 0);
    EXPECT_EQ(out[6], fill[6]);  // the rest of the field is the supplied (random) fill
    EXPECT_EQ(out[63], fill[63]);
    EXPECT_EQ(std::memcmp(out.data() + 64, "pw", 2), 0);
    EXPECT_EQ(out[66], 0);
    EXPECT_EQ(out[127], fill[127]);
    // 63 bytes + NUL fit; 64 do not (never silently truncated).
    EXPECT_TRUE(apple::packCredentials(std::string(63, 'u'), bytes(std::string(63, 'p')), fill, out));
    EXPECT_EQ(apple::packCredentials(std::string(64, 'u'), bytes("p"), fill, out).error().code,
              ErrorCode::InvalidArgument);
    EXPECT_EQ(apple::packCredentials("u", bytes(std::string(64, 'p')), fill, out).error().code,
              ErrorCode::InvalidArgument);
    EXPECT_FALSE(apple::packCredentials(std::string("a\0b", 3), bytes("p"), fill, out));
    // UTF-8 passes through unchanged.
    ASSERT_TRUE(apple::packCredentials("j\xC3\xB6rg", bytes("p\xE2\x82\xAC"), fill, out));
    EXPECT_EQ(std::memcmp(out.data(), "j\xC3\xB6rg", 5), 0);
}

TEST(AppleAuth, Type30DerivedVector) {
    const auto fill = vectorFill();
    const auto priv = hex(kClientPriv);
    auto r = apple::dhRespond(group2(), priv, "alice", bytes("correct horse"), fill);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->clientPublic, hex(kClientPub));
    EXPECT_EQ(r->encryptedCredentials, hex(kEncrypted));
    // The key both sides derive (the server's view: its exponent and our public value).
    auto k = apple::dhSharedKey(hex(kGroup2), hex(kServerPriv), hex(kClientPub));
    ASSERT_TRUE(k);
    EXPECT_EQ(std::vector<std::uint8_t>(k->begin(), k->end()), hex(kKey));
}

TEST(AppleAuth, Type30RandomResponseDecryptsOnTheServerSide) {
    auto r = apple::dhRespond(group2(), "bob", bytes("s3cret"));
    ASSERT_TRUE(r);
    ASSERT_EQ(r->clientPublic.size(), 128u);
    auto k = apple::dhSharedKey(hex(kGroup2), hex(kServerPriv), r->clientPublic);
    ASSERT_TRUE(k);
    std::array<std::uint8_t, 128> plain{};
    ASSERT_TRUE(apple::aes128Ecb(*k, r->encryptedCredentials, plain, false));
    EXPECT_STREQ(reinterpret_cast<const char*>(plain.data()), "bob");
    EXPECT_STREQ(reinterpret_cast<const char*>(plain.data() + 64), "s3cret");
    // Two responses never repeat (fresh exponent and padding).
    auto r2 = apple::dhRespond(group2(), "bob", bytes("s3cret"));
    ASSERT_TRUE(r2);
    EXPECT_NE(r->clientPublic, r2->clientPublic);
}

TEST(AppleAuth, Type30RefusesWeakOrDegenerateParameters) {
    // 512-bit group: refused as too weak before any credential is involved.
    apple::DhServerParams weak{2, std::vector<std::uint8_t>(64, 0xFF), std::vector<std::uint8_t>(64, 0x02)};
    weak.prime.back() = 0xFD;
    EXPECT_EQ(apple::validateDh(weak).error().code, ErrorCode::Unsupported);
    // y = 1, y = p-1, g = 1, even modulus, size mismatch.
    EXPECT_EQ(apple::validateDh(group2(std::string(255, '0') + "1")).error().code, ErrorCode::ProtocolError);
    auto pm1 = hex(kGroup2);
    pm1.back() = 0xFE;
    apple::DhServerParams p = group2();
    p.serverPublic = pm1;
    EXPECT_EQ(apple::validateDh(p).error().code, ErrorCode::ProtocolError);
    p = group2();
    p.generator = 1;
    EXPECT_FALSE(apple::validateDh(p));
    p = group2();
    p.prime.back() = 0xFE;
    EXPECT_FALSE(apple::validateDh(p));
    p = group2();
    p.serverPublic.pop_back();
    EXPECT_FALSE(apple::validateDh(p));
    EXPECT_TRUE(apple::validateDh(group2()));
}

namespace {
struct RsaKey {
    EVP_PKEY* key = nullptr;
    std::vector<std::uint8_t> der;
    explicit RsaKey(unsigned bits) {
        key = EVP_RSA_gen(bits);
        unsigned char* p = nullptr;
        const int n = i2d_PUBKEY(key, &p);
        der.assign(p, p + n);
        OPENSSL_free(p);
    }
    ~RsaKey() { EVP_PKEY_free(key); }
    std::vector<std::uint8_t> decrypt(std::span<const std::uint8_t> in) const {
        EVP_PKEY_CTX* c = EVP_PKEY_CTX_new(key, nullptr);
        std::vector<std::uint8_t> out(1024);
        std::size_t n = out.size();
        EVP_PKEY_decrypt_init(c);
        EVP_PKEY_CTX_set_rsa_padding(c, RSA_PKCS1_PADDING);
        const bool ok = EVP_PKEY_decrypt(c, out.data(), &n, in.data(), in.size()) == 1;
        EVP_PKEY_CTX_free(c);
        out.resize(ok ? n : 0);
        return out;
    }
};
}  // namespace

TEST(AppleAuth, Type33PacketLayout) {
    EXPECT_EQ(apple::rsaKeyRequest(), hex("0000000a0100525341310000"
                                          "0000"));
    RsaKey k(2048);
    ASSERT_EQ(*apple::rsaKeyBits(k.der), 2048u);
    const auto aes = hex("000102030405060708090a0b0c0d0e0f");
    const auto fill = vectorFill();
    auto pkt = apple::rsaCredentialPacket(k.der, "alice", bytes("correct horse"),
                                          std::span<const std::uint8_t, 16>(aes.data(), 16), fill);
    ASSERT_TRUE(pkt) << pkt.error().message;
    ASSERT_EQ(pkt->size(), 4u + 394u);  // 394 = 2 + 4 + 2 + 128 + 2 + 256 for a 2048-bit key
    EXPECT_EQ(std::vector<std::uint8_t>(pkt->begin(), pkt->begin() + 12), hex("0000018a01005253413100"
                                                                              "01"));
    EXPECT_EQ((*pkt)[4 + 136], 0);
    EXPECT_EQ((*pkt)[4 + 137], 1);
    const auto wrapped = k.decrypt({pkt->data() + 4 + 138, 256});
    EXPECT_EQ(wrapped, aes);
    std::array<std::uint8_t, 128> plain{};
    ASSERT_TRUE(
        apple::aes128Ecb(std::span<const std::uint8_t, 16>(aes.data(), 16), {pkt->data() + 4 + 8, 128}, plain, false));
    std::array<std::uint8_t, 128> expect{};
    ASSERT_TRUE(apple::packCredentials("alice", bytes("correct horse"), fill, expect));
    EXPECT_EQ(plain, expect);
}

TEST(AppleAuth, Type33RefusesWeakOrMalformedKeys) {
    RsaKey weak(1024);
    EXPECT_EQ(apple::rsaKeyBits(weak.der).error().code, ErrorCode::Unsupported);
    EXPECT_EQ(apple::rsaKeyBits(hex("3082010a")).error().code, ErrorCode::ProtocolError);
    EXPECT_FALSE(apple::rsaKeyBits({}));
    EXPECT_FALSE(apple::rsaCredentialPacket(weak.der, "a", bytes("b")));
}

// ---------------------------------------------------------------- sans-IO session

namespace {

struct ApprovalEvents : RecordingEvents {
    int approvals = 0;
    CredentialRequest lastRequest;
    void waitingForServerApproval(std::chrono::milliseconds) override { ++approvals; }
    bool requestCredentials(const CredentialRequest& r, Credentials& out) override {
        lastRequest = r;
        return RecordingEvents::requestCredentials(r, out);
    }
};

struct Hs {
    MemoryFrameSink sink;
    ApprovalEvents ev;
    Session s;
    Session::Clock::time_point now{};
    Hs(SessionConfig cfg, bool loopback) : s(cfg, sink, ev) { s.start(now, loopback); }
    Bytes take() {
        Bytes b;
        b.raw(s.output());
        s.output().clear();
        return b;
    }
    bool feed(const Bytes& b) { return s.feed(b, now).has_value(); }
};

Bytes dhParams() {
    return Bytes().u16(2).u16(128).raw(hex(kGroup2)).raw(hex(kServerPub));
}

}  // namespace

TEST(AppleSession, PrefersType30OverVncAuthAndNeverPicksSrp) {
    Hs h({}, true);
    h.ev.username = "alice";
    h.ev.password = "correct horse";
    ASSERT_TRUE(h.feed(Bytes().str("RFB 003.889\n")));  // macOS greeting
    EXPECT_EQ(h.take(), Bytes().str("RFB 003.008\n"));
    ASSERT_TRUE(h.feed(Bytes().u8(5).u8(30).u8(33).u8(36).u8(35).u8(2)));
    EXPECT_EQ(h.take(), Bytes().u8(30));
    ASSERT_TRUE(h.feed(dhParams()));
    EXPECT_EQ(h.ev.credentialRequests, 1);
    EXPECT_TRUE(h.ev.lastRequest.needUsername);
    EXPECT_EQ(h.ev.lastRequest.scheme, SecurityScheme::AppleDh);
    const Bytes out = h.take();
    ASSERT_EQ(out.size(), 128u + 128u);
    // The server decrypts exactly what we sent.
    auto k = apple::dhSharedKey(hex(kGroup2), hex(kServerPriv), {out.data() + 128, 128});
    ASSERT_TRUE(k);
    std::array<std::uint8_t, 128> plain{};
    ASSERT_TRUE(apple::aes128Ecb(*k, {out.data(), 128}, plain, false));
    EXPECT_STREQ(reinterpret_cast<const char*>(plain.data()), "alice");
    EXPECT_STREQ(reinterpret_cast<const char*>(plain.data() + 64), "correct horse");
    // Approval wait: nothing for 3 s -> one notice; no timeout at 100 s; Timeout after 120 s.
    h.now += ms(3000);
    ASSERT_TRUE(h.s.tick(h.now));
    EXPECT_EQ(h.ev.approvals, 1);
    h.now += ms(97000);
    ASSERT_TRUE(h.s.tick(h.now));
    EXPECT_EQ(h.ev.approvals, 1);
    ASSERT_TRUE(h.feed(Bytes().u32(0)));  // approved: SecurityResult OK
    EXPECT_EQ(h.take(), Bytes().u8(1));   // ClientInit
    ASSERT_TRUE(h.feed(Bytes()
                           .u16(64)
                           .u16(48)
                           .raw([] {
                               std::uint8_t raw[16];
                               PixelFormat::canonical().serialize(raw);
                               return std::vector<std::uint8_t>(raw, raw + 16);
                           }())
                           .u32(4)
                           .str("iMac")));
    EXPECT_EQ(h.s.state(), SessionState::Running);
    EXPECT_EQ(h.s.capabilities().security, SecurityScheme::AppleDh);
    EXPECT_TRUE(h.s.capabilities().appleAuth);
    EXPECT_FALSE(h.s.capabilities().encrypted);
}

TEST(AppleSession, ApprovalTimeoutFailsWithClearReason) {
    Hs h({}, true);
    h.ev.username = "alice";
    h.ev.password = "pw";
    ASSERT_TRUE(h.feed(Bytes().str("RFB 003.889\n")));
    ASSERT_TRUE(h.feed(Bytes().u8(1).u8(30)));
    ASSERT_TRUE(h.feed(dhParams()));
    const auto deadline = h.s.nextDeadline();
    ASSERT_TRUE(deadline);
    EXPECT_EQ(*deadline, h.now + ms(3000));  // the notice is the next thing due
    h.now += ms(121000);
    EXPECT_FALSE(h.s.tick(h.now));
    EXPECT_EQ(h.s.failure().kind, FailureKind::Timeout);
    EXPECT_NE(h.s.failure().error.message.find("approved"), std::string::npos);
}

TEST(AppleSession, RefusedOffLoopbackWithoutTrustedNetwork) {
    Hs h({}, false);
    ASSERT_TRUE(h.feed(Bytes().str("RFB 003.889\n")));
    EXPECT_FALSE(h.feed(Bytes().u8(4).u8(30).u8(33).u8(36).u8(35)));
    EXPECT_EQ(h.s.failure().kind, FailureKind::InsecureTransportRefused);
    EXPECT_NE(h.s.failure().error.message.find("macOS"), std::string::npos);
    EXPECT_EQ(h.ev.credentialRequests, 0);

    SessionConfig trusted;
    trusted.policy.trustedTunnel = true;
    Hs t(trusted, false);
    t.ev.username = "alice";
    ASSERT_TRUE(t.feed(Bytes().str("RFB 003.889\n")));
    ASSERT_TRUE(t.feed(Bytes().u8(4).u8(30).u8(33).u8(36).u8(35)));
    EXPECT_EQ(t.take(), Bytes().str("RFB 003.008\n").u8(30));

    SessionConfig strict;
    strict.policy.trustedTunnel = true;
    strict.policy.requireEncryption = true;
    Hs s(strict, true);
    ASSERT_TRUE(s.feed(Bytes().str("RFB 003.889\n")));
    EXPECT_FALSE(s.feed(Bytes().u8(1).u8(30)));
    EXPECT_EQ(s.s.failure().kind, FailureKind::InsecureTransportRefused);
}

TEST(AppleSession, OffFallsBackToVncAuthAndRsaIsOptIn) {
    SessionConfig off;
    off.policy.allowAppleDh = false;
    Hs h(off, true);
    ASSERT_TRUE(h.feed(Bytes().str("RFB 003.889\n")));
    ASSERT_TRUE(h.feed(Bytes().u8(3).u8(30).u8(33).u8(2)));
    EXPECT_EQ(h.take(), Bytes().str("RFB 003.008\n").u8(2));

    SessionConfig rsa;
    rsa.policy.allowAppleRsa = true;
    Hs r(rsa, true);
    ASSERT_TRUE(r.feed(Bytes().str("RFB 003.889\n")));
    ASSERT_TRUE(r.feed(Bytes().u8(4).u8(30).u8(33).u8(36).u8(35)));
    // Type byte and key request in one write.
    EXPECT_EQ(r.take(), Bytes().str("RFB 003.008\n").u8(33).raw(apple::rsaKeyRequest()));
}

TEST(AppleSession, MissingUsernameOrWeakGroupNeverSendsCredentials) {
    Hs h({}, true);
    h.ev.password = "pw";  // no username
    ASSERT_TRUE(h.feed(Bytes().str("RFB 003.889\n").u8(1).u8(30)));
    h.take();
    EXPECT_FALSE(h.feed(dhParams()));
    EXPECT_EQ(h.s.failure().kind, FailureKind::AuthenticationCancelled);
    EXPECT_NE(h.s.failure().error.message.find("account name"), std::string::npos);
    EXPECT_TRUE(h.take().empty());

    Hs w({}, true);
    w.ev.username = "alice";
    ASSERT_TRUE(w.feed(Bytes().str("RFB 003.889\n").u8(1).u8(30)));
    w.take();
    Bytes weak = Bytes().u16(2).u16(64);
    for (int i = 0; i < 63; ++i)
        weak.u8(0xFF);
    weak.u8(0xFD);
    for (int i = 0; i < 63; ++i)
        weak.u8(0);
    weak.u8(5);
    EXPECT_FALSE(w.feed(weak));
    EXPECT_EQ(w.s.failure().kind, FailureKind::UnsupportedSecurity);
    EXPECT_EQ(w.ev.credentialRequests, 0);
    EXPECT_TRUE(w.take().empty());

    Hs l({}, true);
    l.ev.username = "alice";
    l.ev.password = std::string(64, 'p');  // longer than the 63-byte field: refused, not truncated
    ASSERT_TRUE(l.feed(Bytes().str("RFB 003.889\n").u8(1).u8(30)));
    l.take();
    EXPECT_FALSE(l.feed(dhParams()));
    EXPECT_EQ(l.s.failure().kind, FailureKind::AuthenticationCancelled);
    EXPECT_TRUE(l.take().empty());
}

TEST(AppleSession, ToleratesExtensionMessagesWithKnownFraming) {
    Harness h(8, 8);
    // EndOfContinuousUpdates, ServerFence (4-byte payload), xvp, then a normal (empty) update.
    Bytes b;
    b.u8(150);
    b.u8(248).u8(0).u8(0).u8(0).u32(0x80000003u).u8(4).u32(0xDEADBEEF);
    b.u8(250).u8(0).u8(1).u8(0);
    b.update(1).rect(0, 0, 1, 1, 0).px(0x112233);
    ASSERT_TRUE(h.feedByteWise(b));
    EXPECT_EQ(h.at(0, 0), A | 0x112233u);
    // An oversized fence payload is still a protocol violation, and a truly unknown type still fails.
    Harness f(8, 8);
    EXPECT_FALSE(f.feed(Bytes().u8(248).u8(0).u8(0).u8(0).u32(0).u8(200)));
    Harness u(8, 8);
    EXPECT_FALSE(u.feed(Bytes().u8(77)));
}

TEST(AppleSession, DisplayChangeFollowsDesktopSize) {
    // macOS announces a changed display (resolution switch, display unplugged) with DesktopSize.
    Harness h(64, 48);
    ASSERT_TRUE(h.feed(Bytes().update(1).rect(0, 0, 32, 20, encoding::DesktopSize)));
    EXPECT_EQ(h.session.capabilities().width, 32);
    EXPECT_EQ(h.session.capabilities().height, 20);
}

// ---------------------------------------------------------------- threaded client vs synthetic server

namespace {

struct ClientEvents : ISessionEvents {
    std::string username, password;
    std::atomic<int> approvals{0}, requests{0};
    bool requestCredentials(const CredentialRequest&, Credentials& out) override {
        ++requests;
        out.username = username;
        out.password.assign(password.data(), password.size());
        return true;
    }
    void waitingForServerApproval(std::chrono::milliseconds) override { ++approvals; }
};

remotewm::rfb::testing::SyntheticServerOptions macOptions() {
    remotewm::rfb::testing::SyntheticServerOptions o;
    o.version = "RFB 003.889\n";
    o.securityTypes = {30, 33, 36, 35};
    o.appleUsername = "alice";
    o.password = "correct horse";
    o.enabledEncodings = {0, 5, 16};  // no Tight, as reported for macOS
    o.extendedDesktopSize = false;
    o.extendedClipboard = false;
    return o;
}

ClientConfig cfgFor(const remotewm::rfb::testing::SyntheticServer& s) {
    ClientConfig c;
    c.port = s.port();
    c.session.handshakeTimeout = ms(5000);
    return c;
}

}  // namespace

TEST(AppleEndToEnd, Type30LoginAgainstSyntheticMac) {
    remotewm::rfb::testing::SyntheticServer server(macOptions());
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    ClientEvents ev;
    ev.username = "alice";
    ev.password = "correct horse";
    Client client(cfgFor(server), sink, ev);
    ASSERT_TRUE(client.start());
    ASSERT_TRUE(client.waitForState(SessionState::Running, ms(5000))) << client.failure().error.message;
    EXPECT_EQ(client.capabilities().security, SecurityScheme::AppleDh);
    const auto attempts = server.authAttempts();
    ASSERT_EQ(attempts.size(), 1u);
    EXPECT_EQ(attempts[0].securityType, 30);
    EXPECT_EQ(attempts[0].username, "alice");
    EXPECT_TRUE(attempts[0].ok);
    EXPECT_TRUE(attempts[0].paddingRandom);
    client.stop();
    server.stop();
}

TEST(AppleEndToEnd, Type33LoginWhenEnabled) {
    remotewm::rfb::testing::SyntheticServer server(macOptions());
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    ClientEvents ev;
    ev.username = "alice";
    ev.password = "correct horse";
    auto cfg = cfgFor(server);
    cfg.session.policy.allowAppleRsa = true;
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start());
    ASSERT_TRUE(client.waitForState(SessionState::Running, ms(5000))) << client.failure().error.message;
    EXPECT_EQ(client.capabilities().security, SecurityScheme::AppleRsa);
    EXPECT_EQ(client.capabilities().serverKeySha256.size(), 64u);
    const auto attempts = server.authAttempts();
    ASSERT_EQ(attempts.size(), 1u);
    EXPECT_EQ(attempts[0].securityType, 33);
    EXPECT_TRUE(attempts[0].ok);
    client.stop();
    server.stop();
}

TEST(AppleEndToEnd, WrongPasswordIsAuthenticationFailed) {
    remotewm::rfb::testing::SyntheticServer server(macOptions());
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    ClientEvents ev;
    ev.username = "alice";
    ev.password = "wrong";
    Client client(cfgFor(server), sink, ev);
    ASSERT_TRUE(client.start());
    EXPECT_FALSE(client.waitForState(SessionState::Running, ms(5000)));
    EXPECT_EQ(client.failure().kind, FailureKind::AuthenticationFailed);
    ASSERT_EQ(server.authAttempts().size(), 1u);
    EXPECT_FALSE(server.authAttempts()[0].ok);
    client.stop();
    server.stop();
}

TEST(AppleEndToEnd, ApprovalWaitThenRunning) {
    auto o = macOptions();
    o.serverInitDelayMs = 1500;
    o.sendExtensionMessages = true;
    remotewm::rfb::testing::SyntheticServer server(o);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    ClientEvents ev;
    ev.username = "alice";
    ev.password = "correct horse";
    auto cfg = cfgFor(server);
    cfg.session.approvalNotice = ms(300);
    cfg.session.handshakeTimeout = ms(1000);  // shorter than the approval: the approval wait governs
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start());
    ASSERT_TRUE(client.waitForState(SessionState::Running, ms(6000))) << client.failure().error.message;
    EXPECT_EQ(ev.approvals.load(), 1);
    // Update arrives after the extension messages were skipped.
    const auto deadline = std::chrono::steady_clock::now() + ms(3000);
    while (client.stats().frames == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(ms(10));
    EXPECT_GT(client.stats().frames, 0u);
    EXPECT_GT(client.stats().rectsZrle, 0u);  // ZRLE chosen when the server lacks Tight
    client.stop();
    server.stop();
}

TEST(AppleEndToEnd, ApprovalNeverGivenTimesOut) {
    auto o = macOptions();
    o.serverInitDelayMs = 5000;
    remotewm::rfb::testing::SyntheticServer server(o);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    ClientEvents ev;
    ev.username = "alice";
    ev.password = "correct horse";
    auto cfg = cfgFor(server);
    cfg.session.approvalNotice = ms(200);
    cfg.session.approvalTimeout = ms(1200);
    cfg.session.handshakeTimeout = ms(800);
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start());
    EXPECT_FALSE(client.waitForState(SessionState::Running, ms(4000)));
    EXPECT_EQ(client.failure().kind, FailureKind::Timeout);
    EXPECT_EQ(ev.approvals.load(), 1);
    client.stop();
    server.stop();
}
