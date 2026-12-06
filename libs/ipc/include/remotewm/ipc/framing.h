#pragma once
// Length-prefixed protobuf framing: one u32 little-endian header word, then the payload.
//   header bits 0..28  payload length in bytes (<= kMaxFrameBytes, and <= the negotiated maximum)
//   header bits 29..31 number of file descriptors (0..kMaxFdsPerMessage) that travel with this frame
//                      as SCM_RIGHTS ancillary data attached to the frame's first byte
// A frame without descriptors is byte-identical to the original "u32 length + payload" format.
// All input is treated as hostile: oversize frames and bad fd counts are hard errors (design 24.1, 32.5).
#include <google/protobuf/message_lite.h>

#include <QByteArray>
#include <cstddef>
#include <cstdint>
#include <deque>

#include "remotewm/base/result.h"

namespace remotewm::ipc {

inline constexpr std::uint32_t kDefaultMaxMessageBytes = 4u * 1024u * 1024u;
inline constexpr std::size_t kFrameHeaderBytes = 4;
inline constexpr std::size_t kMaxFdsPerMessage = 4;
inline constexpr unsigned kFrameFdCountShift = 29;
inline constexpr std::uint32_t kMaxFrameBytes = (1u << kFrameFdCountShift) - 1u;

// Header word for a frame of `payloadBytes` carrying `fdCount` descriptors (both already validated).
constexpr std::uint32_t makeFrameHeader(std::uint32_t payloadBytes, std::size_t fdCount = 0) {
    return (payloadBytes & kMaxFrameBytes) | (static_cast<std::uint32_t>(fdCount) << kFrameFdCountShift);
}

// Header + payload. Fails with ResourceExhausted when payload exceeds maxBytes.
// InvalidArgument when fdCount exceeds kMaxFdsPerMessage.
Result<QByteArray> encodeFrame(const QByteArray& payload, std::uint32_t maxBytes = kDefaultMaxMessageBytes,
                               std::size_t fdCount = 0);
Result<QByteArray> encodeFrame(const google::protobuf::MessageLite& message,
                               std::uint32_t maxBytes = kDefaultMaxMessageBytes, std::size_t fdCount = 0);

// Strict parse of a complete payload; ProtocolError on malformed input.
Status parsePayload(const QByteArray& payload, google::protobuf::MessageLite* out);

template <typename M>
Result<M> parseMessage(const QByteArray& payload) {
    M m;
    if (auto s = parsePayload(payload, &m); !s)
        return std::unexpected(s.error());
    return m;
}

// Incremental decoder. After feed() returns an error the decoder is poisoned and the
// caller MUST drop the connection.
class FrameDecoder {
public:
    explicit FrameDecoder(std::uint32_t maxBytes = kDefaultMaxMessageBytes)
        : max_(maxBytes > kMaxFrameBytes ? kMaxFrameBytes : maxBytes) {}
    void setMaxMessageBytes(std::uint32_t maxBytes) { max_ = maxBytes > kMaxFrameBytes ? kMaxFrameBytes : maxBytes; }
    std::uint32_t maxMessageBytes() const { return max_; }

    Status feed(const char* data, std::size_t size);
    Status feed(const QByteArray& data) { return feed(data.constData(), static_cast<std::size_t>(data.size())); }
    bool hasFrame() const { return !ready_.empty(); }
    // Number of descriptors the next ready frame declares (0..kMaxFdsPerMessage). Precondition: hasFrame().
    std::size_t nextFrameFdCount() const { return ready_.front().fdCount; }
    QByteArray takeFrame();  // precondition: hasFrame()
    bool failed() const { return failed_; }

    // Bytes of an incomplete frame currently buffered (0 = the stream is at a frame boundary).
    std::size_t partialBytes() const { return static_cast<std::size_t>(buffer_.size()); }
    // How many descriptors may legitimately have arrived for the incomplete frame: 0 at a frame
    // boundary, the declared count once its header is complete, kMaxFdsPerMessage while the header
    // itself is still incomplete.
    std::size_t partialFdAllowance() const;

private:
    std::uint32_t max_;
    struct Ready {
        QByteArray payload;
        std::size_t fdCount = 0;
    };
    QByteArray buffer_;
    std::deque<Ready> ready_;
    bool failed_ = false;
};

}  // namespace remotewm::ipc
