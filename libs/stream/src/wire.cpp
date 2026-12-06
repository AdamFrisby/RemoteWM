#include "remotewm/stream/wire.h"

#include <algorithm>
#include <bit>
#include <cstdlib>

namespace remotewm::stream {
static_assert(std::endian::native == std::endian::little, "wire.h reads/writes integers in host order");

const char* codecName(Codec c) noexcept {
    switch (c) {
        case Codec::TilesLz4:
            return "tiles-lz4";
        case Codec::TilesZstd:
            return "tiles-zstd";
        case Codec::H264:
            return "h264";
        case Codec::Hevc:
            return "hevc";
        case Codec::Av1:
            return "av1";
        case Codec::None:
            break;
    }
    return "none";
}

std::optional<Codec> parseCodecName(std::string_view s) noexcept {
    for (Codec c : {Codec::TilesLz4, Codec::TilesZstd, Codec::H264, Codec::Hevc, Codec::Av1})
        if (s == codecName(c))
            return c;
    return std::nullopt;
}

static bool validCodec(std::uint8_t c) noexcept {
    return c >= 1 && c <= 5;
}

std::optional<MsgType> peekType(std::span<const std::uint8_t> msg) noexcept {
    if (msg.empty() || msg.size() > kMaxMessageBytes)
        return std::nullopt;
    if (msg[0] < 1 || msg[0] > 6)
        return std::nullopt;
    return static_cast<MsgType>(msg[0]);
}

// ---- Video ------------------------------------------------------------------------------------------------------
std::uint32_t shardCount(std::uint32_t frameBytes) noexcept {
    return static_cast<std::uint32_t>((std::uint64_t{frameBytes} + kShardBytes - 1) / kShardBytes);
}
std::uint32_t blockCount(std::uint32_t frameBytes) noexcept {
    return (shardCount(frameBytes) + kMaxBlockData - 1) / kMaxBlockData;
}
std::uint32_t blockDataShards(std::uint32_t frameBytes, std::uint32_t block) noexcept {
    const std::uint32_t n = shardCount(frameBytes);
    const std::uint64_t first = std::uint64_t{block} * kMaxBlockData;
    if (first >= n)
        return 0;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(kMaxBlockData, n - first));
}
std::uint32_t dataShardBytes(std::uint32_t frameBytes, std::uint32_t block, std::uint32_t index) noexcept {
    const std::uint64_t off = (std::uint64_t{block} * kMaxBlockData + index) * kShardBytes;
    if (off >= frameBytes)
        return 0;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(kShardBytes, frameBytes - off));
}

void writeVideoHeader(std::vector<std::uint8_t>& out, const VideoFragment& f) {
    Writer w(out);
    w.put<std::uint8_t>(static_cast<std::uint8_t>(MsgType::Video));
    w.put<std::uint8_t>(static_cast<std::uint8_t>(f.codec));
    w.put<std::uint8_t>(f.flags);
    w.put<std::uint8_t>(f.blockK);
    w.put<std::uint8_t>(f.blockM);
    w.put<std::uint8_t>(f.index);
    w.put<std::uint16_t>(f.block);
    w.put<std::uint32_t>(f.frameId);
    w.put<std::uint32_t>(f.frameBytes);
    w.put<std::uint64_t>(f.sendNs);
}

std::optional<VideoFragment> parseVideo(std::span<const std::uint8_t> msg) noexcept {
    if (msg.size() > kMaxMessageBytes)
        return std::nullopt;
    Reader r(msg);
    VideoFragment f;
    if (r.get<std::uint8_t>() != static_cast<std::uint8_t>(MsgType::Video))
        return std::nullopt;
    const auto codec = r.get<std::uint8_t>();
    f.flags = r.get<std::uint8_t>();
    f.blockK = r.get<std::uint8_t>();
    f.blockM = r.get<std::uint8_t>();
    f.index = r.get<std::uint8_t>();
    f.block = r.get<std::uint16_t>();
    f.frameId = r.get<std::uint32_t>();
    f.frameBytes = r.get<std::uint32_t>();
    f.sendNs = r.get<std::uint64_t>();
    if (!r.ok() || !validCodec(codec))
        return std::nullopt;
    f.codec = static_cast<Codec>(codec);
    if ((f.flags & ~(kVideoFlagKeyframe | kVideoFlagRetransmit)) != 0)
        return std::nullopt;
    if (f.frameBytes == 0 || f.frameBytes > kMaxFrameBytes)
        return std::nullopt;
    if (f.block >= blockCount(f.frameBytes))
        return std::nullopt;
    if (f.blockK != blockDataShards(f.frameBytes, f.block))
        return std::nullopt;
    if (f.index > kMaxShardIndex || f.blockM > kMaxShardIndex - f.blockK + 1)
        return std::nullopt;
    const std::size_t expect = f.index < f.blockK ? dataShardBytes(f.frameBytes, f.block, f.index) : kShardBytes;
    if (r.remaining() != expect)
        return std::nullopt;
    f.payload = r.rest();
    return f;
}

void writeEnvelope(std::vector<std::uint8_t>& out, const FrameEnvelope& e) {
    Writer w(out);
    w.put<std::uint32_t>(kEnvelopeMagic);
    w.put<std::uint8_t>(1);  // version
    w.put<std::uint8_t>(static_cast<std::uint8_t>(e.codec));
    w.put<std::uint8_t>(e.flags);
    w.put<std::uint8_t>(0);
    w.put<std::uint32_t>(e.width);
    w.put<std::uint32_t>(e.height);
    w.put<std::uint64_t>(e.damageNs);
    w.put<std::uint64_t>(e.captureNs);
    w.put<std::uint64_t>(e.encodeDoneNs);
    w.put<std::uint64_t>(e.inputSeq);
    w.put<std::uint64_t>(e.inputInjectNs);
}

std::optional<FrameEnvelope> parseEnvelope(std::span<const std::uint8_t> frame) noexcept {
    Reader r(frame);
    FrameEnvelope e;
    if (r.get<std::uint32_t>() != kEnvelopeMagic || r.get<std::uint8_t>() != 1)
        return std::nullopt;
    const auto codec = r.get<std::uint8_t>();
    e.flags = r.get<std::uint8_t>();
    (void)r.get<std::uint8_t>();
    e.width = r.get<std::uint32_t>();
    e.height = r.get<std::uint32_t>();
    e.damageNs = r.get<std::uint64_t>();
    e.captureNs = r.get<std::uint64_t>();
    e.encodeDoneNs = r.get<std::uint64_t>();
    e.inputSeq = r.get<std::uint64_t>();
    e.inputInjectNs = r.get<std::uint64_t>();
    if (!r.ok() || !validCodec(codec))
        return std::nullopt;
    if (e.width == 0 || e.height == 0 || e.width > kMaxDimension || e.height > kMaxDimension)
        return std::nullopt;
    if ((e.flags & ~kVideoFlagKeyframe) != 0)
        return std::nullopt;
    e.codec = static_cast<Codec>(codec);
    return e;
}

// ---- Feedback ---------------------------------------------------------------------------------------------------
void serialize(std::vector<std::uint8_t>& out, const Feedback& f) {
    Writer w(out);
    const std::size_t nn = std::min(f.nacks.size(), kMaxNacks), nl = std::min(f.lostFrames.size(), kMaxLostFrames);
    w.put<std::uint8_t>(static_cast<std::uint8_t>(MsgType::Feedback));
    w.put<std::uint8_t>(f.flags);
    w.put<std::uint8_t>(static_cast<std::uint8_t>(nn));
    w.put<std::uint8_t>(static_cast<std::uint8_t>(nl));
    w.put<std::uint32_t>(f.lastCompleteFrame);
    w.put<std::uint32_t>(f.keyRequestSerial);
    w.put<std::uint32_t>(f.cursorSerialAck);
    w.put<std::uint32_t>(f.lossPpm);
    w.put<std::uint64_t>(f.clientNs);
    w.put<std::uint64_t>(f.echoServerNs);
    w.put<std::uint64_t>(f.echoHoldNs);
    for (std::size_t i = 0; i < nn; ++i) {
        w.put<std::uint32_t>(f.nacks[i].frameId);
        w.put<std::uint16_t>(f.nacks[i].block);
        w.put<std::uint8_t>(f.nacks[i].need);
        w.put<std::uint8_t>(0);
    }
    for (std::size_t i = 0; i < nl; ++i)
        w.put<std::uint32_t>(f.lostFrames[i]);
}

std::optional<Feedback> parseFeedback(std::span<const std::uint8_t> msg) noexcept {
    if (msg.size() > kMaxMessageBytes)
        return std::nullopt;
    Reader r(msg);
    Feedback f;
    if (r.get<std::uint8_t>() != static_cast<std::uint8_t>(MsgType::Feedback))
        return std::nullopt;
    f.flags = r.get<std::uint8_t>();
    const std::size_t nn = r.get<std::uint8_t>(), nl = r.get<std::uint8_t>();
    f.lastCompleteFrame = r.get<std::uint32_t>();
    f.keyRequestSerial = r.get<std::uint32_t>();
    f.cursorSerialAck = r.get<std::uint32_t>();
    f.lossPpm = r.get<std::uint32_t>();
    f.clientNs = r.get<std::uint64_t>();
    f.echoServerNs = r.get<std::uint64_t>();
    f.echoHoldNs = r.get<std::uint64_t>();
    if (!r.ok() || nn > kMaxNacks || nl > kMaxLostFrames || (f.flags & ~kFeedbackWantKeyframe) != 0)
        return std::nullopt;
    if (f.lossPpm > 1'000'000 || r.remaining() != nn * 8 + nl * 4)
        return std::nullopt;
    f.nacks.reserve(nn);
    for (std::size_t i = 0; i < nn; ++i) {
        Nack n;
        n.frameId = r.get<std::uint32_t>();
        n.block = r.get<std::uint16_t>();
        n.need = r.get<std::uint8_t>();
        if (r.get<std::uint8_t>() != 0 || n.need == 0 || n.need > kMaxBlockData || n.block >= kMaxBlocks)
            return std::nullopt;
        f.nacks.push_back(n);
    }
    f.lostFrames.reserve(nl);
    for (std::size_t i = 0; i < nl; ++i)
        f.lostFrames.push_back(r.get<std::uint32_t>());
    if (!r.ok())
        return std::nullopt;
    return f;
}

// ---- Input ------------------------------------------------------------------------------------------------------
void serialize(std::vector<std::uint8_t>& out, std::span<const InputEvent> events) {
    Writer w(out);
    const std::size_t n = std::min(events.size(), kMaxInputEvents);
    w.put<std::uint8_t>(static_cast<std::uint8_t>(MsgType::Input));
    w.put<std::uint8_t>(static_cast<std::uint8_t>(n));
    for (std::size_t i = 0; i < n; ++i) {
        const auto& e = events[i];
        w.put<std::uint64_t>(e.seq);
        w.put<std::uint64_t>(e.tNs);
        w.put<std::uint8_t>(static_cast<std::uint8_t>(e.kind));
        w.put<std::uint8_t>(e.pressed ? 1 : 0);
        w.put<std::uint16_t>(0);
        w.put<std::int32_t>(e.a);
        w.put<std::int32_t>(e.b);
        w.put<std::uint32_t>(e.c);
    }
}

std::optional<std::vector<InputEvent>> parseInput(std::span<const std::uint8_t> msg) noexcept {
    if (msg.size() > kMaxMessageBytes)
        return std::nullopt;
    Reader r(msg);
    if (r.get<std::uint8_t>() != static_cast<std::uint8_t>(MsgType::Input))
        return std::nullopt;
    const std::size_t n = r.get<std::uint8_t>();
    if (!r.ok() || n == 0 || n > kMaxInputEvents || r.remaining() != n * kInputEventBytes)
        return std::nullopt;
    std::vector<InputEvent> v;
    v.reserve(n);
    std::uint64_t prev = 0;
    for (std::size_t i = 0; i < n; ++i) {
        InputEvent e;
        e.seq = r.get<std::uint64_t>();
        e.tNs = r.get<std::uint64_t>();
        const auto kind = r.get<std::uint8_t>();
        const auto pressed = r.get<std::uint8_t>();
        const auto pad = r.get<std::uint16_t>();
        e.a = r.get<std::int32_t>();
        e.b = r.get<std::int32_t>();
        e.c = r.get<std::uint32_t>();
        if (kind < 1 || kind > 4 || pressed > 1 || pad != 0 || e.seq == 0 || e.seq <= prev)
            return std::nullopt;
        e.kind = static_cast<InputKind>(kind);
        e.pressed = pressed == 1;
        prev = e.seq;
        v.push_back(e);
    }
    if (!r.ok())
        return std::nullopt;
    return v;
}

const char* consoleStateName(std::uint8_t f) noexcept {
    if (f & kStatusWithheld)
        return "withheld";
    if (f & kStatusNoUser)
        return "logon";
    if (f & kStatusLocked)
        return "locked";
    if (f & kStatusSecureDesktop)
        return "secure_desktop";
    return "user";
}

// ---- Status -----------------------------------------------------------------------------------------------------
void serialize(std::vector<std::uint8_t>& out, const StatusMsg& s) {
    Writer w(out);
    w.put<std::uint8_t>(static_cast<std::uint8_t>(MsgType::Status));
    w.put<std::uint8_t>(s.flags);
    w.put<std::uint16_t>(0);
    w.put<std::int32_t>(s.cursorX);
    w.put<std::int32_t>(s.cursorY);
    w.put<std::uint32_t>(s.cursorSerial);
    w.put<std::uint32_t>(s.configSerial);
    w.put<std::uint32_t>(s.width);
    w.put<std::uint32_t>(s.height);
    w.put<std::uint32_t>(s.fecPermille);
    w.put<std::uint64_t>(s.inputAckSeq);
    w.put<std::uint64_t>(s.inputAckInjectNs);
    w.put<std::uint64_t>(s.serverNs);
    w.put<std::uint64_t>(s.echoClientNs);
    w.put<std::uint64_t>(s.echoHoldNs);
}

std::optional<StatusMsg> parseStatus(std::span<const std::uint8_t> msg) noexcept {
    Reader r(msg);
    StatusMsg s;
    if (r.get<std::uint8_t>() != static_cast<std::uint8_t>(MsgType::Status))
        return std::nullopt;
    s.flags = r.get<std::uint8_t>();
    const auto pad = r.get<std::uint16_t>();
    s.cursorX = r.get<std::int32_t>();
    s.cursorY = r.get<std::int32_t>();
    s.cursorSerial = r.get<std::uint32_t>();
    s.configSerial = r.get<std::uint32_t>();
    s.width = r.get<std::uint32_t>();
    s.height = r.get<std::uint32_t>();
    s.fecPermille = r.get<std::uint32_t>();
    s.inputAckSeq = r.get<std::uint64_t>();
    s.inputAckInjectNs = r.get<std::uint64_t>();
    s.serverNs = r.get<std::uint64_t>();
    s.echoClientNs = r.get<std::uint64_t>();
    s.echoHoldNs = r.get<std::uint64_t>();
    if (!r.ok() || r.remaining() != 0 || pad != 0 || (s.flags & ~(kStatusCursorVisible | kStatusConsoleMask)) != 0)
        return std::nullopt;
    if (s.width > kMaxDimension || s.height > kMaxDimension || s.fecPermille > 10'000)
        return std::nullopt;
    if (std::abs(static_cast<std::int64_t>(s.cursorX)) > 65536 ||
        std::abs(static_cast<std::int64_t>(s.cursorY)) > 65536)
        return std::nullopt;
    return s;
}

// ---- CursorShape ------------------------------------------------------------------------------------------------
void serialize(std::vector<std::uint8_t>& out, const CursorChunk& c) {
    Writer w(out);
    w.put<std::uint8_t>(static_cast<std::uint8_t>(MsgType::CursorShape));
    w.put<std::uint8_t>(0);
    w.put<std::uint16_t>(c.width);
    w.put<std::uint16_t>(c.height);
    w.put<std::uint16_t>(c.hotX);
    w.put<std::uint16_t>(c.hotY);
    w.put<std::uint16_t>(0);
    w.put<std::uint32_t>(c.serial);
    w.put<std::uint32_t>(c.offset);
    w.bytes(c.data);
}

std::optional<CursorChunk> parseCursorChunk(std::span<const std::uint8_t> msg) noexcept {
    if (msg.size() > kMaxMessageBytes)
        return std::nullopt;
    Reader r(msg);
    CursorChunk c;
    if (r.get<std::uint8_t>() != static_cast<std::uint8_t>(MsgType::CursorShape))
        return std::nullopt;
    const auto p0 = r.get<std::uint8_t>();
    c.width = r.get<std::uint16_t>();
    c.height = r.get<std::uint16_t>();
    c.hotX = r.get<std::uint16_t>();
    c.hotY = r.get<std::uint16_t>();
    const auto p1 = r.get<std::uint16_t>();
    c.serial = r.get<std::uint32_t>();
    c.offset = r.get<std::uint32_t>();
    if (!r.ok() || p0 != 0 || p1 != 0 || c.serial == 0)
        return std::nullopt;
    if (c.width == 0 || c.height == 0 || c.width > kMaxCursorDim || c.height > kMaxCursorDim)
        return std::nullopt;
    if (c.hotX >= c.width || c.hotY >= c.height)
        return std::nullopt;
    const std::uint32_t total = std::uint32_t{c.width} * c.height * 4;
    const std::size_t n = r.remaining();
    if (n == 0 || n > kCursorChunk || c.offset % kCursorChunk != 0 || c.offset >= total)
        return std::nullopt;
    if (n != std::min<std::size_t>(kCursorChunk, total - c.offset))
        return std::nullopt;
    c.data = r.rest();
    return c;
}

// ---- Config -----------------------------------------------------------------------------------------------------
void serialize(std::vector<std::uint8_t>& out, const Config& c) {
    Writer w(out);
    w.put<std::uint8_t>(static_cast<std::uint8_t>(MsgType::Config));
    w.put<std::uint8_t>(static_cast<std::uint8_t>(c.codec));
    w.put<std::uint16_t>(c.maxFps);
    w.put<std::uint32_t>(c.bitrateKbps);
    w.put<std::uint32_t>(c.serial);
}

std::optional<Config> parseConfig(std::span<const std::uint8_t> msg) noexcept {
    Reader r(msg);
    Config c;
    if (r.get<std::uint8_t>() != static_cast<std::uint8_t>(MsgType::Config))
        return std::nullopt;
    const auto codec = r.get<std::uint8_t>();
    c.maxFps = r.get<std::uint16_t>();
    c.bitrateKbps = r.get<std::uint32_t>();
    c.serial = r.get<std::uint32_t>();
    if (!r.ok() || r.remaining() != 0 || (codec != 0 && !validCodec(codec)) || c.maxFps > 1000 ||
        c.bitrateKbps > 2'000'000)
        return std::nullopt;
    c.codec = static_cast<Codec>(codec);
    return c;
}

}  // namespace remotewm::stream
