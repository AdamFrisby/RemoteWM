// Deterministic mutation smoke test: runs the fuzz entry point over mutated seed streams in
// every normal test run, so the harness keeps working even without libFuzzer.
#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <cstdlib>
#include <random>
#include <vector>

#include "fuzz_entry.h"

namespace {
using Bytes = std::vector<std::uint8_t>;

void be16(Bytes& b, unsigned v) { b.push_back(static_cast<std::uint8_t>(v >> 8)); b.push_back(static_cast<std::uint8_t>(v)); }
void be32(Bytes& b, std::uint32_t v) { be16(b, v >> 16); be16(b, v & 0xFFFF); }
void rect(Bytes& b, unsigned x, unsigned y, unsigned w, unsigned h, std::int32_t e) {
    be16(b, x); be16(b, y); be16(b, w); be16(b, h); be32(b, static_cast<std::uint32_t>(e));
}
Bytes deflated(const Bytes& in) {
    z_stream z{};
    deflateInit(&z, 6);
    Bytes out(deflateBound(&z, static_cast<uLong>(in.size())) + 32);
    z.next_in = const_cast<Bytef*>(in.data());
    z.avail_in = static_cast<uInt>(in.size());
    z.next_out = out.data();
    z.avail_out = static_cast<uInt>(out.size());
    deflate(&z, Z_SYNC_FLUSH);
    out.resize(out.size() - z.avail_out);
    deflateEnd(&z);
    return out;
}

std::vector<Bytes> seeds() {
    std::vector<Bytes> s;
    {  // full handshake: 3.8, VNC auth, ServerInit, one raw rect
        Bytes b = {0, 0};
        const char* v = "RFB 003.008\n";
        b.insert(b.end(), v, v + 12);
        b.insert(b.end(), {2, 2, 1});
        b.insert(b.end(), 16, 0x55);
        be32(b, 0);
        be16(b, 16); be16(b, 16);
        b.insert(b.end(), {32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0});
        be32(b, 4);
        b.insert(b.end(), {'d', 'e', 's', 'k'});
        b.insert(b.end(), {0, 0, 0, 1});
        rect(b, 0, 0, 2, 2, 0);
        b.insert(b.end(), 16, 0x7F);
        s.push_back(b);
    }
    {  // VeNCrypt negotiation
        Bytes b = {1, 3};
        const char* v = "RFB 003.008\n";
        b.insert(b.end(), v, v + 12);
        b.insert(b.end(), {1, 19, 0, 2, 0, 2});
        be32(b, 261); be32(b, 259);
        b.push_back(1);
        s.push_back(b);
    }
    {  // running: every encoding in one update + messages
        Bytes b = {2 | 8, 0};
        b.insert(b.end(), {0, 0, 0, 9});
        rect(b, 0, 0, 2, 1, 0); b.insert(b.end(), 8, 1);
        rect(b, 4, 4, 2, 2, 1); be16(b, 0); be16(b, 0);
        rect(b, 0, 0, 4, 4, 2); be32(b, 1); b.insert(b.end(), 4, 2); b.insert(b.end(), 4, 3); be16(b, 1); be16(b, 1); be16(b, 2); be16(b, 2);
        rect(b, 0, 0, 20, 16, 5); b.insert(b.end(), {2 | 4 | 8, 1, 1, 1, 0, 2, 2, 2, 0, 1, 0x11, 0x22, 8 | 16, 1, 9, 9, 9, 0, 0x00, 0x11});
        {
            Bytes t = {1, 5, 6, 7};
            const Bytes z = deflated(t);
            rect(b, 0, 0, 8, 8, 16); be32(b, static_cast<std::uint32_t>(z.size())); b.insert(b.end(), z.begin(), z.end());
        }
        rect(b, 0, 0, 8, 8, 7); b.insert(b.end(), {0x80, 1, 2, 3});
        rect(b, 0, 0, 2, 2, 7); b.insert(b.end(), {0x40, 1, 1, 1, 1, 1, 2, 2, 2, 0x80, 0x40});
        rect(b, 1, 1, 2, 2, -239); b.insert(b.end(), 16, 4); b.insert(b.end(), {0x80, 0x40});
        rect(b, 0, 0, 32, 32, -308); b.insert(b.end(), {1, 0, 0, 0}); b.insert(b.end(), 16, 0);
        b.insert(b.end(), {2, 3, 0, 0, 0, 0, 0, 0, 2, 'h', 'i'});
        b.insert(b.end(), {1, 0, 0, 0, 0, 1, 255, 255, 0, 0, 0, 0});
        b.insert(b.end(), {0, 0, 0xFF, 0xFF});
        rect(b, 0, 0, 16, 16, -223);
        rect(b, 0, 0, 0, 0, -224);
        s.push_back(b);
    }
    for (std::uint8_t mode = 3; mode < 8; ++mode) {
        Bytes b = s[2];
        b[0] = mode;
        b[1] = static_cast<std::uint8_t>(mode * 3);
        s.push_back(b);
    }
    return s;
}
}  // namespace

TEST(RfbFuzzSmoke, SeedsAndMutationsNeverCrash) {
    const auto corpus = seeds();
    std::mt19937 rng(20260101);
    std::size_t runs = 0;
    int iterations = 4000;  // per seed; raise with RWS_FUZZ_SMOKE_ITERATIONS for a longer soak
    if (const char* env = std::getenv("RWS_FUZZ_SMOKE_ITERATIONS")) iterations = std::max(1, std::atoi(env));
    for (const auto& seed : corpus) {
        rws::rfb::fuzz::runOne(seed.data(), seed.size());
        for (std::size_t cut = 0; cut <= seed.size(); ++cut) {  // every truncation
            rws::rfb::fuzz::runOne(seed.data(), cut);
            ++runs;
        }
        for (int i = 0; i < iterations; ++i) {
            Bytes m = seed;
            if (i % 7 == 0 && corpus.size() > 1) {  // splice with another seed
                const auto& other = corpus[rng() % corpus.size()];
                const std::size_t a = rng() % (m.size() + 1), b = rng() % (other.size() + 1);
                m.resize(a);
                m.insert(m.end(), other.begin() + static_cast<std::ptrdiff_t>(b), other.end());
            }
            const int edits = 1 + static_cast<int>(rng() % 4);
            for (int e = 0; e < edits && !m.empty(); ++e) {
                const std::size_t pos = rng() % m.size();
                switch (rng() % 5) {
                    case 0: m[pos] = static_cast<std::uint8_t>(rng()); break;
                    case 1: m[pos] ^= static_cast<std::uint8_t>(1u << (rng() % 8)); break;
                    case 2: m[pos] = (rng() % 2) ? 0xFF : 0x00; break;
                    case 3: m.insert(m.begin() + static_cast<std::ptrdiff_t>(pos), static_cast<std::uint8_t>(rng())); break;
                    default: m.erase(m.begin() + static_cast<std::ptrdiff_t>(pos)); break;
                }
            }
            rws::rfb::fuzz::runOne(m.data(), m.size());
            ++runs;
        }
    }
    EXPECT_GT(runs, 30000u);
}
