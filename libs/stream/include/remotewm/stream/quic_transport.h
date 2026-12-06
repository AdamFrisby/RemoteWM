// QUIC transport (RFC 9000 + DATAGRAM, RFC 9221) on ngtcp2 (MIT) with OpenSSL 3.5's QUIC TLS API (ADR 0013 amendment).
//
//   * TLS 1.3, mutual authentication with self-signed certificates pinned by SHA-256 fingerprint of the DER
//     certificate (exactly the companion's trust model, apps/companion/README.md); no CA, no hostname.
//   * Video, Feedback and Status in DATAGRAM frames (unreliable, app-level FEC/NACK as on bespoke UDP), or - with
//     `videoStreams` - one unidirectional stream per frame, reset when it is two frames stale.
//   * Input (client uni stream), Config (client uni stream), Cursor (server uni stream): reliable, independent
//     streams, so neither blocks the other nor waits behind video. `inputDatagrams` sends Input as DATAGRAMs with the
//     app's redundancy instead (to compare retransmission-timer delay against redundancy under loss).
//   * Congestion control: ngtcp2's CUBIC (default), BBRv2 or Reno; pacing by ngtcp2. ack delay 1 ms (default 25 ms).
#pragma once
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "remotewm/base/net.h"  // sockaddr_in (BSD headers / Winsock)
#include "remotewm/stream/transport.h"

namespace remotewm::stream {

struct QuicOptions {
    std::string certFile, keyFile;      // own identity (PEM); key file must be 0600
    std::string peerFingerprintSha256;  // lowercase hex of the peer's DER certificate; required
    std::string cc = "cubic";           // cubic | bbr | reno
    bool videoStreams = false;          // stream per frame (reset when stale) instead of DATAGRAM
    bool inputDatagrams = false;        // Input as DATAGRAM + app redundancy instead of a stream
    std::uint64_t maxAckDelayNs = 1'000'000;
    std::uint64_t initialRttNs = 10'000'000;
};

class QuicTransport final : public Transport {
public:
    static Result<std::unique_ptr<QuicTransport>> listen(const std::string& bindAddress, std::uint16_t port,
                                                         QuicOptions o);
    static Result<std::unique_ptr<QuicTransport>> connect(const std::string& host, std::uint16_t port, QuicOptions o);
    ~QuicTransport() override;

    int fd() const override { return fd_; }
    void onReadable() override;
    std::uint64_t nextTimeoutNs() const override;
    void onTimeout() override;
    remotewm::Status send(Channel ch, std::span<const std::uint8_t> msg, std::uint32_t frameId = 0) override;
    void flush() override;
    bool established() const override { return established_; }
    bool failed() const override { return !failure_.empty(); }
    std::string failure() const override { return failure_; }
    TransportStats stats() const override;
    std::string describe() const override;
    bool inputReliable() const noexcept { return !opts_.inputDatagrams; }

    struct Impl;  // ngtcp2/OpenSSL state

private:
    QuicTransport();
    friend struct Impl;
    int fd_ = -1;
    bool server_ = false, established_ = false;
    std::string failure_;
    QuicOptions opts_;
    std::unique_ptr<Impl> impl_;
    TransportStats stats_;
};

// SHA-256 of a PEM certificate file's DER encoding, lowercase hex.
Result<std::string> certificateFingerprint(const std::string& pemFile);

}  // namespace remotewm::stream
