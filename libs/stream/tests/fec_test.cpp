#include "remotewm/stream/fec.h"

#include <gtest/gtest.h>

#include <random>

#include "remotewm/stream/packetizer.h"

using namespace remotewm::stream;

TEST(StreamFec, RecoversAnyKOfKPlusM) {
    std::mt19937 rng(1);
    for (std::size_t k : {1u, 5u, 32u}) {
        const std::size_t m = 4, len = 64;
        std::vector<std::vector<std::uint8_t>> data(k, std::vector<std::uint8_t>(len));
        for (auto& d : data)
            for (auto& b : d)
                b = static_cast<std::uint8_t>(rng());
        std::vector<std::span<const std::uint8_t>> spans(data.begin(), data.end());
        std::vector<std::vector<std::uint8_t>> parity(m, std::vector<std::uint8_t>(len));
        for (std::size_t j = 0; j < m; ++j)
            fec::encodeParity(spans, j + 7, parity[j]);  // arbitrary parity indices
        const std::size_t lose = std::min(k, m);
        std::vector<std::vector<std::uint8_t>> slots = data;
        std::vector<bool> present(k, true);
        for (std::size_t i = 0; i < lose; ++i) {
            present[i * (k / lose)] = false;
            slots[i * (k / lose)].clear();
        }
        std::vector<std::size_t> idx;
        for (std::size_t j = 0; j < m; ++j)
            idx.push_back(j + 7);
        std::vector<std::uint8_t> pb(present.begin(), present.end());
        ASSERT_TRUE(fec::recover(k, slots, pb, parity, idx, len));
        EXPECT_EQ(slots, data);
    }
}

TEST(StreamFec, ReassemblerRepairsLossesWithParityAndNack) {
    OutgoingFrame f;
    f.id = 1;
    f.codec = Codec::TilesLz4;
    f.bytes.resize(100'000);
    for (std::size_t i = 0; i < f.bytes.size(); ++i)
        f.bytes[i] = static_cast<std::uint8_t>(i * 7);
    std::vector<std::vector<std::uint8_t>> msgs;
    Packetizer::packetize(f, 20'000 /* 2% loss */, msgs);
    Reassembler r;
    std::optional<CompleteFrame> done;
    std::size_t n = 0;
    for (auto& m : msgs) {
        if (++n % 17 == 0)
            continue;  // drop ~6%
        auto v = parseVideo(m);
        ASSERT_TRUE(v);
        if (auto d = r.add(*v, nowNs()))
            done = std::move(d);
    }
    for (int round = 0; !done && round < 4; ++round) {
        std::vector<Nack> nacks;
        r.collectNacks(nowNs() + 1'000'000'000ull, 0, 0, nacks);
        ASSERT_FALSE(nacks.empty());
        std::vector<std::vector<std::uint8_t>> rep;
        for (auto& k : nacks)
            Packetizer::repair(f, k.block, k.need, rep);
        for (auto& m : rep)
            if (auto d = r.add(*parseVideo(m), nowNs()))
                done = std::move(d);
    }
    ASSERT_TRUE(done);
    EXPECT_EQ(done->bytes, f.bytes);
}
