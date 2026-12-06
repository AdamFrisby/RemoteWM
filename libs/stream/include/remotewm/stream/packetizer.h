// Frame <-> FEC-protected video fragments (wire.h "Video").
#pragma once
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "remotewm/stream/wire.h"

namespace remotewm::stream {

std::uint64_t nowNs() noexcept;  // CLOCK_MONOTONIC

// Writes the send timestamp into a Video message just before it is handed to the kernel / QUIC stack.
void stampSendTime(std::span<std::uint8_t> msg, std::uint64_t ns) noexcept;

// ---- sender ----------------------------------------------------------------------------------------------------
struct OutgoingFrame {
    std::uint32_t id = 0;
    Codec codec = Codec::None;
    std::uint8_t flags = 0;
    std::vector<std::uint8_t> bytes;  // envelope + codec payload
    std::uint64_t queuedNs = 0;
    std::vector<std::uint8_t> nextParity;  // per block: next unused parity index j
    std::vector<std::uint8_t> sentParity;  // per block: proactive parity count (blockM)
};

// Parity shards to add to a block of k data shards for a smoothed loss rate `lossPpm` (0 on a clean LAN):
// enough to cover twice the expected losses, at least one as soon as any loss has been seen, capped at k.
std::size_t parityFor(std::size_t k, std::uint32_t lossPpm) noexcept;

class Packetizer {
public:
    // Appends one message per data shard and `parityFor(k, lossPpm)` parity shards per block, in send order
    // (blocks in order, parity right after their block so a loss burst is repaired as early as possible).
    static void packetize(OutgoingFrame& f, std::uint32_t lossPpm, std::vector<std::vector<std::uint8_t>>& out);
    // `need` further parity shards for one block (fresh indices: any k shards recover a block).
    static void repair(OutgoingFrame& f, std::uint16_t block, std::size_t need,
                       std::vector<std::vector<std::uint8_t>>& out);

private:
    static void appendShard(const OutgoingFrame& f, std::uint32_t block, std::uint32_t index, std::uint8_t blockM,
                            bool retransmit, std::vector<std::vector<std::uint8_t>>& out);
};

// ---- receiver --------------------------------------------------------------------------------------------------
struct CompleteFrame {
    std::uint32_t id = 0;
    Codec codec = Codec::None;
    std::uint8_t flags = 0;
    std::vector<std::uint8_t> bytes;
    std::uint64_t firstSendNs = 0, lastSendNs = 0;  // sender clock (only comparable when clocks are shared)
    std::uint64_t firstRecvNs = 0, completeNs = 0;
    std::uint32_t fragments = 0, recoveredShards = 0, nackRounds = 0;
};

struct ReassemblerStats {
    std::uint64_t fragments = 0, duplicates = 0, rejected = 0, recoveredShards = 0;
    std::uint64_t framesComplete = 0, framesAbandoned = 0, nacksSent = 0;
    std::uint32_t lossPpm = 0;  // smoothed fragment loss of the original transmission
};

class Reassembler {
public:
    // Frames <= `floor` are ignored (already delivered or given up). Returns the frame this fragment completed.
    std::optional<CompleteFrame> add(const VideoFragment& f, std::uint64_t now);
    // Blocks of incomplete frames that have been quiet for `quietNs` (and not NACKed within `repeatNs`).
    void collectNacks(std::uint64_t now, std::uint64_t quietNs, std::uint64_t repeatNs, std::vector<Nack>& out);
    // Gives up on every incomplete frame <= id (returned) and ignores fragments for them from now on.
    std::vector<std::uint32_t> abandonUpTo(std::uint32_t id);
    // Incomplete frames quiet for `maxAgeNs` (or older than 2 s) are abandoned, with every older one; returned.
    std::vector<std::uint32_t> expire(std::uint64_t now, std::uint64_t maxAgeNs);
    std::optional<std::uint32_t> oldestIncomplete() const;
    std::uint32_t floor() const noexcept { return floor_; }
    const ReassemblerStats& stats() const noexcept { return stats_; }

    static constexpr std::size_t kMaxFramesInFlight = 8;

private:
    struct Block {
        std::uint8_t k = 0, m = 0;
        std::vector<std::vector<std::uint8_t>> data;
        std::vector<std::uint8_t> present;
        std::vector<std::vector<std::uint8_t>> parity;
        std::vector<std::size_t> parityIndex;
        std::vector<bool> seenIndex;  // 255 entries
        std::size_t have = 0;
        bool done = false, seen = false;
    };
    struct Frame {
        std::uint32_t frameBytes = 0;
        Codec codec = Codec::None;
        std::uint8_t flags = 0;
        std::vector<Block> blocks;
        std::size_t blocksDone = 0;
        bool complete = false;
        std::uint64_t firstRecvNs = 0, lastRecvNs = 0, lastNackNs = 0, firstSendNs = ~0ull, lastSendNs = 0;
        std::uint32_t fragments = 0, originals = 0, recovered = 0, nackRounds = 0;
    };
    void account(const Frame& f);  // loss sample when a frame leaves the window
    void evict(std::uint64_t now);

    std::map<std::uint32_t, Frame> frames_;
    std::uint32_t floor_ = 0;
    ReassemblerStats stats_;
    double loss_ = 0;
};

}  // namespace remotewm::stream
