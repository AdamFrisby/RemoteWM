#include "remotewm/stream/packetizer.h"

#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>

#include "remotewm/stream/fec.h"

namespace remotewm::stream {

std::uint64_t nowNs() noexcept {
#ifdef _WIN32
    static const std::int64_t freq = [] {
        LARGE_INTEGER f;
        ::QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c;
    ::QueryPerformanceCounter(&c);
    return static_cast<std::uint64_t>(c.QuadPart / freq) * 1'000'000'000ull +
           static_cast<std::uint64_t>(c.QuadPart % freq) * 1'000'000'000ull / static_cast<std::uint64_t>(freq);
#else
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec);
#endif
}

void stampSendTime(std::span<std::uint8_t> msg, std::uint64_t ns) noexcept {
    if (msg.size() >= kVideoHeaderBytes && msg[0] == static_cast<std::uint8_t>(MsgType::Video))
        std::memcpy(msg.data() + 16, &ns, 8);
}

std::size_t parityFor(std::size_t k, std::uint32_t lossPpm) noexcept {
    if (lossPpm == 0)
        return 0;
    const double expected = static_cast<double>(k + 1) * lossPpm / 1e6;
    const auto m = static_cast<std::size_t>(std::ceil(2.0 * expected + 0.5));
    return std::clamp<std::size_t>(m, 1, k);
}

void Packetizer::appendShard(const OutgoingFrame& f, std::uint32_t block, std::uint32_t index, std::uint8_t blockM,
                             bool retransmit, std::vector<std::vector<std::uint8_t>>& out) {
    const auto size = static_cast<std::uint32_t>(f.bytes.size());
    const std::uint32_t k = blockDataShards(size, block);
    VideoFragment h;
    h.codec = f.codec;
    h.flags = static_cast<std::uint8_t>(f.flags | (retransmit ? kVideoFlagRetransmit : 0));
    h.blockK = static_cast<std::uint8_t>(k);
    h.blockM = blockM;
    h.index = static_cast<std::uint8_t>(index);
    h.block = static_cast<std::uint16_t>(block);
    h.frameId = f.id;
    h.frameBytes = size;
    std::vector<std::uint8_t> msg;
    msg.reserve(kVideoHeaderBytes + kShardBytes);
    writeVideoHeader(msg, h);
    if (index < k) {
        const std::size_t off = (std::size_t{block} * kMaxBlockData + index) * kShardBytes;
        const std::size_t n = dataShardBytes(size, block, index);
        msg.insert(msg.end(), f.bytes.begin() + static_cast<std::ptrdiff_t>(off),
                   f.bytes.begin() + static_cast<std::ptrdiff_t>(off + n));
    } else {
        // Parity over zero-padded data shards.
        std::vector<std::vector<std::uint8_t>> padded(k);
        std::vector<std::span<const std::uint8_t>> spans(k);
        for (std::uint32_t i = 0; i < k; ++i) {
            const std::size_t off = (std::size_t{block} * kMaxBlockData + i) * kShardBytes;
            const std::size_t n = dataShardBytes(size, block, i);
            if (n == kShardBytes) {
                spans[i] = std::span<const std::uint8_t>(f.bytes.data() + off, n);
            } else {
                padded[i].assign(kShardBytes, 0);
                std::memcpy(padded[i].data(), f.bytes.data() + off, n);
                spans[i] = padded[i];
            }
        }
        const std::size_t at = msg.size();
        msg.resize(at + kShardBytes);
        fec::encodeParity(spans, index - k, std::span<std::uint8_t>(msg.data() + at, kShardBytes));
    }
    out.push_back(std::move(msg));
}

void Packetizer::packetize(OutgoingFrame& f, std::uint32_t lossPpm, std::vector<std::vector<std::uint8_t>>& out) {
    const auto size = static_cast<std::uint32_t>(f.bytes.size());
    const std::uint32_t blocks = blockCount(size);
    f.nextParity.assign(blocks, 0);
    f.sentParity.assign(blocks, 0);
    for (std::uint32_t b = 0; b < blocks; ++b) {
        const std::uint32_t k = blockDataShards(size, b);
        const auto m = static_cast<std::uint8_t>(std::min<std::size_t>(parityFor(k, lossPpm), fec::kMaxParity));
        f.sentParity[b] = m;
        for (std::uint32_t i = 0; i < k; ++i)
            appendShard(f, b, i, m, false, out);
        for (std::uint32_t j = 0; j < m; ++j)
            appendShard(f, b, k + j, m, false, out);
        f.nextParity[b] = m;
    }
}

void Packetizer::repair(OutgoingFrame& f, std::uint16_t block, std::size_t need,
                        std::vector<std::vector<std::uint8_t>>& out) {
    const auto size = static_cast<std::uint32_t>(f.bytes.size());
    if (block >= f.nextParity.size())
        return;
    const std::uint32_t k = blockDataShards(size, block);
    for (std::size_t n = 0; n < need; ++n) {
        const std::uint32_t j = f.nextParity[block];
        if (j >= fec::kMaxParity || k + j > kMaxShardIndex)
            return;
        appendShard(f, block, k + j, f.sentParity[block], true, out);
        ++f.nextParity[block];
    }
}

// ---- receiver ---------------------------------------------------------------------------------------------------
std::optional<CompleteFrame> Reassembler::add(const VideoFragment& v, std::uint64_t now) {
    ++stats_.fragments;
    if (v.frameId <= floor_) {
        ++stats_.duplicates;
        return std::nullopt;
    }
    auto it = frames_.find(v.frameId);
    if (it == frames_.end()) {
        // Bound memory: a new frame displaces the oldest one (abandoned if still incomplete).
        while (frames_.size() >= kMaxFramesInFlight * 4) {
            auto old = frames_.begin();
            if (!old->second.complete)
                ++stats_.framesAbandoned;
            account(old->second);
            frames_.erase(old);
        }
        std::size_t incomplete = 0;
        for (auto& [id, fr] : frames_)
            incomplete += fr.complete ? 0 : 1;
        if (incomplete >= kMaxFramesInFlight) {
            for (auto i2 = frames_.begin(); i2 != frames_.end(); ++i2)
                if (!i2->second.complete) {
                    ++stats_.framesAbandoned;
                    account(i2->second);
                    floor_ = std::max(floor_, i2->first);
                    frames_.erase(i2);
                    break;
                }
        }
        Frame fr;
        fr.frameBytes = v.frameBytes;
        fr.codec = v.codec;
        fr.flags = v.flags & kVideoFlagKeyframe;
        fr.blocks.resize(blockCount(v.frameBytes));
        fr.firstRecvNs = now;
        it = frames_.emplace(v.frameId, std::move(fr)).first;
    }
    Frame& fr = it->second;
    if (fr.frameBytes != v.frameBytes || fr.codec != v.codec ||
        (fr.flags & kVideoFlagKeyframe) != (v.flags & kVideoFlagKeyframe)) {
        ++stats_.rejected;  // inconsistent with earlier fragments of the same frame (authenticated peer bug)
        return std::nullopt;
    }
    ++fr.fragments;
    if (!(v.flags & kVideoFlagRetransmit))
        ++fr.originals;
    fr.lastRecvNs = now;
    fr.firstSendNs = std::min(fr.firstSendNs, v.sendNs);
    fr.lastSendNs = std::max(fr.lastSendNs, v.sendNs);
    if (fr.complete) {
        ++stats_.duplicates;
        return std::nullopt;
    }
    Block& b = fr.blocks[v.block];
    if (!b.seen) {
        b.seen = true;
        b.k = v.blockK;
        b.m = v.blockM;
        b.data.resize(b.k);
        b.present.assign(b.k, 0);
        b.seenIndex.assign(kMaxShardIndex + 1, false);
    }
    if (b.done || b.seenIndex[v.index]) {
        ++stats_.duplicates;
        return std::nullopt;
    }
    b.seenIndex[v.index] = true;
    if (v.index < b.k) {
        b.data[v.index].assign(v.payload.begin(), v.payload.end());
        b.data[v.index].resize(kShardBytes, 0);
        b.present[v.index] = 1;
    } else {
        b.parity.emplace_back(v.payload.begin(), v.payload.end());
        b.parityIndex.push_back(v.index - b.k);
    }
    ++b.have;
    if (b.have < b.k)
        return std::nullopt;
    std::size_t missing = 0;
    for (auto p : b.present)
        missing += p ? 0 : 1;
    if (missing) {
        if (!fec::recover(b.k, b.data, b.present, b.parity, b.parityIndex, kShardBytes)) {
            ++stats_.rejected;
            return std::nullopt;
        }
        fr.recovered += static_cast<std::uint32_t>(missing);
        stats_.recoveredShards += missing;
    }
    b.done = true;
    b.parity.clear();
    b.parityIndex.clear();
    if (++fr.blocksDone < fr.blocks.size())
        return std::nullopt;

    CompleteFrame out;
    out.id = v.frameId;
    out.codec = fr.codec;
    out.flags = fr.flags;
    out.bytes.reserve(fr.frameBytes);
    for (std::uint32_t bi = 0; bi < fr.blocks.size(); ++bi)
        for (std::uint32_t i = 0; i < fr.blocks[bi].k; ++i) {
            const std::uint32_t n = dataShardBytes(fr.frameBytes, bi, i);
            out.bytes.insert(out.bytes.end(), fr.blocks[bi].data[i].begin(), fr.blocks[bi].data[i].begin() + n);
        }
    out.firstSendNs = fr.firstSendNs;
    out.lastSendNs = fr.lastSendNs;
    out.firstRecvNs = fr.firstRecvNs;
    out.completeNs = now;
    out.fragments = fr.fragments;
    out.recoveredShards = fr.recovered;
    out.nackRounds = fr.nackRounds;
    fr.complete = true;
    fr.blocks.clear();
    fr.blocks.shrink_to_fit();
    ++stats_.framesComplete;
    evict(now);
    return out;
}

void Reassembler::account(const Frame& f) {
    // Expected original fragments: sum of k + m over the frame's blocks (blocks never seen are assumed to
    // look like the first seen one; they are rare and only matter for whole-burst losses).
    std::uint64_t expected = 0;
    std::uint32_t mGuess = 0;
    for (const auto& b : f.blocks)
        if (b.seen) {
            mGuess = b.m;
            break;
        }
    if (f.complete) {
        // Blocks were freed; use the frame-size derived shard count plus proactive parity.
        expected = shardCount(f.frameBytes) + std::uint64_t{blockCount(f.frameBytes)} * mGuess;
    } else {
        for (std::uint32_t bi = 0; bi < f.blocks.size(); ++bi) {
            const auto& b = f.blocks[bi];
            expected += blockDataShards(f.frameBytes, bi) + (b.seen ? b.m : mGuess);
        }
    }
    if (expected == 0)
        return;
    const double sample = std::clamp(1.0 - static_cast<double>(f.originals) / static_cast<double>(expected), 0.0, 1.0);
    const double w = std::min(1.0, static_cast<double>(expected) / 400.0);
    loss_ = loss_ * (1.0 - w) + sample * w;
    stats_.lossPpm = static_cast<std::uint32_t>(loss_ * 1e6);
}

void Reassembler::evict(std::uint64_t now) {
    for (auto it = frames_.begin(); it != frames_.end();) {
        if (it->second.complete && now - it->second.firstRecvNs > 300'000'000ull) {
            account(it->second);
            it = frames_.erase(it);
        } else {
            ++it;
        }
    }
}

void Reassembler::collectNacks(std::uint64_t now, std::uint64_t quietNs, std::uint64_t repeatNs,
                               std::vector<Nack>& out) {
    // A block is incomplete when a newer frame exists or the frame has been quiet for quietNs.
    const std::uint32_t newest = frames_.empty() ? 0 : frames_.rbegin()->first;
    for (auto& [id, fr] : frames_) {
        if (fr.complete)
            continue;
        const bool quiet = now - fr.lastRecvNs >= quietNs;
        const bool overtaken = id < newest && now - fr.lastRecvNs >= quietNs / 2;
        if (!(quiet || overtaken))
            continue;
        if (fr.lastNackNs && now - fr.lastNackNs < repeatNs)
            continue;
        bool any = false;
        for (std::uint32_t bi = 0; bi < fr.blocks.size() && out.size() < kMaxNacks; ++bi) {
            const auto& b = fr.blocks[bi];
            if (b.done)
                continue;
            const std::uint32_t k = blockDataShards(fr.frameBytes, bi);
            const std::size_t have = b.seen ? b.have : 0;
            out.push_back(Nack{
                id, static_cast<std::uint16_t>(bi),
                static_cast<std::uint8_t>(std::min<std::size_t>(k - have + (fr.nackRounds ? 1 : 0), kMaxBlockData))});
            any = true;
        }
        if (any) {
            fr.lastNackNs = now;
            ++fr.nackRounds;
            ++stats_.nacksSent;
        }
    }
}

std::vector<std::uint32_t> Reassembler::abandonUpTo(std::uint32_t id) {
    std::vector<std::uint32_t> gone;
    for (auto it = frames_.begin(); it != frames_.end() && it->first <= id;) {
        if (!it->second.complete) {
            gone.push_back(it->first);
            ++stats_.framesAbandoned;
        }
        account(it->second);
        it = frames_.erase(it);
    }
    floor_ = std::max(floor_, id);
    return gone;
}

std::vector<std::uint32_t> Reassembler::expire(std::uint64_t now, std::uint64_t maxAgeNs) {
    std::uint32_t upTo = 0;
    // A frame is given up when it has been QUIET (no fragment, repairs included) for maxAgeNs, not when it is old:
    // a large frame on a slow link legitimately takes longer than the repair budget just to be transmitted.
    for (auto& [id, fr] : frames_)
        if (!fr.complete && (now - fr.lastRecvNs > maxAgeNs || now - fr.firstRecvNs > 2'000'000'000ull))
            upTo = id;
    if (!upTo)
        return {};
    return abandonUpTo(upTo);
}

std::optional<std::uint32_t> Reassembler::oldestIncomplete() const {
    for (auto& [id, fr] : frames_)
        if (!fr.complete)
            return id;
    return std::nullopt;
}

}  // namespace remotewm::stream
