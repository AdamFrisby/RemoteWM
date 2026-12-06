// RemoteWM native stream: application message formats (ADR 0013; wire format of record: libs/stream/README.md).
//
// Every message starts with a one-byte MsgType. The same messages travel over every transport:
//   * bespoke UDP (udp_transport.h): one message per AEAD-sealed datagram;
//   * QUIC (quic_transport.h): Video/Feedback/Status in DATAGRAM frames, Input/Cursor/Config on reliable streams
//     (length-prefixed there).
// All integers little-endian. Parsers are strict: exact lengths, every field range-checked, no allocation driven
// by an unchecked length. Nothing here is trusted until it passed parse*().
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace remotewm::stream {

// ---- limits -------------------------------------------------------------------------------------------------
inline constexpr std::size_t kShardBytes = 1152;            // video shard payload (fits a 1280-byte datagram)
inline constexpr std::size_t kMaxMessageBytes = 1240;       // largest app message we ever emit/accept
inline constexpr std::uint32_t kMaxFrameBytes = 24u << 20;  // one encoded frame (4K lossless worst case)
inline constexpr std::uint32_t kMaxBlockData = 32;          // data shards per FEC block
inline constexpr std::uint32_t kMaxShardIndex = 254;        // data + parity indices per block (GF(256) RS)
inline constexpr std::uint32_t kMaxBlocks =
    (kMaxFrameBytes + kShardBytes * kMaxBlockData - 1) / (kShardBytes * kMaxBlockData);
inline constexpr std::uint32_t kMaxDimension = 8192;
inline constexpr std::size_t kMaxInputEvents = 32;  // per Input message
inline constexpr std::size_t kMaxNacks = 32;        // per Feedback message
inline constexpr std::size_t kMaxLostFrames = 16;   // per Feedback message
inline constexpr std::uint32_t kMaxCursorDim = 128;
inline constexpr std::size_t kCursorChunk = 1152;

enum class MsgType : std::uint8_t {
    Video = 1,        // S->C  VideoFragment
    Feedback = 2,     // C->S  acks, NACKs, loss, refresh requests, RTT echo
    Input = 3,        // C->S  redundant input events
    Status = 4,       // S->C  input ack, cursor position, RTT echo, stream state
    CursorShape = 5,  // S->C  chunked cursor image (resent until acknowledged by serial)
    Config = 6,       // C->S  requested codec / rate (applied when echoed in Status)
};

enum class Codec : std::uint8_t {
    None = 0,
    TilesLz4 = 1,   // lossless 64x64 tiles, LZ4      (tile_codec.h)
    TilesZstd = 2,  // lossless 64x64 tiles, zstd -1
    H264 = 3,       // FFmpeg/VAAPI or OpenH264       (ffmpeg_codec.h)
    Hevc = 4,
    Av1 = 5,
};
const char* codecName(Codec c) noexcept;
std::optional<Codec> parseCodecName(std::string_view s) noexcept;
inline bool isTileCodec(Codec c) noexcept {
    return c == Codec::TilesLz4 || c == Codec::TilesZstd;
}

// ---- bounds-checked little-endian reader/writer -------------------------------------------------------------
class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> b) noexcept : b_(b) {}
    bool ok() const noexcept { return ok_; }
    std::size_t remaining() const noexcept { return ok_ ? b_.size() - pos_ : 0; }
    std::size_t position() const noexcept { return pos_; }
    template <typename T>
    T get() noexcept {
        static_assert(std::is_integral_v<T>);
        T v{};
        if (!ok_ || b_.size() - pos_ < sizeof(T)) {
            ok_ = false;
            return v;
        }
        std::memcpy(&v, b_.data() + pos_, sizeof(T));  // little-endian host (static_assert in wire.cpp)
        pos_ += sizeof(T);
        return v;
    }
    std::span<const std::uint8_t> bytes(std::size_t n) noexcept {
        if (!ok_ || b_.size() - pos_ < n) {
            ok_ = false;
            return {};
        }
        auto s = b_.subspan(pos_, n);
        pos_ += n;
        return s;
    }
    std::span<const std::uint8_t> rest() noexcept { return bytes(remaining()); }

private:
    std::span<const std::uint8_t> b_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

class Writer {
public:
    explicit Writer(std::vector<std::uint8_t>& out) : out_(out) {}
    template <typename T>
    void put(T v) {
        static_assert(std::is_integral_v<T>);
        const auto at = out_.size();
        out_.resize(at + sizeof(T));
        std::memcpy(out_.data() + at, &v, sizeof(T));
    }
    void bytes(std::span<const std::uint8_t> b) { out_.insert(out_.end(), b.begin(), b.end()); }

private:
    std::vector<std::uint8_t>& out_;
};

// ---- Video ----------------------------------------------------------------------------------------------------
// One shard of one FEC block of one encoded frame. A frame of N bytes is cut into ceil(N / kShardBytes) data shards;
// data shard i belongs to block i / kMaxBlockData. Block b has k = min(32, remaining) data shards; indices >= k are
// Reed-Solomon parity (fec.h). Only the frame's final data shard may be short; parity shards are kShardBytes.
inline constexpr std::uint8_t kVideoFlagKeyframe = 1u << 0;    // decodable without earlier frames
inline constexpr std::uint8_t kVideoFlagRetransmit = 1u << 1;  // sent in answer to a NACK

struct VideoFragment {
    Codec codec = Codec::None;
    std::uint8_t flags = 0;
    std::uint8_t blockK = 0;  // data shards in this block (validated against frameBytes)
    std::uint8_t blockM = 0;  // parity shards sent proactively for this block (loss accounting)
    std::uint8_t index = 0;   // < blockK: data, else parity
    std::uint16_t block = 0;
    std::uint32_t frameId = 0;
    std::uint32_t frameBytes = 0;
    std::uint64_t sendNs = 0;  // sender CLOCK_MONOTONIC when the datagram was handed to the kernel
    std::span<const std::uint8_t> payload;
};
inline constexpr std::size_t kVideoHeaderBytes = 24;

std::uint32_t shardCount(std::uint32_t frameBytes) noexcept;
std::uint32_t blockCount(std::uint32_t frameBytes) noexcept;
std::uint32_t blockDataShards(std::uint32_t frameBytes, std::uint32_t block) noexcept;
// Payload length of data shard `index` in `block` (short only for the frame's last data shard).
std::uint32_t dataShardBytes(std::uint32_t frameBytes, std::uint32_t block, std::uint32_t index) noexcept;

void writeVideoHeader(std::vector<std::uint8_t>& out, const VideoFragment& f);  // payload appended by caller
std::optional<VideoFragment> parseVideo(std::span<const std::uint8_t> msg) noexcept;

// Prefix of every reassembled frame (FEC-protected with the payload).
inline constexpr std::uint32_t kEnvelopeMagic = 0x564D5752;  // "RWMV"
struct FrameEnvelope {
    Codec codec = Codec::None;
    std::uint8_t flags = 0;  // kVideoFlagKeyframe
    std::uint32_t width = 0, height = 0;
    std::uint64_t damageNs = 0;   // first XDamage notification folded into this frame
    std::uint64_t captureNs = 0;  // pixels read back (XShmGetImage done)
    std::uint64_t encodeDoneNs = 0;
    std::uint64_t inputSeq = 0;       // newest input event injected before capture
    std::uint64_t inputInjectNs = 0;  // when it was injected
};
inline constexpr std::size_t kEnvelopeBytes = 56;
void writeEnvelope(std::vector<std::uint8_t>& out, const FrameEnvelope& e);
std::optional<FrameEnvelope> parseEnvelope(std::span<const std::uint8_t> frame) noexcept;

// ---- Feedback (C->S) -------------------------------------------------------------------------------------------
struct Nack {
    std::uint32_t frameId = 0;
    std::uint16_t block = 0;
    std::uint8_t need = 0;  // additional shards the receiver needs to complete the block
};
inline constexpr std::uint8_t kFeedbackWantKeyframe = 1u << 0;
struct Feedback {
    std::uint8_t flags = 0;
    std::uint32_t lastCompleteFrame = 0;
    std::uint32_t keyRequestSerial = 0;  // bumped for every new keyframe/full-refresh request
    std::uint32_t cursorSerialAck = 0;
    std::uint32_t lossPpm = 0;  // receiver's smoothed fragment loss
    std::uint64_t clientNs = 0;
    std::uint64_t echoServerNs = 0;  // newest Status.serverNs seen
    std::uint64_t echoHoldNs = 0;    // time between receiving that Status and sending this
    std::vector<Nack> nacks;
    std::vector<std::uint32_t> lostFrames;  // tile codecs: frames given up on (sender re-sends their tiles)
};
void serialize(std::vector<std::uint8_t>& out, const Feedback& f);
std::optional<Feedback> parseFeedback(std::span<const std::uint8_t> msg) noexcept;

// ---- Input (C->S) ----------------------------------------------------------------------------------------------
enum class InputKind : std::uint8_t { Key = 1, PointerAbs = 2, Wheel = 3, ReleaseAll = 4 };
struct InputEvent {
    std::uint64_t seq = 0;  // strictly increasing per session, starts at 1
    std::uint64_t tNs = 0;  // client CLOCK_MONOTONIC when the event entered the worker
    InputKind kind = InputKind::Key;
    bool pressed = false;
    std::int32_t a = 0;   // Key: keysym          Pointer: x   Wheel: dx (120/notch)
    std::int32_t b = 0;   // Key: XKB keycode     Pointer: y   Wheel: dy
    std::uint32_t c = 0;  // Pointer: button mask (remotewm::v1::PointerButtonMask)
                          // Key: PC/AT set-1 scancode of the physical key (bits 0-7 make code, bit 8 E0-extended,
                          //      bit 9 E1), 0 = unknown. Windows senders inject it (RDP semantics: the host's layout
                          //      decides the character); X11 senders use the keysym / XKB keycode.
};
inline constexpr std::size_t kInputEventBytes = 32;
void serialize(std::vector<std::uint8_t>& out, std::span<const InputEvent> events);
// Events are returned in sequence order; a message whose sequence numbers are not strictly increasing is rejected.
std::optional<std::vector<InputEvent>> parseInput(std::span<const std::uint8_t> msg) noexcept;

// ---- Status (S->C) ---------------------------------------------------------------------------------------------
inline constexpr std::uint8_t kStatusCursorVisible = 1u << 0;
// Console state of the endpoint (ADR 0014), sent by senders that know it (0 = user's desktop or unknown):
inline constexpr std::uint8_t kStatusSecureDesktop = 1u << 1;  // the input desktop is the secure desktop (Winlogon)
inline constexpr std::uint8_t kStatusNoUser = 1u << 2;         // nobody is signed in on the console: logon screen
inline constexpr std::uint8_t kStatusLocked = 1u << 3;         // the console session is locked
inline constexpr std::uint8_t kStatusWithheld = 1u << 4;       // secure desktop not shown (controller lacks `unlock`)
inline constexpr std::uint8_t kStatusConsoleMask =
    kStatusSecureDesktop | kStatusNoUser | kStatusLocked | kStatusWithheld;
// "user" | "locked" | "logon" | "secure_desktop" | "withheld" (most specific first; "user" for 0).
const char* consoleStateName(std::uint8_t statusFlags) noexcept;
struct StatusMsg {
    std::uint8_t flags = 0;
    std::int32_t cursorX = 0, cursorY = 0;
    std::uint32_t cursorSerial = 0;  // current shape serial (0 = none yet)
    std::uint32_t configSerial = 0;  // newest Config applied
    std::uint32_t width = 0, height = 0;
    std::uint32_t fecPermille = 0;       // proactive parity currently added (per mille of data shards)
    std::uint64_t inputAckSeq = 0;       // every event <= this has been injected
    std::uint64_t inputAckInjectNs = 0;  // when the newest one was injected
    std::uint64_t serverNs = 0;
    std::uint64_t echoClientNs = 0;  // newest Feedback.clientNs seen
    std::uint64_t echoHoldNs = 0;
};
void serialize(std::vector<std::uint8_t>& out, const StatusMsg& s);
std::optional<StatusMsg> parseStatus(std::span<const std::uint8_t> msg) noexcept;

// ---- CursorShape (S->C) ----------------------------------------------------------------------------------------
struct CursorChunk {
    std::uint16_t width = 0, height = 0, hotX = 0, hotY = 0;
    std::uint32_t serial = 0;
    std::uint32_t offset = 0;  // into width*height*4 bytes of premultiplied BGRA
    std::span<const std::uint8_t> data;
};
void serialize(std::vector<std::uint8_t>& out, const CursorChunk& c);
std::optional<CursorChunk> parseCursorChunk(std::span<const std::uint8_t> msg) noexcept;

// ---- Config (C->S) ---------------------------------------------------------------------------------------------
struct Config {
    Codec codec = Codec::None;      // None = sender's choice
    std::uint16_t maxFps = 0;       // 0 = sender default
    std::uint32_t bitrateKbps = 0;  // 0 = sender default (video codecs)
    std::uint32_t serial = 0;
};
void serialize(std::vector<std::uint8_t>& out, const Config& c);
std::optional<Config> parseConfig(std::span<const std::uint8_t> msg) noexcept;

std::optional<MsgType> peekType(std::span<const std::uint8_t> msg) noexcept;

}  // namespace remotewm::stream
