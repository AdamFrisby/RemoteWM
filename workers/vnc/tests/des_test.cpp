#include "remotewm/rfb/des.h"

#include <gtest/gtest.h>
#include <openssl/evp.h>

#include <array>
#include <cstring>
#include <random>

using namespace remotewm::rfb;

namespace {
std::array<std::uint8_t, 8> hex8(const char* s) {
    std::array<std::uint8_t, 8> out{};
    for (int i = 0; i < 8; ++i) {
        unsigned v = 0;
        std::sscanf(s + 2 * i, "%2x", &v);
        out[i] = static_cast<std::uint8_t>(v);
    }
    return out;
}
}  // namespace

TEST(Des, KnownAnswerVectors) {
    struct V {
        const char* key;
        const char* pt;
        const char* ct;
    };
    const V vectors[] = {
        {"133457799BBCDFF1", "0123456789ABCDEF", "85E813540F0AB405"},  // classic worked example
        {"0123456789ABCDEF", "4E6F772069732074", "3FA40E8A984D4815"},  // FIPS 81 "Now is t"
        {"0101010101010101", "8000000000000000", "95F8A5E5DD31D900"},  // NBS SP 500-20 IP test
        {"8001010101010101", "0000000000000000", "95A8D72813DAA94D"},  // variable key test
        {"0000000000000000", "0000000000000000", "8CA64DE9C1B123A7"},
        {"FFFFFFFFFFFFFFFF", "FFFFFFFFFFFFFFFF", "7359B2163E4EDC58"},
    };
    for (const auto& v : vectors) {
        Des des(hex8(v.key));
        std::uint8_t out[8], back[8];
        des.encryptBlock(hex8(v.pt).data(), out);
        EXPECT_EQ(0, std::memcmp(out, hex8(v.ct).data(), 8)) << v.key;
        des.decryptBlock(out, back);
        EXPECT_EQ(0, std::memcmp(back, hex8(v.pt).data(), 8)) << v.key;
    }
}

// Cross-check against OpenSSL: 3DES-EDE with K1=K2=K3 is single DES.
TEST(Des, MatchesOpenSslOnRandomVectors) {
    std::mt19937 rng(1234);
    for (int iter = 0; iter < 200; ++iter) {
        std::array<std::uint8_t, 8> key{}, pt{};
        for (auto& b : key)
            b = static_cast<std::uint8_t>(rng());
        for (auto& b : pt)
            b = static_cast<std::uint8_t>(rng());
        std::uint8_t mine[8];
        Des(key).encryptBlock(pt.data(), mine);
        std::uint8_t key3[24];
        for (int i = 0; i < 3; ++i)
            std::memcpy(key3 + 8 * i, key.data(), 8);
        EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
        ASSERT_EQ(1, EVP_EncryptInit_ex(ctx, EVP_des_ede3_ecb(), nullptr, key3, nullptr));
        EVP_CIPHER_CTX_set_padding(ctx, 0);
        std::uint8_t ref[16];
        int len = 0;
        ASSERT_EQ(1, EVP_EncryptUpdate(ctx, ref, &len, pt.data(), 8));
        EVP_CIPHER_CTX_free(ctx);
        ASSERT_EQ(8, len);
        ASSERT_EQ(0, std::memcmp(mine, ref, 8)) << "iteration " << iter;
    }
}

TEST(Des, VncAuthUsesBitReversedKey) {
    // Password "password" (0x70..) bit-reversed per byte gives key 0E 86 CE CE EE F6 4E 26.
    const std::string pw = "password";
    std::uint8_t challenge[16], response[16], expected[16];
    for (int i = 0; i < 16; ++i)
        challenge[i] = static_cast<std::uint8_t>(i * 17 + 3);
    vncAuthResponse({reinterpret_cast<const std::uint8_t*>(pw.data()), pw.size()}, challenge, response);
    Des des({0x0E, 0x86, 0xCE, 0xCE, 0xEE, 0xF6, 0x4E, 0x26});
    des.encryptBlock(challenge, expected);
    des.encryptBlock(challenge + 8, expected + 8);
    EXPECT_EQ(0, std::memcmp(response, expected, 16));
    // Passwords are truncated to 8 characters and zero padded.
    std::uint8_t r2[16], r3[16];
    const std::string longPw = "passwordEXTRA", shortPw = "pw";
    vncAuthResponse({reinterpret_cast<const std::uint8_t*>(longPw.data()), longPw.size()}, challenge, r2);
    EXPECT_EQ(0, std::memcmp(response, r2, 16));
    vncAuthResponse({reinterpret_cast<const std::uint8_t*>(shortPw.data()), shortPw.size()}, challenge, r3);
    Des shortDes({0x0E, 0xEE, 0, 0, 0, 0, 0, 0});
    shortDes.encryptBlock(challenge, expected);
    EXPECT_EQ(0, std::memcmp(r3, expected, 8));
}
