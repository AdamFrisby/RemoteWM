#pragma once
// Length-prefixed protobuf framing: u32 little-endian payload length, then payload.
// All input is treated as hostile: oversize frames are a hard error (design 24.1, 32.5).
#include <cstddef>
#include <cstdint>
#include <deque>

#include <QByteArray>
#include <google/protobuf/message_lite.h>

#include "rws/base/result.h"

namespace rws::ipc {

inline constexpr std::uint32_t kDefaultMaxMessageBytes = 4u * 1024u * 1024u;
inline constexpr std::size_t kFrameHeaderBytes = 4;

// Header + payload. Fails with ResourceExhausted when payload exceeds maxBytes.
Result<QByteArray> encodeFrame(const QByteArray& payload, std::uint32_t maxBytes = kDefaultMaxMessageBytes);
Result<QByteArray> encodeFrame(const google::protobuf::MessageLite& message,
                               std::uint32_t maxBytes = kDefaultMaxMessageBytes);

// Strict parse of a complete payload; ProtocolError on malformed input.
Status parsePayload(const QByteArray& payload, google::protobuf::MessageLite* out);

template <typename M>
Result<M> parseMessage(const QByteArray& payload) {
    M m;
    if (auto s = parsePayload(payload, &m); !s) return std::unexpected(s.error());
    return m;
}

// Incremental decoder. After feed() returns an error the decoder is poisoned and the
// caller MUST drop the connection.
class FrameDecoder {
public:
    explicit FrameDecoder(std::uint32_t maxBytes = kDefaultMaxMessageBytes) : max_(maxBytes) {}
    void setMaxMessageBytes(std::uint32_t maxBytes) { max_ = maxBytes; }
    std::uint32_t maxMessageBytes() const { return max_; }

    Status feed(const char* data, std::size_t size);
    Status feed(const QByteArray& data) { return feed(data.constData(), static_cast<std::size_t>(data.size())); }
    bool hasFrame() const { return !ready_.empty(); }
    QByteArray takeFrame();  // precondition: hasFrame()
    bool failed() const { return failed_; }

private:
    std::uint32_t max_;
    QByteArray buffer_;
    std::deque<QByteArray> ready_;
    bool failed_ = false;
};

}  // namespace rws::ipc
