// Apple RFB authentication (security types 30 and 33): see apple_auth.h for the sources and the wire format.
// Cryptography is OpenSSL's (BIGNUM, EVP AES/MD5/SHA-256, RSA PKCS#1 v1.5); nothing here is taken from a
// VNC implementation.
#include "remotewm/rfb/apple_auth.h"

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <cstdio>
#include <cstring>
#include <memory>

#include "remotewm/rfb/des.h"  // secureZero

namespace remotewm::rfb::apple {
namespace {

struct BnFree {
    void operator()(BIGNUM* b) const noexcept { BN_clear_free(b); }
};
struct CtxFree {
    void operator()(BN_CTX* c) const noexcept { BN_CTX_free(c); }
};
struct PkeyFree {
    void operator()(EVP_PKEY* k) const noexcept { EVP_PKEY_free(k); }
};
struct PkeyCtxFree {
    void operator()(EVP_PKEY_CTX* c) const noexcept { EVP_PKEY_CTX_free(c); }
};
struct CipherFree {
    void operator()(EVP_CIPHER_CTX* c) const noexcept { EVP_CIPHER_CTX_free(c); }
};
using Bn = std::unique_ptr<BIGNUM, BnFree>;

Bn bnFrom(std::span<const std::uint8_t> bytes) {
    return Bn(BN_bin2bn(bytes.data(), static_cast<int>(bytes.size()), nullptr));
}

// Wipes a fixed-size secret when it leaves scope.
template <std::size_t N>
struct Wiped {
    std::array<std::uint8_t, N> b{};
    ~Wiped() { secureZero(b.data(), b.size()); }
};

void put16(std::vector<std::uint8_t>& v, unsigned x) {
    v.push_back(static_cast<std::uint8_t>(x >> 8));
    v.push_back(static_cast<std::uint8_t>(x));
}
void put32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    put16(v, x >> 16);
    put16(v, x & 0xFFFF);
}

EVP_PKEY* parseRsaKey(std::span<const std::uint8_t> der) {
    const unsigned char* p = der.data();
    EVP_PKEY* k = d2i_PUBKEY(nullptr, &p, static_cast<long>(der.size()));
    if (k && EVP_PKEY_base_id(k) != EVP_PKEY_RSA) {
        EVP_PKEY_free(k);
        return nullptr;
    }
    if (k)
        return k;
    p = der.data();
    return d2i_PublicKey(EVP_PKEY_RSA, nullptr, &p, static_cast<long>(der.size()));  // PKCS#1 RSAPublicKey
}

}  // namespace

Status packCredentials(std::string_view username, std::span<const std::uint8_t> password,
                       std::span<const std::uint8_t, kCredentialBlock> fill,
                       std::span<std::uint8_t, kCredentialBlock> out) noexcept {
    if (username.size() >= kFieldSize)
        return fail(ErrorCode::InvalidArgument, "macOS account name longer than 63 bytes");
    if (password.size() >= kFieldSize)
        return fail(ErrorCode::InvalidArgument, "password longer than 63 bytes (Apple authentication limit)");
    if (username.find('\0') != std::string_view::npos || std::memchr(password.data(), 0, password.size()) != nullptr)
        return fail(ErrorCode::InvalidArgument, "credentials contain a NUL byte");
    std::memcpy(out.data(), fill.data(), kCredentialBlock);
    std::memcpy(out.data(), username.data(), username.size());
    out[username.size()] = 0;
    if (!password.empty())
        std::memcpy(out.data() + kFieldSize, password.data(), password.size());
    out[kFieldSize + password.size()] = 0;
    return {};
}

Status aes128Ecb(std::span<const std::uint8_t, 16> key, std::span<const std::uint8_t> in, std::span<std::uint8_t> out,
                 bool encrypt) {
    if (in.size() % 16 != 0 || out.size() < in.size())
        return fail(ErrorCode::InvalidArgument, "AES-ECB needs whole blocks");
    std::unique_ptr<EVP_CIPHER_CTX, CipherFree> ctx(EVP_CIPHER_CTX_new());
    int n = 0, m = 0;
    if (!ctx || EVP_CipherInit_ex(ctx.get(), EVP_aes_128_ecb(), nullptr, key.data(), nullptr, encrypt ? 1 : 0) != 1 ||
        EVP_CIPHER_CTX_set_padding(ctx.get(), 0) != 1 ||
        EVP_CipherUpdate(ctx.get(), out.data(), &n, in.data(), static_cast<int>(in.size())) != 1 ||
        EVP_CipherFinal_ex(ctx.get(), out.data() + n, &m) != 1 || static_cast<std::size_t>(n + m) != in.size())
        return fail(ErrorCode::Internal, "AES-128-ECB failed");
    return {};
}

std::array<std::uint8_t, 16> md5(std::span<const std::uint8_t> data) {
    std::array<std::uint8_t, 16> d{};
    unsigned len = 0;
    EVP_Digest(data.data(), data.size(), d.data(), &len, EVP_md5(), nullptr);
    return d;
}

std::string sha256Hex(std::span<const std::uint8_t> data) {
    unsigned char d[32];
    unsigned len = 0;
    EVP_Digest(data.data(), data.size(), d, &len, EVP_sha256(), nullptr);
    std::string s;
    char buf[3];
    for (unsigned i = 0; i < len; ++i) {
        std::snprintf(buf, sizeof(buf), "%02x", d[i]);
        s += buf;
    }
    return s;
}

// ---------------------------------------------------------------- type 30

Status validateDh(const DhServerParams& p) {
    const std::size_t k = p.prime.size();
    if (k == 0 || p.serverPublic.size() != k)
        return fail(ErrorCode::ProtocolError, "Diffie-Hellman parameters malformed");
    if (k < kMinDhKeyBytes)
        return fail(ErrorCode::Unsupported, "server offered a " + std::to_string(k * 8) +
                                                "-bit Diffie-Hellman group; at least 1024 bits are required");
    if (k > kMaxDhKeyBytes)
        return fail(ErrorCode::ProtocolError, "Diffie-Hellman key size too large");
    Bn prime = bnFrom(p.prime), y = bnFrom(p.serverPublic);
    Bn pm1(BN_dup(prime.get()));
    if (!prime || !y || !pm1 || !BN_sub_word(pm1.get(), 1))
        return fail(ErrorCode::Internal, "bignum allocation failed");
    if (!BN_is_odd(prime.get()) || static_cast<std::size_t>(BN_num_bits(prime.get())) < kMinDhKeyBytes * 8 - 7)
        return fail(ErrorCode::ProtocolError, "Diffie-Hellman modulus is not a usable prime");
    Bn g(BN_new());
    if (!g || !BN_set_word(g.get(), p.generator))
        return fail(ErrorCode::Internal, "bignum allocation failed");
    if (p.generator < 2 || BN_cmp(g.get(), pm1.get()) >= 0)
        return fail(ErrorCode::ProtocolError, "Diffie-Hellman generator out of range");
    if (BN_cmp(y.get(), BN_value_one()) <= 0 || BN_cmp(y.get(), pm1.get()) >= 0)
        return fail(ErrorCode::ProtocolError, "Diffie-Hellman server public value out of range");
    return {};
}

Result<std::array<std::uint8_t, 16>> dhSharedKey(std::span<const std::uint8_t> prime,
                                                 std::span<const std::uint8_t> privateExp,
                                                 std::span<const std::uint8_t> peerPublic) {
    std::unique_ptr<BN_CTX, CtxFree> ctx(BN_CTX_secure_new());
    Bn p = bnFrom(prime), x = bnFrom(privateExp), y = bnFrom(peerPublic), s(BN_secure_new());
    if (!ctx || !p || !x || !y || !s)
        return fail(ErrorCode::Internal, "bignum allocation failed");
    BN_set_flags(x.get(), BN_FLG_CONSTTIME);
    if (!BN_mod_exp(s.get(), y.get(), x.get(), p.get(), ctx.get()))
        return fail(ErrorCode::Internal, "modular exponentiation failed");
    if (BN_is_zero(s.get()) || BN_is_one(s.get()))
        return fail(ErrorCode::ProtocolError, "degenerate Diffie-Hellman shared secret");
    std::vector<std::uint8_t> secret(prime.size());
    if (BN_bn2binpad(s.get(), secret.data(), static_cast<int>(secret.size())) < 0)
        return fail(ErrorCode::Internal, "shared secret encoding");
    auto key = md5(secret);  // MD5 of the shared secret, left-padded to key-size bytes
    secureZero(secret.data(), secret.size());
    return key;
}

Result<DhResponse> dhRespond(const DhServerParams& p, std::span<const std::uint8_t> clientPrivate,
                             std::string_view username, std::span<const std::uint8_t> password,
                             std::span<const std::uint8_t, kCredentialBlock> fill) {
    if (auto st = validateDh(p); !st)
        return std::unexpected(st.error());
    Wiped<kCredentialBlock> plain;
    if (auto st = packCredentials(username, password, fill, plain.b); !st)
        return std::unexpected(st.error());
    std::unique_ptr<BN_CTX, CtxFree> ctx(BN_CTX_secure_new());
    Bn prime = bnFrom(p.prime), x = bnFrom(clientPrivate), g(BN_new()), pub(BN_new());
    if (!ctx || !prime || !x || !g || !pub || !BN_set_word(g.get(), p.generator))
        return fail(ErrorCode::Internal, "bignum allocation failed");
    BN_set_flags(x.get(), BN_FLG_CONSTTIME);
    if (!BN_mod_exp(pub.get(), g.get(), x.get(), prime.get(), ctx.get()))
        return fail(ErrorCode::Internal, "modular exponentiation failed");
    DhResponse r;
    r.clientPublic.resize(p.prime.size());
    if (BN_bn2binpad(pub.get(), r.clientPublic.data(), static_cast<int>(r.clientPublic.size())) < 0)
        return fail(ErrorCode::Internal, "public value encoding");
    auto key = dhSharedKey(p.prime, clientPrivate, p.serverPublic);
    if (!key)
        return std::unexpected(key.error());
    r.encryptedCredentials.resize(kCredentialBlock);
    const auto st = aes128Ecb(*key, plain.b, r.encryptedCredentials, true);
    secureZero(key->data(), key->size());
    if (!st)
        return std::unexpected(st.error());
    return r;
}

Result<DhResponse> dhRespond(const DhServerParams& p, std::string_view username,
                             std::span<const std::uint8_t> password) {
    if (auto st = validateDh(p); !st)
        return std::unexpected(st.error());
    // Exponent uniformly in [2, p-2].
    Bn prime = bnFrom(p.prime), range(BN_dup(prime.get())), x(BN_secure_new());
    if (!prime || !range || !x || !BN_sub_word(range.get(), 3) || !BN_priv_rand_range(x.get(), range.get()) ||
        !BN_add_word(x.get(), 2))
        return fail(ErrorCode::Internal, "random exponent generation failed");
    std::vector<std::uint8_t> exp(p.prime.size());
    BN_bn2binpad(x.get(), exp.data(), static_cast<int>(exp.size()));
    Wiped<kCredentialBlock> fill;
    if (RAND_bytes(fill.b.data(), static_cast<int>(fill.b.size())) != 1)
        return fail(ErrorCode::Internal, "random padding failed");
    auto r = dhRespond(p, exp, username, password, fill.b);
    secureZero(exp.data(), exp.size());
    return r;
}

// ---------------------------------------------------------------- type 33

std::vector<std::uint8_t> rsaKeyRequest() {
    std::vector<std::uint8_t> v;
    put32(v, 10);
    put16(v, 0x0100);
    v.insert(v.end(), {'R', 'S', 'A', '1'});
    put16(v, 0);
    put16(v, 0);
    return v;
}

Result<std::size_t> rsaKeyBits(std::span<const std::uint8_t> der) {
    if (der.empty() || der.size() > kMaxRsaKeyDer)
        return fail(ErrorCode::ProtocolError, "server RSA key has an implausible size");
    std::unique_ptr<EVP_PKEY, PkeyFree> key(parseRsaKey(der));
    if (!key)
        return fail(ErrorCode::ProtocolError, "server RSA key is not a DER RSA public key");
    const auto bits = static_cast<std::size_t>(EVP_PKEY_get_bits(key.get()));
    if (bits < kMinRsaBits)
        return fail(ErrorCode::Unsupported,
                    "server RSA key has " + std::to_string(bits) + " bits; at least 2048 are required");
    if (bits > 16384)
        return fail(ErrorCode::ProtocolError, "server RSA key too large");
    return bits;
}

Result<std::vector<std::uint8_t>> rsaCredentialPacket(std::span<const std::uint8_t> der, std::string_view username,
                                                      std::span<const std::uint8_t> password,
                                                      std::span<const std::uint8_t, 16> aesKey,
                                                      std::span<const std::uint8_t, kCredentialBlock> fill) {
    if (auto bits = rsaKeyBits(der); !bits)
        return std::unexpected(bits.error());
    std::unique_ptr<EVP_PKEY, PkeyFree> key(parseRsaKey(der));
    Wiped<kCredentialBlock> plain;
    if (auto st = packCredentials(username, password, fill, plain.b); !st)
        return std::unexpected(st.error());
    std::array<std::uint8_t, kCredentialBlock> enc{};
    if (auto st = aes128Ecb(aesKey, plain.b, enc, true); !st)
        return std::unexpected(st.error());
    std::unique_ptr<EVP_PKEY_CTX, PkeyCtxFree> ctx(EVP_PKEY_CTX_new(key.get(), nullptr));
    std::size_t outLen = 0;
    if (!ctx || EVP_PKEY_encrypt_init(ctx.get()) != 1 ||
        EVP_PKEY_CTX_set_rsa_padding(ctx.get(), RSA_PKCS1_PADDING) != 1 ||
        EVP_PKEY_encrypt(ctx.get(), nullptr, &outLen, aesKey.data(), aesKey.size()) != 1)
        return fail(ErrorCode::Internal, "RSA encryption setup failed");
    std::vector<std::uint8_t> wrapped(outLen);
    if (EVP_PKEY_encrypt(ctx.get(), wrapped.data(), &outLen, aesKey.data(), aesKey.size()) != 1)
        return fail(ErrorCode::Internal, "RSA encryption failed");
    wrapped.resize(outLen);
    std::vector<std::uint8_t> v;
    const std::size_t body = 2 + 4 + 2 + kCredentialBlock + 2 + wrapped.size();
    put32(v, static_cast<std::uint32_t>(body));
    put16(v, 0x0100);
    v.insert(v.end(), {'R', 'S', 'A', '1'});
    put16(v, 1);
    v.insert(v.end(), enc.begin(), enc.end());
    put16(v, 1);
    v.insert(v.end(), wrapped.begin(), wrapped.end());
    return v;
}

Result<std::vector<std::uint8_t>> rsaCredentialPacket(std::span<const std::uint8_t> der, std::string_view username,
                                                      std::span<const std::uint8_t> password) {
    Wiped<16> aesKey;
    Wiped<kCredentialBlock> fill;
    if (RAND_bytes(aesKey.b.data(), 16) != 1 || RAND_bytes(fill.b.data(), static_cast<int>(fill.b.size())) != 1)
        return fail(ErrorCode::Internal, "random generation failed");
    return rsaCredentialPacket(der, username, password, aesKey.b, fill.b);
}

}  // namespace remotewm::rfb::apple
