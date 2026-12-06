// Transport-agnostic transfer messages (ADR 0012). The same binary encoding is carried as the payload of a
// seamless-agent binary message (protocol v4, BinaryType::Transfer, see remotewm/seamless/protocol.h) and can be
// carried as an opaque `bytes` field over core IPC.
//
// MODEL: RECEIVER-DRIVEN (pull). The sender announces a manifest (Offer); the receiver asks for byte ranges
// (ReadRequest, with a priority) and the sender answers each with exactly the requested bytes (Data) or a
// ReadFailed. A receiver hydrates everything in the background and lets on-demand reads (a lazy file system
// read, an RDP FileContentsRequest) jump the queue. When a file is completely received the receiver asks for its
// SHA-256 (DigestRequest -> Digest) and compares it with what it wrote. Complete (receiver -> sender) says that
// every file is staged and verified: the sender may close its descriptors. Cancel ends a transfer from either
// side. Pull asks the sender side (e.g. the agent after a drag-out) to (re)send its Offer.
//
// Encoding (all integers little-endian):
//   u8 type, u8 version (=1), 16 bytes transfer id, then per type:
//     1 Offer        u8 flags (bit0 speculative), u32 count, count x { u32 id, u8 kind, u64 size, i64 mtimeNs,
//                    u16 pathLen, path bytes }
//     2 Accept       -
//     3 ReadRequest  u32 req, u32 entry, u64 offset, u32 length, u8 priority (0 background, 1 demand)
//     4 Data         u32 req, u32 entry, u64 offset, u8 flags (bit0 zstd), u32 length, bytes
//     5 ReadFailed   u32 req, u8 len, reason
//     6 DigestRequest u32 entry
//     7 Digest       u32 entry, 32 bytes SHA-256
//     8 Complete     -
//     9 Cancel       u8 len, reason
//    10 Pull         -
// Decoding is strict: unknown types or versions, trailing bytes, counts or sizes beyond Limits are errors
// (ProtocolError / ResourceExhausted), checked before any allocation.
// Data flag bit0 (zstd) is reserved: this build never sets it and rejects it on receipt (the dev image has no
// zstd headers); see README "compression hook".
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/transfer/manifest.h"

namespace remotewm::transfer {

enum class Priority : std::uint8_t { Background = 0, Demand = 1 };

struct Offer {
    TransferId id;
    Manifest manifest;
    bool speculative = false;  // sent ahead of a possible drop (hover); the receiver prefetches only a budget
    bool operator==(const Offer&) const = default;
};
struct Accept {
    TransferId id;
    bool operator==(const Accept&) const = default;
};
struct ReadRequest {
    TransferId id;
    std::uint32_t req = 0;  // receiver-chosen, unique among its outstanding requests
    std::uint32_t entry = 0;
    std::uint64_t offset = 0;
    std::uint32_t length = 0;  // 1..Limits::maxReadBytes
    Priority priority = Priority::Background;
    bool operator==(const ReadRequest&) const = default;
};
inline constexpr std::uint8_t kDataZstd = 1u << 0;
struct Data {
    TransferId id;
    std::uint32_t req = 0;
    std::uint32_t entry = 0;
    std::uint64_t offset = 0;
    std::uint8_t flags = 0;
    std::vector<std::uint8_t> bytes;
    bool operator==(const Data&) const = default;
};
struct ReadFailed {
    TransferId id;
    std::uint32_t req = 0;
    std::string reason;
    bool operator==(const ReadFailed&) const = default;
};
struct DigestRequest {
    TransferId id;
    std::uint32_t entry = 0;
    bool operator==(const DigestRequest&) const = default;
};
struct DigestReply {
    TransferId id;
    std::uint32_t entry = 0;
    Digest256 sha256{};
    bool operator==(const DigestReply&) const = default;
};
struct Complete {
    TransferId id;
    bool operator==(const Complete&) const = default;
};
struct Cancel {
    TransferId id;
    std::string reason;
    bool operator==(const Cancel&) const = default;
};
struct Pull {
    TransferId id;
    bool operator==(const Pull&) const = default;
};

using Message =
    std::variant<Offer, Accept, ReadRequest, Data, ReadFailed, DigestRequest, DigestReply, Complete, Cancel, Pull>;
const TransferId& transferIdOf(const Message&) noexcept;
const char* typeName(const Message&) noexcept;

// Upper bound of an encoded message under `limits` (what a transport should accept as one payload).
std::size_t maxMessageBytes(const Limits& limits = {}) noexcept;
std::vector<std::uint8_t> encode(const Message& message);
Result<Message> decode(std::span<const std::uint8_t> payload, const Limits& limits = {});

// Reason tokens used by this library (others may be added; receivers treat unknown tokens as errors).
namespace reason {
inline constexpr const char* kUser = "cancelled";              // user / controller cancelled
inline constexpr const char* kSizeExceeded = "size_exceeded";  // more bytes than declared
inline constexpr const char* kSourceChanged = "source_changed";
inline constexpr const char* kHashMismatch = "hash_mismatch";
inline constexpr const char* kBadRange = "bad_range";
inline constexpr const char* kProtocol = "protocol_error";
inline constexpr const char* kIo = "io_error";
inline constexpr const char* kLimit = "limit_exceeded";
inline constexpr const char* kBusy = "busy";
inline constexpr const char* kUnknownTransfer = "unknown_transfer";
inline constexpr const char* kDisconnected = "disconnected";
inline constexpr const char* kExpired = "expired";
}  // namespace reason

}  // namespace remotewm::transfer
