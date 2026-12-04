#include "rws/ipc/framing.h"

#include <limits>

namespace rws::ipc {

namespace {
void putU32(char* p, std::uint32_t v) {
    p[0] = static_cast<char>(v & 0xff);
    p[1] = static_cast<char>((v >> 8) & 0xff);
    p[2] = static_cast<char>((v >> 16) & 0xff);
    p[3] = static_cast<char>((v >> 24) & 0xff);
}
std::uint32_t getU32(const char* p) {
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    return static_cast<std::uint32_t>(u[0]) | (static_cast<std::uint32_t>(u[1]) << 8) |
           (static_cast<std::uint32_t>(u[2]) << 16) | (static_cast<std::uint32_t>(u[3]) << 24);
}
}  // namespace

Result<QByteArray> encodeFrame(const QByteArray& payload, std::uint32_t maxBytes) {
    if (static_cast<std::uint64_t>(payload.size()) > maxBytes)
        return fail(ErrorCode::ResourceExhausted, "ipc message exceeds maximum size");
    QByteArray out;
    out.resize(static_cast<qsizetype>(kFrameHeaderBytes));
    putU32(out.data(), static_cast<std::uint32_t>(payload.size()));
    out.append(payload);
    return out;
}

Result<QByteArray> encodeFrame(const google::protobuf::MessageLite& message, std::uint32_t maxBytes) {
    const std::size_t size = message.ByteSizeLong();
    if (size > maxBytes || size > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(ErrorCode::ResourceExhausted, "ipc message exceeds maximum size");
    QByteArray out;
    out.resize(static_cast<qsizetype>(kFrameHeaderBytes + size));
    putU32(out.data(), static_cast<std::uint32_t>(size));
    if (!message.SerializeToArray(out.data() + kFrameHeaderBytes, static_cast<int>(size)))
        return fail(ErrorCode::Internal, "protobuf serialization failed");
    return out;
}

Status parsePayload(const QByteArray& payload, google::protobuf::MessageLite* out) {
    if (payload.size() > std::numeric_limits<int>::max())
        return fail(ErrorCode::ResourceExhausted, "ipc payload too large");
    if (!out->ParseFromArray(payload.constData(), static_cast<int>(payload.size())))
        return fail(ErrorCode::ProtocolError, "malformed protobuf payload");
    return {};
}

Status FrameDecoder::feed(const char* data, std::size_t size) {
    if (failed_) return fail(ErrorCode::ProtocolError, "frame decoder already failed");
    buffer_.append(data, static_cast<qsizetype>(size));
    qsizetype offset = 0;
    while (buffer_.size() - offset >= static_cast<qsizetype>(kFrameHeaderBytes)) {
        const std::uint32_t len = getU32(buffer_.constData() + offset);
        if (len > max_) {
            failed_ = true;
            buffer_.clear();
            ready_.clear();
            return fail(ErrorCode::ResourceExhausted, "ipc frame exceeds maximum size");
        }
        const qsizetype total = static_cast<qsizetype>(kFrameHeaderBytes) + static_cast<qsizetype>(len);
        if (buffer_.size() - offset < total) break;
        ready_.push_back(buffer_.mid(offset + static_cast<qsizetype>(kFrameHeaderBytes), static_cast<qsizetype>(len)));
        offset += total;
    }
    if (offset > 0) buffer_.remove(0, offset);
    return {};
}

QByteArray FrameDecoder::takeFrame() {
    QByteArray f = std::move(ready_.front());
    ready_.pop_front();
    return f;
}

}  // namespace rws::ipc
