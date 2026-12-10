// Shared TLS 1.3 / framing / small crypto helpers for remotewm-companion and its client.
// Qt-free; OpenSSL only. Internal to apps/companion (not a public RemoteWM API).
#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"

struct ssl_st;
struct ssl_ctx_st;

namespace remotewm::companion::tls {

struct Identity {
    std::string certificatePem;  // self-signed Ed25519 certificate (public)
    std::string privateKeyPem;   // SECRET: PKCS#8 PEM. Never log.
};

Result<Identity> generateIdentity(std::string_view commonName);
// Lowercase hex SHA-256 of the DER certificate.
Result<std::string> fingerprintOfPem(std::string_view certificatePem);

using Bytes32 = std::array<std::uint8_t, 32>;
Bytes32 sha256(std::string_view data);
Bytes32 hmacSha256(std::span<const std::uint8_t> key, std::string_view data);
bool constantTimeEqual(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept;
Status randomBytes(std::span<std::uint8_t> out);
std::string toHex(std::span<const std::uint8_t> data);
Result<std::vector<std::uint8_t>> fromHex(std::string_view hex);

class Context {
public:
    // TLS 1.3 only; presents `identity`; requires a peer certificate but accepts any chain:
    // the caller MUST check Connection::peerFingerprint() against its pin.
    static Result<std::shared_ptr<Context>> create(const Identity& identity, bool server);
    ~Context();
    ssl_ctx_st* native() const noexcept { return ctx_; }

private:
    ssl_ctx_st* ctx_ = nullptr;
};

// Outcome of Connection::relay(). Byte counts are metadata (safe to audit).
struct RelayResult {
    enum class End { TlsPeerClosed, PlainClosed, Stopped, Error } end = End::Error;
    std::uint64_t tlsToPlain = 0, plainToTls = 0;
};

class Connection {
public:
    static Result<std::unique_ptr<Connection>> connect(Context& ctx, const std::string& host, std::uint16_t port,
                                                       std::chrono::milliseconds timeout);
    // Takes ownership of `fd` (closed on failure too).
    static Result<std::unique_ptr<Connection>> accept(Context& ctx, int fd, std::chrono::milliseconds timeout);
    ~Connection();

    const std::string& peerFingerprint() const noexcept { return peerFingerprint_; }
    // RFC 8446 7.5 exporter of this connection. `context` empty: exported without a context (enrolment);
    // otherwise with that context value (stream session secrets: context = session id).
    Result<Bytes32> exportKeyingMaterial(std::string_view label, std::string_view context = {});
    Status writeAll(std::span<const std::uint8_t> data);
    // Replaces the total deadline for each subsequent framed read or write.
    void setIoTimeout(std::chrono::milliseconds timeout);

    // Turns this connection into an opaque byte pipe to `plainFd` (a connected stream socket,
    // NOT owned) until either side closes, an error occurs, or shouldStop() returns true (polled
    // at least every 100 ms). Single-threaded and non-blocking with bounded buffers, so a slow
    // side back-pressures the other. Data already buffered towards the surviving side is flushed
    // (bounded) before returning. The connection must not be used for frames afterwards.
    RelayResult relay(int plainFd, const std::function<bool()>& shouldStop);

private:
    friend Result<std::string> readFrame(Connection& connection);
    using Deadline = std::chrono::steady_clock::time_point;
    Connection() = default;
    Status readExact(std::span<std::uint8_t> out, Deadline deadline);
    std::chrono::milliseconds ioTimeout_{0};
    Status handshake(Context& ctx, bool server, std::chrono::milliseconds timeout);
    int fd_ = -1;
    ssl_st* ssl_ = nullptr;
    std::string peerFingerprint_;
};

inline constexpr std::size_t kMaxFrame = 64 * 1024;
Status writeFrame(Connection& c, const std::string& payload);
Result<std::string> readFrame(Connection& c);

// Enrolment proof (see companion.proto). role is "client" or "server".
std::string normaliseEnrolCode(std::string_view code);  // strips '-'/' ', lowercases
Bytes32 enrolKeyFromCode(std::string_view code);
Bytes32 enrolProof(const Bytes32& enrolKey, std::string_view role, const Bytes32& exporter);
inline constexpr std::string_view kEnrolExporterLabel = "EXPORTER-remotewm-companion-enrol";
// ADR 0013: session secret of one native stream session (context = the 16-byte session id).
inline constexpr std::string_view kStreamExporterLabel = "EXPORTER-remotewm-stream-v1";

}  // namespace remotewm::companion::tls
