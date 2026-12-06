// remotewm-stream-codec-bench: per-stage cost of each codec on this machine, no network, no X.
//   remotewm-stream-codec-bench [--size 1920x1080] [--frames 60] [--codecs tiles-lz4,tiles-zstd,h264,hevc,av1,h264-sw]
// Workloads: "key" (a 9x16 glyph changes per frame), "full" (alternating full-screen text pages), "scroll" (6
// px/frame).
#include <cstdio>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "remotewm/stream/codec.h"
#include "remotewm/stream/packetizer.h"

using namespace remotewm::stream;

namespace {
void page(std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t h, unsigned seed, int scroll) {
    std::mt19937 rng(seed);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            auto* p = &px[(std::size_t{y} * w + x) * 4];
            p[0] = 245;
            p[1] = 245;
            p[2] = 245;
            p[3] = 255;
        }
    for (int y = 100; y + 14 < static_cast<int>(h) * 2; y += 18)
        for (std::uint32_t x = 20; x < w - 40;) {
            const auto word = static_cast<std::uint32_t>(6 + rng() % 60);
            const int yy = y - scroll;
            if (yy >= 0 && yy + 14 < static_cast<int>(h))
                for (std::uint32_t c = 0; c < word; c += 7)
                    for (int dy = 0; dy < 11; ++dy)
                        for (std::uint32_t dx = 0; dx < 5; ++dx) {
                            auto* p = &px[(std::size_t(yy + dy) * w + x + c + dx) * 4];
                            p[0] = 20;
                            p[1] = 30;
                            p[2] = 60;
                        }
            x += word + 8;
        }
}
double ms(std::uint64_t ns) {
    return static_cast<double>(ns) / 1e6;
}
}  // namespace

int main(int argc, char** argv) {
    std::uint32_t w = 1920, h = 1080;
    int frames = 60;
    std::string codecs = "tiles-lz4,tiles-zstd,h264,hevc,av1,h264-sw";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--size" && i + 1 < argc)
            std::sscanf(argv[++i], "%ux%u", &w, &h);
        else if (a == "--frames" && i + 1 < argc)
            frames = std::stoi(argv[++i]);
        else if (a == "--codecs" && i + 1 < argc)
            codecs = argv[++i];
    }
    std::vector<std::uint8_t> a(std::size_t{w} * h * 4), b(a.size()), out(a.size());
    page(a, w, h, 1, 0);
    page(b, w, h, 2, 0);
    std::printf("%-11s %-6s %8s %8s %8s %8s %8s | %8s %8s %8s\n", "codec", "load", "KB/frame", "conv", "upload",
                "encode", "total", "decode", "readbk", "conv");
    std::stringstream ss(codecs);
    for (std::string name; std::getline(ss, name, ',');) {
        const bool sw = name == "h264-sw";
        auto codec = parseCodecName(sw ? "h264" : name);
        if (!codec)
            continue;
        for (std::string load : {"key", "full", "scroll"}) {
            EncoderConfig c;
            c.codec = *codec;
            c.width = w;
            c.height = h;
            c.hardware = !sw;
            c.bitrateKbps = 60000;
            c.vbvFrames = 2;
            auto enc = makeEncoder(c);
            auto dec = makeDecoder(*codec, w, h, !sw);
            if (!enc || !dec) {
                std::printf("%-11s unavailable: %s\n", name.c_str(),
                            enc ? dec.error().message.c_str() : enc.error().message.c_str());
                break;
            }
            std::uint64_t bytes = 0, conv = 0, up = 0, total = 0, dect = 0, rb = 0, dconv = 0;
            int n = 0;
            std::vector<std::uint8_t> cur = a;
            for (int f = 0; f < frames + 1; ++f) {
                std::vector<Rect> dmg;
                bool full = f == 0;
                if (load == "full") {
                    cur = (f % 2) ? b : a;
                    full = true;
                } else if (load == "scroll") {
                    page(cur, w, h, 1, f * 6);
                    full = true;
                } else {
                    const std::uint32_t x = 40 + (f * 12) % (w - 100), y = 120;
                    for (std::uint32_t yy = y; yy < y + 16; ++yy)
                        for (std::uint32_t xx = x; xx < x + 9; ++xx)
                            cur[(std::size_t{yy} * w + xx) * 4] ^= 0xFF;
                    dmg.push_back(Rect{x, y, 9, 16});
                }
                auto e = (*enc)->encode(RawFrame{cur.data(), w * 4, w, h, dmg, full}, f == 0);
                if (!e) {
                    std::printf("encode failed: %s\n", e.error().message.c_str());
                    return 1;
                }
                const std::uint64_t d0 = nowNs();
                auto d = (*dec)->decode(e->payload, e->keyframe, DecodeTarget{out.data(), w * 4, w, h});
                const std::uint64_t d1 = nowNs();
                if (!d) {
                    std::printf("decode failed: %s\n", d.error().message.c_str());
                    return 1;
                }
                if (f == 0)
                    continue;  // keyframe warm-up
                ++n;
                bytes += e->payload.size();
                conv += e->convertNs;
                up += e->uploadNs;
                total += e->encodeDoneNs - e->encodeStartNs;
                dect += d1 - d0;
                rb += d->readbackNs;
                dconv += d->convertNs - d->readbackNs;
            }
            const double k = n ? 1.0 / n : 0;
            std::printf("%-11s %-6s %8.1f %8.2f %8.2f %8.2f %8.2f | %8.2f %8.2f %8.2f\n", name.c_str(), load.c_str(),
                        static_cast<double>(bytes) * k / 1024, ms(conv) * k, ms(up) * k, ms(total - conv - up) * k,
                        ms(total) * k, ms(dect) * k, ms(rb) * k, ms(dconv) * k);
        }
    }
    std::printf("(ms per frame; encode = time in the encoder after upload; decode includes readback + conversion)\n");
    return 0;
}
