// Binary frame channel codec (protocol v2): round trips, caps and a hostile-input table.
#include "remotewm/seamless/frame_codec.h"

#include <gtest/gtest.h>
#include <zlib.h>

#include <cstring>
#include <functional>
#include <random>

using namespace remotewm::seamless;
using remotewm::ErrorCode;

namespace {
std::span<const std::byte> bytes(const std::string& s) {
    return std::as_bytes(std::span(s.data(), s.size()));
}
std::span<const std::byte> payloadOf(const std::string& message) {
    return bytes(message).subspan(kBinaryHeaderBytes);
}

void put16(std::string& s, unsigned v) {
    s.push_back(static_cast<char>(v & 0xff));
    s.push_back(static_cast<char>((v >> 8) & 0xff));
}
void put32(std::string& s, unsigned v) {
    put16(s, v & 0xffff);
    put16(s, v >> 16);
}
void put64(std::string& s, std::uint64_t v) {
    put32(s, static_cast<unsigned>(v & 0xffffffffu));
    put32(s, static_cast<unsigned>(v >> 32));
}

std::string frameHeader(std::uint64_t window, unsigned generation, unsigned w, unsigned h, unsigned flags,
                        unsigned rects) {
    std::string s;
    put64(s, window);
    put32(s, generation);
    put16(s, w);
    put16(s, h);
    put16(s, flags);
    put16(s, rects);
    return s;
}
std::string rect(unsigned x, unsigned y, unsigned w, unsigned h, unsigned enc, const std::string& data, int pad = 0) {
    std::string s;
    put16(s, x);
    put16(s, y);
    put16(s, w);
    put16(s, h);
    s.push_back(static_cast<char>(enc));
    s.push_back(static_cast<char>(pad));
    s.append(2, '\0');
    put32(s, static_cast<unsigned>(data.size()));
    return s + data;
}
std::string deflated(const std::string& raw) {
    uLongf n = compressBound(static_cast<uLong>(raw.size()));
    std::string out(n, '\0');
    EXPECT_EQ(compress2(reinterpret_cast<Bytef*>(out.data()), &n, reinterpret_cast<const Bytef*>(raw.data()),
                        static_cast<uLong>(raw.size()), 6),
              Z_OK);
    out.resize(n);
    return out;
}
std::vector<std::byte> pixels(std::size_t w, std::size_t h, unsigned seed, bool noise) {
    std::vector<std::byte> p(w * h * 4);
    std::mt19937 rng(seed);
    for (std::size_t i = 0; i < p.size(); ++i)
        p[i] = static_cast<std::byte>(noise ? rng() & 0xff : (seed + i / 4 / w) & 0xff);
    return p;
}
}  // namespace

TEST(FrameCodec, RoundTripsRawAndZlibRectsWithStride) {
    for (PixelEncoding enc : {PixelEncoding::Raw, PixelEncoding::Zlib}) {
        FrameEncoder e(enc);
        const auto flat = pixels(40, 30, 7, false), noisy = pixels(16, 9, 3, true);
        e.begin(0x1234567890ull, 3, 300, 200, kFramePremultipliedAlpha | kFrameKeyframe);
        // Source stride larger than the row: only w*4 bytes per row may be taken.
        std::vector<std::byte> padded(30 * 200, std::byte{0xEE});
        for (std::size_t y = 0; y < 30; ++y)
            std::memcpy(padded.data() + y * 200, flat.data() + y * 160, 160);
        ASSERT_TRUE(e.addRect(Rect{10, 20, 40, 30}, padded.data(), 200));
        ASSERT_TRUE(e.addRect(Rect{284, 191, 16, 9}, noisy.data(), 64));
        EXPECT_EQ(e.rectCount(), 2u);
        const std::string msg = e.finish(true);
        ASSERT_GT(msg.size(), kBinaryHeaderBytes + kWindowFrameHeaderBytes);
        EXPECT_EQ(static_cast<std::uint8_t>(msg[0]), kBinaryMagic0);
        EXPECT_EQ(static_cast<std::uint8_t>(msg[2]), static_cast<std::uint8_t>(BinaryType::WindowFrame));

        auto f = parseWindowFrame(payloadOf(msg));
        ASSERT_TRUE(f) << f.error().message;
        EXPECT_EQ(f->window, 0x1234567890ull);
        EXPECT_EQ(f->generation, 3u);
        EXPECT_EQ(f->width, 300u);
        EXPECT_EQ(f->height, 200u);
        EXPECT_TRUE(f->premultipliedAlpha());
        EXPECT_TRUE(f->keyframe());
        EXPECT_TRUE(f->end());
        ASSERT_EQ(f->rects.size(), 2u);
        EXPECT_EQ(f->rects[0].rect, (Rect{10, 20, 40, 30}));
        EXPECT_EQ(f->rects[0].encoding, enc);                 // flat content compresses
        EXPECT_EQ(f->rects[1].encoding, PixelEncoding::Raw);  // noise does not: stored raw even when zlib is asked
        if (enc == PixelEncoding::Zlib) {
            EXPECT_LT(f->rects[0].data.size(), flat.size() / 4);
        }

        // Decode into a destination with a larger stride; bytes outside the rows stay untouched.
        std::vector<std::byte> dst(30 * 176, std::byte{0x55});
        ASSERT_TRUE(decodeRect(f->rects[0], dst.data(), 176));
        for (std::size_t y = 0; y < 30; ++y) {
            EXPECT_EQ(std::memcmp(dst.data() + y * 176, flat.data() + y * 160, 160), 0) << y;
            EXPECT_EQ(dst[y * 176 + 160], std::byte{0x55});
        }
        std::vector<std::byte> dst2(noisy.size());
        ASSERT_TRUE(decodeRect(f->rects[1], dst2.data(), 64));
        EXPECT_EQ(dst2, noisy);
    }
}

TEST(FrameCodec, EncoderRefusesRectsOutsideTheFrameAndSplitsFrames) {
    FrameEncoder e;
    const auto p = pixels(8, 8, 1, false);
    EXPECT_FALSE(e.addRect(Rect{0, 0, 8, 8}, p.data(), 32));  // begin() missing
    e.begin(1, 1, 16, 16, 0);
    EXPECT_FALSE(e.addRect(Rect{9, 0, 8, 8}, p.data(), 32));
    EXPECT_FALSE(e.addRect(Rect{0, -1, 8, 8}, p.data(), 32));
    EXPECT_FALSE(e.addRect(Rect{0, 0, 8, 8}, p.data(), 31));
    EXPECT_FALSE(e.addRect(Rect{0, 0, 8, 8}, nullptr, 32));
    ASSERT_TRUE(e.addRect(Rect{8, 8, 8, 8}, p.data(), 32));
    const std::string first = e.finish(false);
    auto f1 = parseWindowFrame(payloadOf(first));
    ASSERT_TRUE(f1);
    EXPECT_FALSE(f1->end());
    e.begin(1, 1, 16, 16, 0);
    const std::string last = e.finish(true);  // an end marker without rects is valid
    auto f2 = parseWindowFrame(payloadOf(last));
    ASSERT_TRUE(f2);
    EXPECT_TRUE(f2->end());
    EXPECT_TRUE(f2->rects.empty());
}

TEST(FrameCodec, HostileFramePayloadsAreRejected) {
    const std::string raw4(2 * 2 * 4, '\x7f');
    FrameLimits small;
    small.maxWindowDimension = 100;
    small.maxWindowPixels = 5000;
    small.maxRectsPerMessage = 2;
    small.maxBinaryMessageBytes = 4096;
    struct Case {
        const char* name;
        std::string payload;
        ErrorCode code;
    };
    const std::vector<Case> cases = {
        {"empty", "", ErrorCode::ProtocolError},
        {"truncated header", frameHeader(1, 1, 10, 10, 0, 0).substr(0, 19), ErrorCode::ProtocolError},
        {"window id 0", frameHeader(0, 1, 10, 10, 0, 0), ErrorCode::ProtocolError},
        {"window id beyond 2^53", frameHeader(1ull << 60, 1, 10, 10, 0, 0), ErrorCode::ProtocolError},
        {"generation 0", frameHeader(1, 0, 10, 10, 0, 0), ErrorCode::ProtocolError},
        {"zero width", frameHeader(1, 1, 0, 10, 0, 0), ErrorCode::ProtocolError},
        {"zero height", frameHeader(1, 1, 10, 0, 0, 0), ErrorCode::ProtocolError},
        {"width over cap", frameHeader(1, 1, 101, 10, 0, 0), ErrorCode::ResourceExhausted},
        {"height over cap", frameHeader(1, 1, 10, 65535, 0, 0), ErrorCode::ResourceExhausted},
        {"area over cap", frameHeader(1, 1, 100, 51, 0, 0), ErrorCode::ResourceExhausted},
        {"unknown flag", frameHeader(1, 1, 10, 10, 0x8000, 0), ErrorCode::ProtocolError},
        {"too many rects",
         frameHeader(1, 1, 10, 10, 0, 3) + rect(0, 0, 2, 2, 0, raw4) + rect(0, 0, 2, 2, 0, raw4) +
             rect(0, 0, 2, 2, 0, raw4),
         ErrorCode::ResourceExhausted},
        {"rect count larger than data", frameHeader(1, 1, 10, 10, 0, 2) + rect(0, 0, 2, 2, 0, raw4),
         ErrorCode::ProtocolError},
        {"rect past right edge", frameHeader(1, 1, 10, 10, 0, 1) + rect(9, 0, 2, 2, 0, raw4), ErrorCode::ProtocolError},
        {"rect past bottom edge", frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 9, 2, 2, 0, raw4),
         ErrorCode::ProtocolError},
        {"rect x wraps", frameHeader(1, 1, 10, 10, 0, 1) + rect(65535, 0, 2, 2, 0, raw4), ErrorCode::ProtocolError},
        {"zero-size rect", frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 0, 2, 0, ""), ErrorCode::ProtocolError},
        {"unknown encoding", frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 2, 2, 9, raw4), ErrorCode::ProtocolError},
        {"padding not zero", frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 2, 2, 0, raw4, 1), ErrorCode::ProtocolError},
        {"raw too short", frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 2, 2, 0, raw4.substr(1)),
         ErrorCode::ProtocolError},
        {"raw too long", frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 2, 2, 0, raw4 + "x"), ErrorCode::ProtocolError},
        {"zlib with no data", frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 2, 2, 1, ""), ErrorCode::ProtocolError},
        {"data length beyond payload", frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 2, 2, 0, raw4).substr(0, 20),
         ErrorCode::ProtocolError},
        {"declared length 4 GiB",
         [&] {
             std::string s = frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 2, 2, 1, "abcd");
             s[kWindowFrameHeaderBytes + 12] = s[kWindowFrameHeaderBytes + 13] = s[kWindowFrameHeaderBytes + 14] =
                 s[kWindowFrameHeaderBytes + 15] = '\xff';
             return s;
         }(),
         ErrorCode::ProtocolError},
        {"trailing bytes", frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 2, 2, 0, raw4) + "z", ErrorCode::ProtocolError},
        {"message over cap", frameHeader(1, 1, 10, 10, 0, 0) + std::string(5000, 'x'), ErrorCode::ResourceExhausted},
    };
    for (const auto& c : cases) {
        auto f = parseWindowFrame(bytes(c.payload), small);
        ASSERT_FALSE(f) << c.name;
        EXPECT_EQ(f.error().code, c.code) << c.name << ": " << f.error().message;
    }
    // The same well-formed payload passes, so the table above fails for the stated reason only.
    EXPECT_TRUE(parseWindowFrame(bytes(frameHeader(1, 1, 10, 10, 0, 1) + rect(0, 0, 2, 2, 0, raw4)), small));
}

TEST(FrameCodec, HostileCompressedPixelsAreRejectedWithoutOverrunningTheDestination) {
    const std::size_t w = 8, h = 4, need = w * h * 4;
    const std::string exact(need, '\x11');
    struct Case {
        const char* name;
        std::string data;
    };
    std::string corrupt = deflated(exact);
    corrupt[corrupt.size() / 2] = static_cast<char>(corrupt[corrupt.size() / 2] ^ 0x5a);
    const std::vector<Case> cases = {
        {"not zlib at all", std::string(40, '\x42')},
        {"truncated stream", deflated(exact).substr(0, deflated(exact).size() - 3)},
        {"inflates to fewer bytes", deflated(std::string(need - 1, '\x11'))},
        {"inflates to one byte more", deflated(std::string(need + 1, '\x11'))},
        {"decompression bomb", deflated(std::string(64u << 20, '\0'))},
        {"trailing garbage after stream", deflated(exact) + "junk"},
        {"corrupted stream", corrupt},
        {"one byte", "x"},
    };
    for (const auto& c : cases) {
        // Guard bytes around the destination prove nothing is written outside it.
        std::vector<std::byte> buf(need + 64, std::byte{0xA5});
        FrameRectView v;
        v.rect = Rect{0, 0, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)};
        v.encoding = PixelEncoding::Zlib;
        v.data = bytes(c.data);
        auto st = decodeRect(v, buf.data() + 32, w * 4);
        ASSERT_FALSE(st) << c.name;
        EXPECT_EQ(st.error().code, ErrorCode::ProtocolError) << c.name;
        for (std::size_t i = 0; i < 32; ++i) {
            EXPECT_EQ(buf[i], std::byte{0xA5}) << c.name;
            EXPECT_EQ(buf[need + 32 + i], std::byte{0xA5}) << c.name;
        }
    }
    FrameRectView ok;
    ok.rect = Rect{0, 0, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)};
    ok.encoding = PixelEncoding::Zlib;
    const std::string good = deflated(exact);
    ok.data = bytes(good);
    std::vector<std::byte> dst(need);
    EXPECT_TRUE(decodeRect(ok, dst.data(), w * 4));
    EXPECT_FALSE(decodeRect(ok, dst.data(), w * 4 - 1));  // stride smaller than a row
    EXPECT_FALSE(decodeRect(ok, nullptr, w * 4));
    ok.encoding = PixelEncoding::Raw;  // raw with a wrong length
    EXPECT_FALSE(decodeRect(ok, dst.data(), w * 4));
}

TEST(FrameCodec, CursorRoundTripAndHostileInput) {
    CursorImage c;
    c.serial = 77;
    c.width = 24;
    c.height = 16;
    c.hotX = 3;
    c.hotY = 15;
    c.bgra = pixels(24, 16, 9, false);
    for (PixelEncoding enc : {PixelEncoding::Raw, PixelEncoding::Zlib}) {
        const std::string msg = encodeCursor(c, enc);
        ASSERT_FALSE(msg.empty());
        EXPECT_EQ(static_cast<std::uint8_t>(msg[2]), static_cast<std::uint8_t>(BinaryType::Cursor));
        auto back = parseCursor(payloadOf(msg));
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(back->serial, 77u);
        EXPECT_EQ(back->width, 24u);
        EXPECT_EQ(back->hotY, 15u);
        EXPECT_EQ(back->bgra, c.bgra);
    }
    CursorImage big = c;
    big.width = 300;
    big.bgra.resize(300 * 16 * 4);
    EXPECT_TRUE(encodeCursor(big, PixelEncoding::Raw).empty());  // over the cap: the agent sends nothing

    auto cursor = [](unsigned w, unsigned h, unsigned hx, unsigned hy, unsigned enc, const std::string& data) {
        std::string s;
        put32(s, 1);
        put16(s, w);
        put16(s, h);
        put16(s, hx);
        put16(s, hy);
        s.push_back(static_cast<char>(enc));
        s.append(3, '\0');
        put32(s, static_cast<unsigned>(data.size()));
        return s + data;
    };
    const std::string px(2 * 2 * 4, '\1');
    EXPECT_TRUE(parseCursor(bytes(cursor(2, 2, 1, 1, 0, px))));
    EXPECT_FALSE(parseCursor(bytes(cursor(2, 2, 2, 1, 0, px))));  // hotspot outside
    EXPECT_FALSE(parseCursor(bytes(cursor(0, 2, 0, 0, 0, px))));
    EXPECT_FALSE(parseCursor(bytes(cursor(2, 2, 0, 0, 0, px + "x"))));
    EXPECT_FALSE(parseCursor(bytes(cursor(2, 2, 0, 0, 3, px))));
    EXPECT_FALSE(parseCursor(bytes(cursor(2, 2, 0, 0, 0, px) + "x")));
    EXPECT_FALSE(parseCursor(bytes(cursor(2, 2, 0, 0, 0, px).substr(0, 10))));
    auto huge = parseCursor(bytes(cursor(257, 2, 0, 0, 1, "x")));
    ASSERT_FALSE(huge);
    EXPECT_EQ(huge.error().code, ErrorCode::ResourceExhausted);
}

TEST(StreamFramer, InterleavesLinesAndBinaryMessagesAtAnyChunking) {
    FrameEncoder e(PixelEncoding::Raw);
    const auto p = pixels(4, 4, 5, true);
    e.begin(9, 1, 4, 4, kFrameKeyframe);
    ASSERT_TRUE(e.addRect(Rect{0, 0, 4, 4}, p.data(), 16));
    const std::string frame = e.finish(true);
    std::string unknown;  // unknown binary type: delivered so the caller can skip it
    unknown += static_cast<char>(kBinaryMagic0);
    unknown += static_cast<char>(kBinaryMagic1);
    unknown += '\x63';
    unknown += '\0';
    put32(unknown, 3);
    unknown += "abc";
    const std::string stream = "{\"a\":1}\n" + frame + frame + "\r\n{\"b\":2}\r\n" + unknown + "\n\n{\"c\":3}\n";
    for (std::size_t chunk : {std::size_t{1}, std::size_t{3}, std::size_t{7}, stream.size()}) {
        StreamFramer f;
        f.enableBinary();
        std::vector<std::string> got;
        for (std::size_t off = 0; off < stream.size(); off += chunk) {
            ASSERT_TRUE(f.feed(std::string_view(stream).substr(off, chunk)));
            while (auto item = f.next()) {
                if (auto* line = std::get_if<std::string>(&*item))
                    got.push_back("L:" + *line);
                else {
                    const auto& b = std::get<BinaryMessage>(*item);
                    got.push_back("B" + std::to_string(b.type) + ":" + std::to_string(b.payload.size()));
                    if (b.type == 1) {
                        EXPECT_TRUE(parseWindowFrame(bytes(b.payload)));
                    }
                }
            }
        }
        const std::string fsz = std::to_string(frame.size() - kBinaryHeaderBytes);
        EXPECT_EQ(got, (std::vector<std::string>{"L:{\"a\":1}", "B1:" + fsz, "B1:" + fsz, "L:{\"b\":2}", "B99:3",
                                                 "L:{\"c\":3}"}))
            << "chunk " << chunk;
        EXPECT_FALSE(f.failed());
    }
}

TEST(StreamFramer, HostileStreamsFail) {
    auto header = [](unsigned magic1, unsigned reserved, unsigned len) {
        std::string s;
        s += static_cast<char>(kBinaryMagic0);
        s += static_cast<char>(magic1);
        s += '\1';
        s += static_cast<char>(reserved);
        put32(s, len);
        return s;
    };
    struct Case {
        const char* name;
        std::string data;
        bool binary;
        ErrorCode code;
    };
    const std::vector<Case> cases = {
        {"bad second magic byte", header('X', 0, 4) + "abcd", true, ErrorCode::ProtocolError},
        {"reserved byte set", header(kBinaryMagic1, 1, 4) + "abcd", true, ErrorCode::ProtocolError},
        {"length over cap", header(kBinaryMagic1, 0, 4097), true, ErrorCode::ResourceExhausted},
        {"length 4 GiB", header(kBinaryMagic1, 0, 0xffffffffu), true, ErrorCode::ResourceExhausted},
        {"line over cap", std::string(1025, 'x'), true, ErrorCode::ResourceExhausted},
        {"line over cap with newline", std::string(1025, 'x') + "\n", false, ErrorCode::ResourceExhausted},
    };
    for (const auto& c : cases) {
        StreamFramer f(1024, 4096);
        if (c.binary)
            f.enableBinary();
        ASSERT_TRUE(f.feed(c.data)) << c.name;
        EXPECT_FALSE(f.next()) << c.name;
        ASSERT_TRUE(f.failed()) << c.name;
        EXPECT_EQ(f.error().code, c.code) << c.name;
        EXPECT_FALSE(f.feed("{}\n")) << c.name;  // stays failed
    }
    // Before binary is negotiated a 0xF5 byte is just (invalid) text: it comes out as a line for the JSON parser to
    // reject.
    StreamFramer text(1024, 4096);
    ASSERT_TRUE(text.feed(header(kBinaryMagic1, 0, 0) + "\n"));
    auto item = text.next();
    ASSERT_TRUE(item);
    EXPECT_TRUE(std::holds_alternative<std::string>(*item));
    // A binary header is only recognised at a message boundary, never in the middle of a line.
    StreamFramer mid(1024, 4096);
    mid.enableBinary();
    ASSERT_TRUE(mid.feed("{\"x\":\"" + header(kBinaryMagic1, 0, 0) + "\"}\n"));
    item = mid.next();
    ASSERT_TRUE(item);
    EXPECT_TRUE(std::holds_alternative<std::string>(*item));
    // An incomplete binary message is simply not delivered (and costs at most its declared, capped size).
    StreamFramer partial(1024, 4096);
    partial.enableBinary();
    ASSERT_TRUE(partial.feed(header(kBinaryMagic1, 0, 100) + std::string(99, 'a')));
    EXPECT_FALSE(partial.next());
    EXPECT_FALSE(partial.failed());
    ASSERT_TRUE(partial.feed("a"));
    EXPECT_TRUE(partial.next());
}
