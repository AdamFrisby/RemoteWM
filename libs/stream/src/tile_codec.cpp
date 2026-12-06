// Lossless screen-content codec: 64x64 tiles, only tiles that changed (damage + exact compare), each tile coded
// independently (solid colour, raw BGR, LZ4 or zstd -1) so encode and decode parallelise and a lost frame only
// affects its own tiles (the sender re-sends them at current content: no keyframe needed after a loss).
//
// Payload: u16 tileSize | u32 count | count x { u16 tx | u16 ty | u8 method | u32 len | len bytes }
#include <lz4.h>
#include <zstd.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

#include "remotewm/stream/codec.h"
#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/parallel.h"

namespace remotewm::stream {
namespace {

constexpr std::uint32_t kTile = 64;
constexpr std::uint8_t kSolid = 0, kRaw = 1, kLz4 = 2, kZstd = 3;
[[maybe_unused]] constexpr std::size_t kTileHeader = 9;  // documents the wire layout

struct TileGeo {
    std::uint32_t tilesX = 0, tilesY = 0;
    std::uint32_t w = 0, h = 0;
    std::uint32_t tw(std::uint32_t tx) const { return std::min(kTile, w - tx * kTile); }
    std::uint32_t th(std::uint32_t ty) const { return std::min(kTile, h - ty * kTile); }
};

class TileEncoder final : public Encoder {
public:
    explicit TileEncoder(const EncoderConfig& c) : cfg_(c), pool_(std::max<std::uint32_t>(1, c.threads)) {
        geo_ = TileGeo{(c.width + kTile - 1) / kTile, (c.height + kTile - 1) / kTile, c.width, c.height};
        prev_.assign(std::size_t{c.width} * c.height * 4, 0);
        resync_.assign(std::size_t{geo_.tilesX} * geo_.tilesY, false);
    }

    std::string describe() const override {
        return std::string(codecName(cfg_.codec)) + " lossless 64x64 tiles, " + std::to_string(pool_.threads()) +
               " threads";
    }

    void resync(std::span<const std::uint32_t> lost) override {
        for (std::uint32_t id : lost) {
            auto it = sentTiles_.find(id);
            if (it == sentTiles_.end()) {  // unknown (too old): everything
                std::fill(resync_.begin(), resync_.end(), true);
                continue;
            }
            for (std::uint32_t t : it->second)
                resync_[t] = true;
        }
    }

    void assignedFrameId(std::uint32_t id) override {
        sentTiles_[id] = std::move(lastTiles_);
        lastTiles_.clear();
        while (sentTiles_.size() > 256)
            sentTiles_.erase(sentTiles_.begin());
    }

    Result<EncodedFrame> encode(const RawFrame& f, bool forceKey) override {
        if (f.width != cfg_.width || f.height != cfg_.height)
            return fail(ErrorCode::InvalidArgument, "frame size changed");
        EncodedFrame out;
        out.encodeStartNs = nowNs();
        const std::size_t nTiles = std::size_t{geo_.tilesX} * geo_.tilesY;
        std::vector<bool> cand(nTiles, false), forced(nTiles, false);
        if (forceKey || f.full)
            std::fill(cand.begin(), cand.end(), true);
        if (forceKey)
            std::fill(forced.begin(), forced.end(), true);
        for (const Rect& r : f.damage) {
            if (r.w == 0 || r.h == 0 || r.x >= f.width || r.y >= f.height)
                continue;
            const std::uint32_t x1 = std::min(f.width, r.x + r.w), y1 = std::min(f.height, r.y + r.h);
            for (std::uint32_t ty = r.y / kTile; ty <= (y1 - 1) / kTile; ++ty)
                for (std::uint32_t tx = r.x / kTile; tx <= (x1 - 1) / kTile; ++tx)
                    cand[ty * geo_.tilesX + tx] = true;
        }
        for (std::size_t i = 0; i < nTiles; ++i)
            if (resync_[i]) {
                cand[i] = true;
                forced[i] = true;
                resync_[i] = false;
            }
        std::vector<std::uint32_t> list;
        for (std::size_t i = 0; i < nTiles; ++i)
            if (cand[i])
                list.push_back(static_cast<std::uint32_t>(i));
        // Compare + code in parallel; each task owns its output buffer.
        std::vector<std::vector<std::uint8_t>> coded(list.size());
        pool_.run(list.size(), [&](std::size_t li) {
            const std::uint32_t t = list[li];
            const std::uint32_t tx = t % geo_.tilesX, ty = t / geo_.tilesX;
            const std::uint32_t tw = geo_.tw(tx), th = geo_.th(ty);
            const std::uint8_t* src = f.pixels + std::size_t{ty} * kTile * f.stride + std::size_t{tx} * kTile * 4;
            std::uint8_t* old = prev_.data() + (std::size_t{ty} * kTile * cfg_.width + std::size_t{tx} * kTile) * 4;
            bool changed = forced[t];
            for (std::uint32_t row = 0; row < th && !changed; ++row)
                changed = std::memcmp(src + std::size_t{row} * f.stride, old + std::size_t{row} * cfg_.width * 4,
                                      std::size_t{tw} * 4) != 0;
            if (!changed)
                return;
            for (std::uint32_t row = 0; row < th; ++row)
                std::memcpy(old + std::size_t{row} * cfg_.width * 4, src + std::size_t{row} * f.stride,
                            std::size_t{tw} * 4);
            codeTile(src, f.stride, tx, ty, tw, th, coded[li]);
        });
        std::uint32_t count = 0;
        std::size_t bytes = 6;
        for (auto& c : coded)
            if (!c.empty()) {
                ++count;
                bytes += c.size();
            }
        out.payload.reserve(bytes);
        Writer w(out.payload);
        w.put<std::uint16_t>(kTile);
        w.put<std::uint32_t>(count);
        lastTiles_.clear();
        for (std::size_t li = 0; li < coded.size(); ++li)
            if (!coded[li].empty()) {
                w.bytes(coded[li]);
                lastTiles_.push_back(list[li]);
            }
        out.tiles = count;
        out.keyframe = forceKey;
        out.encodeDoneNs = nowNs();
        return out;
    }

private:
    void codeTile(const std::uint8_t* src, std::uint32_t stride, std::uint32_t tx, std::uint32_t ty, std::uint32_t tw,
                  std::uint32_t th, std::vector<std::uint8_t>& out) {
        Writer w(out);
        w.put<std::uint16_t>(static_cast<std::uint16_t>(tx));
        w.put<std::uint16_t>(static_cast<std::uint16_t>(ty));
        // Solid?
        std::uint32_t first;
        std::memcpy(&first, src, 4);
        first &= 0x00FFFFFF;
        bool solid = true;
        for (std::uint32_t row = 0; row < th && solid; ++row) {
            const std::uint8_t* p = src + std::size_t{row} * stride;
            for (std::uint32_t x = 0; x < tw; ++x) {
                std::uint32_t v;
                std::memcpy(&v, p + x * 4, 4);
                if ((v & 0x00FFFFFF) != first) {
                    solid = false;
                    break;
                }
            }
        }
        if (solid) {
            w.put<std::uint8_t>(kSolid);
            w.put<std::uint32_t>(4);
            w.put<std::uint32_t>(first);
            return;
        }
        thread_local std::vector<std::uint8_t> packed, comp;
        const std::size_t raw = std::size_t{tw} * th * 3;
        packed.resize(raw);
        std::uint8_t* d = packed.data();
        for (std::uint32_t row = 0; row < th; ++row) {
            const std::uint8_t* p = src + std::size_t{row} * stride;
            for (std::uint32_t x = 0; x < tw; ++x, d += 3) {
                d[0] = p[x * 4];
                d[1] = p[x * 4 + 1];
                d[2] = p[x * 4 + 2];
            }
        }
        std::size_t clen = 0;
        std::uint8_t method = kRaw;
        if (cfg_.codec == Codec::TilesZstd) {
            thread_local ZSTD_CCtx* cctx = ZSTD_createCCtx();
            comp.resize(ZSTD_compressBound(raw));
            const std::size_t r = ZSTD_compressCCtx(cctx, comp.data(), comp.size(), packed.data(), raw, 1);
            if (!ZSTD_isError(r) && r < raw) {
                clen = r;
                method = kZstd;
            }
        } else {
            comp.resize(static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(raw))));
            const int r =
                LZ4_compress_default(reinterpret_cast<const char*>(packed.data()), reinterpret_cast<char*>(comp.data()),
                                     static_cast<int>(raw), static_cast<int>(comp.size()));
            if (r > 0 && static_cast<std::size_t>(r) < raw) {
                clen = static_cast<std::size_t>(r);
                method = kLz4;
            }
        }
        w.put<std::uint8_t>(method);
        if (method == kRaw) {
            w.put<std::uint32_t>(static_cast<std::uint32_t>(raw));
            w.bytes(packed);
        } else {
            w.put<std::uint32_t>(static_cast<std::uint32_t>(clen));
            w.bytes(std::span<const std::uint8_t>(comp.data(), clen));
        }
    }

    EncoderConfig cfg_;
    ParallelFor pool_;
    TileGeo geo_;
    std::vector<std::uint8_t> prev_;
    std::vector<bool> resync_;
    std::vector<std::uint32_t> lastTiles_;
    std::map<std::uint32_t, std::vector<std::uint32_t>> sentTiles_;
};

class TileDecoder final : public Decoder {
public:
    TileDecoder(Codec c, std::uint32_t w, std::uint32_t h, std::uint32_t threads)
        : codec_(c),
          pool_(std::max<std::uint32_t>(1, threads)),
          geo_{(w + kTile - 1) / kTile, (h + kTile - 1) / kTile, w, h} {}

    std::string describe() const override { return std::string(codecName(codec_)) + " decoder"; }

    Result<DecodeResult> decode(std::span<const std::uint8_t> payload, bool, const DecodeTarget& t) override {
        if (t.width != geo_.w || t.height != geo_.h)
            return fail(ErrorCode::InvalidArgument, "target size mismatch");
        Reader r(payload);
        if (r.get<std::uint16_t>() != kTile)
            return fail(ErrorCode::ProtocolError, "tile size");
        const std::uint32_t count = r.get<std::uint32_t>();
        if (!r.ok() || count > geo_.tilesX * geo_.tilesY)
            return fail(ErrorCode::ProtocolError, "tile count");
        struct Item {
            std::uint32_t tx, ty;
            std::uint8_t method;
            std::span<const std::uint8_t> data;
        };
        std::vector<Item> items;
        items.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            Item it;
            it.tx = r.get<std::uint16_t>();
            it.ty = r.get<std::uint16_t>();
            it.method = r.get<std::uint8_t>();
            const std::uint32_t len = r.get<std::uint32_t>();
            if (!r.ok() || it.tx >= geo_.tilesX || it.ty >= geo_.tilesY || it.method > kZstd)
                return fail(ErrorCode::ProtocolError, "tile header");
            const std::size_t raw = std::size_t{geo_.tw(it.tx)} * geo_.th(it.ty) * 3;
            if ((it.method == kSolid && len != 4) || (it.method == kRaw && len != raw) || len > raw + 64)
                return fail(ErrorCode::ProtocolError, "tile length");
            it.data = r.bytes(len);
            if (!r.ok())
                return fail(ErrorCode::ProtocolError, "tile truncated");
            items.push_back(it);
        }
        if (r.remaining() != 0)
            return fail(ErrorCode::ProtocolError, "trailing bytes");
        std::atomic<bool> bad{false};
        pool_.run(items.size(), [&](std::size_t i) {
            const Item& it = items[i];
            const std::uint32_t tw = geo_.tw(it.tx), th = geo_.th(it.ty);
            std::uint8_t* dst = t.pixels + std::size_t{it.ty} * kTile * t.stride + std::size_t{it.tx} * kTile * 4;
            if (it.method == kSolid) {
                std::uint32_t v;
                std::memcpy(&v, it.data.data(), 4);
                v |= 0xFF000000u;
                for (std::uint32_t row = 0; row < th; ++row) {
                    auto* p = dst + std::size_t{row} * t.stride;
                    for (std::uint32_t x = 0; x < tw; ++x)
                        std::memcpy(p + x * 4, &v, 4);
                }
                return;
            }
            const std::size_t raw = std::size_t{tw} * th * 3;
            thread_local std::vector<std::uint8_t> buf;
            const std::uint8_t* px = it.data.data();
            if (it.method != kRaw) {
                buf.resize(raw);
                if (it.method == kLz4) {
                    const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(it.data.data()),
                                                      reinterpret_cast<char*>(buf.data()),
                                                      static_cast<int>(it.data.size()), static_cast<int>(raw));
                    if (n != static_cast<int>(raw)) {
                        bad = true;
                        return;
                    }
                } else {
                    thread_local ZSTD_DCtx* dctx = ZSTD_createDCtx();
                    const std::size_t n = ZSTD_decompressDCtx(dctx, buf.data(), raw, it.data.data(), it.data.size());
                    if (ZSTD_isError(n) || n != raw) {
                        bad = true;
                        return;
                    }
                }
                px = buf.data();
            }
            for (std::uint32_t row = 0; row < th; ++row) {
                auto* p = dst + std::size_t{row} * t.stride;
                for (std::uint32_t x = 0; x < tw; ++x, px += 3) {
                    p[x * 4] = px[0];
                    p[x * 4 + 1] = px[1];
                    p[x * 4 + 2] = px[2];
                    p[x * 4 + 3] = 0xFF;
                }
            }
        });
        if (bad)
            return fail(ErrorCode::ProtocolError, "tile decompression failed");
        DecodeResult res;
        res.full = false;
        for (const Item& it : items)
            res.damage.push_back(Rect{it.tx * kTile, it.ty * kTile, geo_.tw(it.tx), geo_.th(it.ty)});
        return res;
    }

private:
    Codec codec_;
    ParallelFor pool_;
    TileGeo geo_;
};

}  // namespace

std::unique_ptr<Encoder> makeTileEncoder(const EncoderConfig& c) {
    return std::make_unique<TileEncoder>(c);
}
std::unique_ptr<Decoder> makeTileDecoder(Codec c, std::uint32_t w, std::uint32_t h, std::uint32_t threads) {
    return std::make_unique<TileDecoder>(c, w, h, threads);
}

}  // namespace remotewm::stream
