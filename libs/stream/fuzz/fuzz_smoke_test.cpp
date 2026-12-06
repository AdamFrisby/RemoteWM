// Deterministic mutation smoke test over valid seeds (the libFuzzer target runs the same body unbounded).
#include <gtest/gtest.h>

#include <algorithm>
#include <random>

#include "remotewm/stream/codec.h"
#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/wire.h"

namespace remotewm::stream {
int fuzzStreamOne(const std::uint8_t*, std::size_t);
}
using namespace remotewm::stream;

TEST(StreamFuzzSmoke, MutatedMessagesNeverCrash) {
    std::vector<std::vector<std::uint8_t>> seeds;
    {  // control messages
        std::vector<std::uint8_t> m{0};
        Feedback fb;
        fb.nacks.push_back({1, 0, 1});
        fb.lostFrames = {2};
        serialize(m, fb);
        seeds.push_back(m);
        m = {0};
        StatusMsg s;
        serialize(m, s);
        seeds.push_back(m);
        m = {0};
        std::vector<InputEvent> ev(2);
        ev[0].seq = 1;
        ev[1].seq = 2;
        serialize(m, ev);
        seeds.push_back(m);
    }
    {  // fragments of a real frame
        OutgoingFrame f;
        f.id = 1;
        f.codec = Codec::TilesLz4;
        f.bytes.assign(5000, 7);
        std::vector<std::vector<std::uint8_t>> msgs;
        Packetizer::packetize(f, 50'000, msgs);
        std::vector<std::uint8_t> m{1};
        for (auto& x : msgs) {
            m.push_back(static_cast<std::uint8_t>(x.size()));
            m.push_back(static_cast<std::uint8_t>(x.size() >> 8));
            m.insert(m.end(), x.begin(), x.end());
        }
        seeds.push_back(m);
    }
    {  // a real tile payload
        EncoderConfig c;
        c.codec = Codec::TilesLz4;
        c.width = 200;
        c.height = 130;
        c.threads = 1;
        auto e = makeEncoder(c);
        std::vector<std::uint8_t> px(200 * 130 * 4);
        for (std::size_t i = 0; i < px.size(); ++i)
            px[i] = static_cast<std::uint8_t>(i * 31 / 7);
        auto out = (*e)->encode(RawFrame{px.data(), 800, 200, 130, {}, true}, true);
        std::vector<std::uint8_t> m(1 + out->payload.size());
        m[0] = 2;
        std::copy(out->payload.begin(), out->payload.end(), m.begin() + 1);
        seeds.push_back(m);
    }
    std::mt19937 rng(42);
    for (int it = 0; it < 20000; ++it) {
        auto m = seeds[rng() % seeds.size()];
        const int muts = 1 + static_cast<int>(rng() % 8);
        for (int k = 0; k < muts && !m.empty(); ++k) {
            switch (rng() % 4) {
                case 0:
                    m[rng() % m.size()] ^= static_cast<std::uint8_t>(1u << (rng() % 8));
                    break;
                case 1:
                    m[rng() % m.size()] = static_cast<std::uint8_t>(rng());
                    break;
                case 2:
                    m.resize(rng() % (m.size() + 1));
                    break;
                case 3:
                    m.insert(m.begin() + static_cast<std::ptrdiff_t>(rng() % (m.size() + 1)),
                             static_cast<std::uint8_t>(rng()));
                    break;
            }
        }
        if (!m.empty())
            m[0] = seeds[rng() % seeds.size()][0];
        fuzzStreamOne(m.data(), m.size());
    }
    SUCCEED();
}
