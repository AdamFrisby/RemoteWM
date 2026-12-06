// Bespoke UDP transport: X25519 + PSK handshake, AEAD (AES-256-GCM where the CPU has AES-NI, else
// ChaCha20-Poly1305-IETF) per datagram, anti-replay window, paced video queue. Wire format: libs/stream/README.md.
//
// Prototype keying: a 32-byte pre-shared key (file, 0600). Real integration: the PSK is a per-session secret that
// core derives from the companion's pinned mTLS channel (TLS exporter "EXPORTER-remotewm-stream-v1", context = session
// id) and hands to the worker over the one-shot credential descriptor; the handshake below then adds forward
// secrecy (ephemeral X25519) and mutual proof of the session secret.
#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#endif

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "remotewm/stream/transport.h"

namespace remotewm::stream {

struct UdpOptions {
    PacingConfig pacing;
    bool allowAesGcm = true;  // negotiated: used only when both ends offer it
};

class UdpTransport final : public Transport {
public:
    static Result<std::unique_ptr<UdpTransport>> listen(const std::string& bindAddress, std::uint16_t port,
                                                        std::span<const std::uint8_t> psk, UdpOptions options = {});
    static Result<std::unique_ptr<UdpTransport>> connect(const std::string& host, std::uint16_t port,
                                                         std::span<const std::uint8_t> psk, UdpOptions options = {});
    ~UdpTransport() override;

    int fd() const override { return fd_; }
    void onReadable() override;
    std::uint64_t nextTimeoutNs() const override;
    void onTimeout() override;
    remotewm::Status send(Channel ch, std::span<const std::uint8_t> msg, std::uint32_t frameId = 0) override;
    void flush() override;
    bool established() const override { return established_; }
    bool failed() const override { return !failure_.empty(); }
    std::string failure() const override { return failure_; }
    TransportStats stats() const override { return stats_; }
    std::string describe() const override;
    std::uint16_t localPort() const;  // the bound UDP port (listen with port 0 = ephemeral)

    struct Keys;  // opaque, wiped on destruction

private:
    UdpTransport() = default;
    void handleDatagram(std::span<const std::uint8_t> d, const sockaddr_in& from);
    void handleClientHello(std::span<const std::uint8_t> d, const sockaddr_in& from);
    void handleServerHello(std::span<const std::uint8_t> d);
    void sendClientHello();
    remotewm::Status sealAndSend(std::span<const std::uint8_t> msg);
    bool replayCheck(std::uint64_t counter);
    void sendRaw(std::span<const std::uint8_t> d);

    int fd_ = -1;
    bool server_ = false, established_ = false;
    std::string failure_;
    sockaddr_in peer_{};
    bool havePeer_ = false;
    UdpOptions options_;
    std::unique_ptr<Keys> keys_;
    std::uint32_t connId_ = 0;
    std::uint64_t txCounter_ = 0;
    std::uint64_t rxHighest_ = 0;
    std::array<std::uint64_t, 16> rxWindow_{};  // 1024-bit sliding window below rxHighest_
    std::uint64_t lastRxNs_ = 0, nextHelloNs_ = 0;
    std::vector<std::uint8_t> clientHello_, serverHello_;   // cached for retransmission
    std::deque<std::array<std::uint8_t, 32>> seenClientNonces_;
    // pacing
    std::deque<std::vector<std::uint8_t>> videoQueue_;
    double tokensBytes_ = 0;
    std::uint64_t lastRefillNs_ = 0;
    bool aesgcm_ = false;
    TransportStats stats_;
};

}  // namespace remotewm::stream
