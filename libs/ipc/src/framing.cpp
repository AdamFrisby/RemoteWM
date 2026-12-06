#include "remotewm/ipc/framing.h"

#include <limits>

namespace remotewm::ipc {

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

Result<QByteArray> encodeFrame(const QByteArray& payload, std::uint32_t maxBytes, std::size_t fdCount) {
    if (fdCount > kMaxFdsPerMessage)
        return fail(ErrorCode::InvalidArgument, "too many file descriptors for one ipc message");
    if (static_cast<std::uint64_t>(payload.size()) > maxBytes ||
        static_cast<std::uint64_t>(payload.size()) > kMaxFrameBytes)
        return fail(ErrorCode::ResourceExhausted, "ipc message exceeds maximum size");
    QByteArray out;
    out.resize(static_cast<qsizetype>(kFrameHeaderBytes));
    putU32(out.data(), makeFrameHeader(static_cast<std::uint32_t>(payload.size()), fdCount));
    out.append(payload);
    return out;
}

Result<QByteArray> encodeFrame(const google::protobuf::MessageLite& message, std::uint32_t maxBytes,
                               std::size_t fdCount) {
    if (fdCount > kMaxFdsPerMessage)
        return fail(ErrorCode::InvalidArgument, "too many file descriptors for one ipc message");
    const std::size_t size = message.ByteSizeLong();
    if (size > maxBytes || size > kMaxFrameBytes)
        return fail(ErrorCode::ResourceExhausted, "ipc message exceeds maximum size");
    QByteArray out;
    out.resize(static_cast<qsizetype>(kFrameHeaderBytes + size));
    putU32(out.data(), makeFrameHeader(static_cast<std::uint32_t>(size), fdCount));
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
    if (failed_)
        return fail(ErrorCode::ProtocolError, "frame decoder already failed");
    buffer_.append(data, static_cast<qsizetype>(size));
    qsizetype offset = 0;
    while (buffer_.size() - offset >= static_cast<qsizetype>(kFrameHeaderBytes)) {
        const std::uint32_t word = getU32(buffer_.constData() + offset);
        const std::uint32_t len = word & kMaxFrameBytes;
        const std::size_t fdCount = word >> kFrameFdCountShift;
        if (fdCount > kMaxFdsPerMessage) {
            failed_ = true;
            buffer_.clear();
            ready_.clear();
            return fail(ErrorCode::ProtocolError, "ipc frame declares too many file descriptors");
        }
        if (len > max_) {
            failed_ = true;
            buffer_.clear();
            ready_.clear();
            return fail(ErrorCode::ResourceExhausted, "ipc frame exceeds maximum size");
        }
        const qsizetype total = static_cast<qsizetype>(kFrameHeaderBytes) + static_cast<qsizetype>(len);
        if (buffer_.size() - offset < total)
            break;
        ready_.push_back(Ready{
            buffer_.mid(offset + static_cast<qsizetype>(kFrameHeaderBytes), static_cast<qsizetype>(len)), fdCount});
        offset += total;
    }
    if (offset > 0)
        buffer_.remove(0, offset);
    return {};
}

QByteArray FrameDecoder::takeFrame() {
    QByteArray f = std::move(ready_.front().payload);
    ready_.pop_front();
    return f;
}

std::size_t FrameDecoder::partialFdAllowance() const {
    if (buffer_.isEmpty())
        return 0;
    if (buffer_.size() < static_cast<qsizetype>(kFrameHeaderBytes))
        return kMaxFdsPerMessage;
    return getU32(buffer_.constData()) >> kFrameFdCountShift;
}

}  // namespace remotewm::ipc
