// Apple (macOS Screen Sharing) RFB authentication, implemented from public protocol descriptions only.
//
// Security type 30, "Diffie-Hellman Authentication" (rfbproto, https://github.com/rfbproto/rfbproto,
// section "Diffie-Hellman Authentication"; IANA RFB security type registry). The server sends
//   U16 generator, U16 key-size, key-size bytes prime modulus, key-size bytes server public value.
// The client runs finite-field DH, takes MD5(shared secret) as an AES-128 key and sends
//   128 bytes AES-128-ECB(username[64] || password[64]), then key-size bytes client public value,
// where each 64-byte field is UTF-8, NUL-terminated and filled up to 64 bytes with random data.
// SecurityResult follows as usual.
//
// Security type 33, Apple "RSA" authentication. No published specification exists. The wire format here
// follows the reverse-engineering notes in https://gist.github.com/barneygale/f5dfcb1dd87a0533aeb13bda798223f2
// (read only; no code taken) and is UNVERIFIED against a real Mac:
//   client  U32 len=10, U16 0x0100, "RSA1", U16 0 (no credentials), U16 0 (no AES key)    [same write as the type byte]
//   server  U32 len, U16 version, U32 keyLen, keyLen bytes DER public key, U8 0
//   client  U32 len, U16 0x0100, "RSA1", U16 1, 128 bytes AES-128-ECB(credentials), U16 1,
//           RSA-PKCS#1-v1.5(random AES-128 key) under the server key
//   server  U32 (observed 0), then the standard SecurityResult.
// Types 35 and 36 (Apple SRP variants) have no public description and are not implemented.
//
// Neither scheme encrypts the session that follows, and neither authenticates the server: they protect the
// password from a passive observer only. The engine therefore gates them like other plaintext schemes.
#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::rfb::apple {

constexpr std::size_t kFieldSize = 64;  // each credential field, NUL included
constexpr std::size_t kCredentialBlock = 2 * kFieldSize;
constexpr std::size_t kMinDhKeyBytes = 128;   // refuse DH groups below 1024 bits
constexpr std::size_t kMaxDhKeyBytes = 1024;  // 8192 bits: bounds the work a hostile server can cause
constexpr std::size_t kMinRsaBits = 2048;
constexpr std::size_t kMaxRsaKeyDer = 4096;

// username[64] || password[64]: each UTF-8, NUL-terminated, the rest taken from `fill`.
// InvalidArgument when a field (plus its NUL) does not fit or contains a NUL.
Status packCredentials(std::string_view username, std::span<const std::uint8_t> password,
                       std::span<const std::uint8_t, kCredentialBlock> fill,
                       std::span<std::uint8_t, kCredentialBlock> out) noexcept;

// AES-128-ECB over whole blocks, no padding (in.size() must be a multiple of 16).
Status aes128Ecb(std::span<const std::uint8_t, 16> key, std::span<const std::uint8_t> in, std::span<std::uint8_t> out,
                 bool encrypt);
std::array<std::uint8_t, 16> md5(std::span<const std::uint8_t> data);

struct DhServerParams {
    std::uint16_t generator = 0;
    std::vector<std::uint8_t> prime;         // key-size bytes, big-endian
    std::vector<std::uint8_t> serverPublic;  // key-size bytes, big-endian
};
struct DhResponse {
    std::vector<std::uint8_t> encryptedCredentials;  // 128 bytes
    std::vector<std::uint8_t> clientPublic;          // key-size bytes
};

// Validates the server's parameters (sizes, odd modulus, 1 < g, y < p-1). Unsupported for a group below
// kMinDhKeyBytes, ProtocolError for malformed values.
Status validateDh(const DhServerParams& p);
// Deterministic core (test vectors): `clientPrivate` is the exponent, `fill` the padding bytes.
Result<DhResponse> dhRespond(const DhServerParams& p, std::span<const std::uint8_t> clientPrivate,
                             std::string_view username, std::span<const std::uint8_t> password,
                             std::span<const std::uint8_t, kCredentialBlock> fill);
// Production: random exponent and padding from the OpenSSL CSPRNG.
Result<DhResponse> dhRespond(const DhServerParams& p, std::string_view username,
                             std::span<const std::uint8_t> password);
// MD5(left-padded shared secret) for a given exponent and peer value; exposed for the test server.
Result<std::array<std::uint8_t, 16>> dhSharedKey(std::span<const std::uint8_t> prime,
                                                 std::span<const std::uint8_t> privateExp,
                                                 std::span<const std::uint8_t> peerPublic);

// ---- type 33 ----
std::vector<std::uint8_t> rsaKeyRequest();  // the 14-byte first client packet
// RSA public key from the server's DER (SubjectPublicKeyInfo, or PKCS#1 RSAPublicKey). Returns the key size in
// bits on success; Unsupported below kMinRsaBits.
Result<std::size_t> rsaKeyBits(std::span<const std::uint8_t> der);
// The complete credential packet (length prefix included). `aesKey`/`fill` may be supplied for tests.
Result<std::vector<std::uint8_t>> rsaCredentialPacket(std::span<const std::uint8_t> der, std::string_view username,
                                                      std::span<const std::uint8_t> password);
Result<std::vector<std::uint8_t>> rsaCredentialPacket(std::span<const std::uint8_t> der, std::string_view username,
                                                      std::span<const std::uint8_t> password,
                                                      std::span<const std::uint8_t, 16> aesKey,
                                                      std::span<const std::uint8_t, kCredentialBlock> fill);
std::string sha256Hex(std::span<const std::uint8_t> data);

}  // namespace remotewm::rfb::apple
