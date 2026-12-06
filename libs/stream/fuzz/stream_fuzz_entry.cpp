// Shared fuzz body: every parser that sees authenticated-peer bytes, the reassembler, and the tile decoder.
#include <cstddef>
#include <cstdint>
#include <span>

#include "remotewm/stream/codec.h"
#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/wire.h"

namespace remotewm::stream {

int fuzzStreamOne(const std::uint8_t* data, std::size_t size) {
    std::span<const std::uint8_t> in(data, size);
    if (size == 0)
        return 0;
    // Selector byte picks the target so one corpus covers them all.
    const std::uint8_t sel = in[0];
    auto body = in.subspan(1);
    switch (sel % 4) {
        case 0: {
            (void)peekType(body);
            (void)parseFeedback(body);
            (void)parseInput(body);
            (void)parseStatus(body);
            (void)parseCursorChunk(body);
            (void)parseConfig(body);
            (void)parseEnvelope(body);
            break;
        }
        case 1: {  // a sequence of video fragments, each u16-length-prefixed
            static Reassembler r;
            std::size_t off = 0;
            std::uint64_t t = 1;
            while (off + 2 <= body.size()) {
                const std::size_t n = body[off] | (std::size_t{body[off + 1]} << 8);
                off += 2;
                if (n > body.size() - off)
                    break;
                if (auto v = parseVideo(body.subspan(off, n)))
                    (void)r.add(*v, t += 1000);
                off += n;
            }
            std::vector<Nack> nacks;
            r.collectNacks(t + 10'000'000, 0, 0, nacks);
            (void)r.expire(t + 1'000'000'000ull, 1);
            break;
        }
        case 2:
        case 3: {  // tile payload into a small canvas
            static auto dec = makeDecoder(sel % 2 ? Codec::TilesZstd : Codec::TilesLz4, 200, 130, false, {}, 1);
            static std::vector<std::uint8_t> px(200 * 130 * 4);
            (void)(*dec)->decode(body, false, DecodeTarget{px.data(), 200 * 4, 200, 130});
            break;
        }
    }
    return 0;
}

}  // namespace remotewm::stream
