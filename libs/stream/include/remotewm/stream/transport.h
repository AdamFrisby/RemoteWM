// Pluggable session transport (ADR 0013 + amendment "QUIC as the session transport").
//
// A Transport moves app messages (wire.h) between one sender (remotewm-host side, "server") and one receiver
// (remotewm-stream-worker, "client"). It is single-threaded: every call happens on the thread that runs its loop
// (poll on fd(), call onReadable()/onTimeout(), then flush()). Messages are delivered in order per channel only
// where the channel is reliable; unreliable channels may drop or reorder.
//
//   Channel     bespoke UDP (udp_transport.h)        QUIC (quic_transport.h)
//   Video       AEAD datagram, paced                 DATAGRAM frame (or a stream per frame, reset when stale)
//   Feedback    AEAD datagram                        DATAGRAM frame
//   Status      AEAD datagram                        DATAGRAM frame
//   Input       AEAD datagram, app redundancy        reliable stream (or DATAGRAM + app redundancy)
//   Cursor      AEAD datagram, resent until acked    reliable stream
//   Config      AEAD datagram, resent until echoed   reliable stream
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

#include "remotewm/base/result.h"

namespace remotewm::stream {

enum class Channel : std::uint8_t { Video, Feedback, Status, Input, Cursor, Config };

struct TransportStats {
    std::uint64_t bytesSent = 0, bytesReceived = 0;       // UDP payload bytes incl. all overhead
    std::uint64_t datagramsSent = 0, datagramsReceived = 0;
    std::uint64_t rejected = 0;                           // failed authentication / parsing
    std::uint64_t dropped = 0;                            // video dropped by the transport (stale / no room)
    std::uint64_t smoothedRttNs = 0;
    std::uint64_t cwndBytes = 0;                          // QUIC only
    std::uint64_t queuedVideo = 0;                        // currently waiting for pacing / congestion window
};

class Transport {
public:
    using Handler = std::function<void(std::span<const std::uint8_t> msg)>;
    virtual ~Transport() = default;

    void setHandler(Handler h) { handler_ = std::move(h); }
    virtual int fd() const = 0;
    virtual void onReadable() = 0;
    // Absolute CLOCK_MONOTONIC deadline for onTimeout(), UINT64_MAX when none.
    virtual std::uint64_t nextTimeoutNs() const = 0;
    virtual void onTimeout() = 0;
    // Queues (or sends) one app message. Video may be paced / congestion-limited; everything else goes first.
    // `frameId` lets stream-per-frame video variants group fragments; ignored elsewhere.
    virtual remotewm::Status send(Channel ch, std::span<const std::uint8_t> msg, std::uint32_t frameId = 0) = 0;
    // Pushes queued data to the network (call after a batch of send()s and after onReadable()/onTimeout()).
    virtual void flush() = 0;
    virtual bool established() const = 0;
    virtual bool failed() const = 0;
    virtual std::string failure() const { return {}; }
    virtual TransportStats stats() const = 0;
    virtual std::string describe() const = 0;

protected:
    void deliver(std::span<const std::uint8_t> msg) {
        if (handler_) handler_(msg);
    }
    Handler handler_;
};

// Pacing parameters shared by both transports.
struct PacingConfig {
    std::uint64_t rateBitsPerSec = 2'000'000'000ull;  // 0 = unpaced
    std::uint32_t burstPackets = 32;                  // sent back to back before pacing kicks in
};

}  // namespace remotewm::stream
