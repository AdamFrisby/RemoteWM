// Per-decoder unit tests with handcrafted byte streams (RFC 6143 §7.6-7.8, rfbproto Tight).
#include <gtest/gtest.h>

#include "test_support.h"

using namespace rws::rfb;
using namespace rws::rfb::test;
namespace enc = rws::rfb::encoding;

namespace {

// Feed a stream whole and byte-by-byte; both must give the same framebuffer.
MemoryFrameSink::Snapshot decodeBoth(const Bytes& stream, unsigned w = 8, unsigned h = 8, PixelFormat pf = PixelFormat::canonical()) {
    Harness whole(w, h, pf), bytewise(w, h, pf);
    auto st = whole.feed(stream);
    EXPECT_TRUE(st.has_value()) << (st ? "" : st.error().message);
    auto st2 = bytewise.feedByteWise(stream);
    EXPECT_TRUE(st2.has_value()) << (st2 ? "" : st2.error().message);
    const auto a = whole.sink.snapshot(), b = bytewise.sink.snapshot();
    EXPECT_EQ(a.pixels, b.pixels);
    EXPECT_EQ(a.frames, b.frames);
    EXPECT_GE(a.frames, 1u);
    return a;
}

}  // namespace

TEST(Decoder, Raw) {
    Bytes s;
    s.update(1).rect(1, 2, 2, 2, enc::Raw).px(0x112233).px(0x445566).px(0x778899).px(0xAABBCC);
    const auto f = decodeBoth(s);
    EXPECT_EQ(f.at(1, 2), A | 0x112233u);
    EXPECT_EQ(f.at(2, 2), A | 0x445566u);
    EXPECT_EQ(f.at(1, 3), A | 0x778899u);
    EXPECT_EQ(f.at(2, 3), A | 0xAABBCCu);
    EXPECT_EQ(f.at(0, 0), A);
    EXPECT_EQ(f.damageRects, 1u);
}

TEST(Decoder, RawRgb565BigEndianAndBgr233) {
    Bytes s;
    s.update(1).rect(0, 0, 3, 1, enc::Raw).u16(0xF800).u16(0x07E0).u16(0x001F);
    auto f = decodeBoth(s, 4, 4, PixelFormat::rgb565(true));
    EXPECT_EQ(f.at(0, 0), A | 0xFF0000u);
    EXPECT_EQ(f.at(1, 0), A | 0x00FF00u);
    EXPECT_EQ(f.at(2, 0), A | 0x0000FFu);
    Bytes le;
    le.update(1).rect(0, 0, 1, 1, enc::Raw).u8(0x00).u8(0xF8);  // 0xF800 little-endian
    EXPECT_EQ(decodeBoth(le, 4, 4, PixelFormat::rgb565(false)).at(0, 0), A | 0xFF0000u);
    Bytes b;
    b.update(1).rect(0, 0, 3, 1, enc::Raw).u8(0x07).u8(0x38).u8(0xC0);
    f = decodeBoth(b, 4, 4, PixelFormat::bgr233());
    EXPECT_EQ(f.at(0, 0), A | 0xFF0000u);
    EXPECT_EQ(f.at(1, 0), A | 0x00FF00u);
    EXPECT_EQ(f.at(2, 0), A | 0x0000FFu);
}

TEST(Decoder, ColourMap8bpp) {
    PixelFormat pf;
    pf.bitsPerPixel = 8;
    pf.depth = 8;
    pf.trueColour = false;
    Bytes s;
    s.u8(1).u8(0).u16(5).u16(2).u16(0xFFFF).u16(0).u16(0).u16(0x1200).u16(0x3400).u16(0x5600);  // entries 5,6
    s.update(1).rect(0, 0, 2, 1, enc::Raw).u8(5).u8(6);
    const auto f = decodeBoth(s, 4, 4, pf);
    EXPECT_EQ(f.at(0, 0), A | 0xFF0000u);
    EXPECT_EQ(f.at(1, 0), A | 0x123456u);
}

TEST(Decoder, CopyRectIncludingOverlap) {
    Bytes s;
    s.update(1).rect(0, 0, 4, 1, enc::Raw).px(1).px(2).px(3).px(4);
    s.update(1).rect(4, 4, 2, 1, enc::CopyRect).u16(1).u16(0);
    s.update(1).rect(1, 0, 3, 1, enc::CopyRect).u16(0).u16(0);  // overlapping shift right
    const auto f = decodeBoth(s);
    EXPECT_EQ(f.at(4, 4), A | 2u);
    EXPECT_EQ(f.at(5, 4), A | 3u);
    EXPECT_EQ(f.at(0, 0), A | 1u);
    EXPECT_EQ(f.at(1, 0), A | 1u);
    EXPECT_EQ(f.at(2, 0), A | 2u);
    EXPECT_EQ(f.at(3, 0), A | 3u);
}

TEST(Decoder, Rre) {
    Bytes s;
    s.update(1).rect(1, 1, 4, 4, enc::RRE).u32(2).px(0x101010);
    s.px(0xFF0000).u16(0).u16(0).u16(2).u16(1);
    s.px(0x00FF00).u16(3).u16(3).u16(1).u16(1);
    const auto f = decodeBoth(s);
    EXPECT_EQ(f.at(1, 1), A | 0xFF0000u);
    EXPECT_EQ(f.at(2, 1), A | 0xFF0000u);
    EXPECT_EQ(f.at(3, 1), A | 0x101010u);
    EXPECT_EQ(f.at(4, 4), A | 0x00FF00u);
    EXPECT_EQ(f.at(0, 0), A);
}

TEST(Decoder, HextileAllSubencodings) {
    // 40x16 rect = tiles of width 16,16,8.
    Bytes s;
    s.update(1).rect(0, 0, 40, 16, enc::Hextile);
    // tile 0: bg+fg specified, two monochrome sub-rects
    s.u8(2 | 4 | 8).px(0x000011).px(0xEEEEEE).u8(2);
    s.u8(0x00).u8(0x10);  // (0,0) 2x1
    s.u8(0xFF).u8(0x00);  // (15,15) 1x1
    // tile 1: nothing specified -> solid carried background
    s.u8(0);
    // tile 2 (8 wide): coloured sub-rects on carried bg
    s.u8(8 | 16).u8(1).px(0xABCDEF).u8(0x12).u8(0x21);  // (1,2) 3x2
    const auto f = decodeBoth(s, 40, 16);
    EXPECT_EQ(f.at(0, 0), A | 0xEEEEEEu);
    EXPECT_EQ(f.at(1, 0), A | 0xEEEEEEu);
    EXPECT_EQ(f.at(2, 0), A | 0x000011u);
    EXPECT_EQ(f.at(15, 15), A | 0xEEEEEEu);
    EXPECT_EQ(f.at(20, 5), A | 0x000011u);
    EXPECT_EQ(f.at(33, 2), A | 0xABCDEFu);
    EXPECT_EQ(f.at(35, 3), A | 0xABCDEFu);
    EXPECT_EQ(f.at(36, 3), A | 0x000011u);
    EXPECT_EQ(f.at(32, 2), A | 0x000011u);

    Bytes r;  // raw tile then a foreground-only tile reusing colours
    r.update(1).rect(0, 0, 2, 2, enc::Hextile).u8(1).px(1).px(2).px(3).px(4);
    const auto g = decodeBoth(r);
    EXPECT_EQ(g.at(1, 1), A | 4u);
}

TEST(Decoder, ZrleSubencodingsAndStreamPersistence) {
    Bytes t1;  // 4x2 rect, raw tile
    t1.u8(0);
    for (unsigned i = 0; i < 8; ++i) t1.cpx(0x010000u * (i + 1));
    Bytes t2;  // solid
    t2.u8(1).cpx(0x00FF00);
    Bytes t3;  // packed palette of 2, 4x2: rows 1010 / 0101
    t3.u8(2).cpx(0x111111).cpx(0x222222).u8(0xA0).u8(0x50);
    Bytes t4;  // plain RLE: 5 x red, 3 x blue
    t4.u8(128).cpx(0xFF0000).u8(4).cpx(0x0000FF).u8(2);
    Bytes t5;  // palette RLE with 3 colours: idx0 run 6, idx2 single, idx1 single
    t5.u8(131).cpx(0xAAAAAA).cpx(0xBBBBBB).cpx(0xCCCCCC).u8(0x80).u8(5).u8(2).u8(1);
    Bytes t6;  // packed palette of 3 (2 bits/pixel), 4x2
    t6.u8(3).cpx(0x1).cpx(0x2).cpx(0x3).u8(0b00011000).u8(0b10010000);

    ZStream z2;
    Bytes s2;
    unsigned y = 0;
    for (const Bytes* t : {&t1, &t2, &t3, &t4, &t5, &t6}) {
        const auto zd = z2.deflateSync(*t);
        s2.update(1).rect(0, y, 4, 2, enc::ZRLE).u32(static_cast<std::uint32_t>(zd.size())).raw(zd);
        y += 2;
    }
    const auto f = decodeBoth(s2, 8, 12);
    EXPECT_EQ(f.at(0, 0), A | 0x010000u);
    EXPECT_EQ(f.at(3, 1), A | 0x080000u);
    EXPECT_EQ(f.at(2, 3), A | 0x00FF00u);
    EXPECT_EQ(f.at(0, 4), A | 0x222222u);
    EXPECT_EQ(f.at(1, 4), A | 0x111111u);
    EXPECT_EQ(f.at(0, 5), A | 0x111111u);
    EXPECT_EQ(f.at(3, 5), A | 0x222222u);
    EXPECT_EQ(f.at(0, 6), A | 0xFF0000u);
    EXPECT_EQ(f.at(0, 7), A | 0xFF0000u);
    EXPECT_EQ(f.at(1, 7), A | 0x0000FFu);
    EXPECT_EQ(f.at(3, 7), A | 0x0000FFu);
    EXPECT_EQ(f.at(0, 8), A | 0xAAAAAAu);
    EXPECT_EQ(f.at(1, 9), A | 0xAAAAAAu);
    EXPECT_EQ(f.at(2, 9), A | 0xCCCCCCu);
    EXPECT_EQ(f.at(3, 9), A | 0xBBBBBBu);
    EXPECT_EQ(f.at(0, 10), A | 0x1u);
    EXPECT_EQ(f.at(1, 10), A | 0x2u);
    EXPECT_EQ(f.at(2, 10), A | 0x3u);
    EXPECT_EQ(f.at(3, 10), A | 0x1u);
    EXPECT_EQ(f.at(0, 11), A | 0x3u);
    EXPECT_EQ(f.at(1, 11), A | 0x2u);
}

TEST(Decoder, ZrleMultiTileLongRuns) {
    ZStream z;
    Bytes t;  // 70x66 => tiles 64x64, 6x64, 64x2, 6x2
    t.u8(128).cpx(0x123456).u8(255).u8(255).u8(255).u8(255).u8(255).u8(255).u8(255).u8(255).u8(255).u8(255).u8(255).u8(255).u8(255)
        .u8(255).u8(255).u8(255).u8(15);  // run = 1 + 16*255 + 15 = 4096
    t.u8(1).cpx(0x0A0B0C);
    t.u8(1).cpx(0x0D0E0F);
    t.u8(0);
    for (unsigned i = 0; i < 12; ++i) t.cpx(i);
    const auto zd = z.deflateSync(t);
    Bytes s;
    s.update(1).rect(1, 1, 70, 66, enc::ZRLE).u32(static_cast<std::uint32_t>(zd.size())).raw(zd);
    const auto f = decodeBoth(s, 80, 70);
    EXPECT_EQ(f.at(1, 1), A | 0x123456u);
    EXPECT_EQ(f.at(64, 64), A | 0x123456u);
    EXPECT_EQ(f.at(65, 1), A | 0x0A0B0Cu);
    EXPECT_EQ(f.at(1, 65), A | 0x0D0E0Fu);
    EXPECT_EQ(f.at(65, 65), A | 0u);
    EXPECT_EQ(f.at(70, 66), A | 11u);
    EXPECT_EQ(f.at(0, 0), A);
}

TEST(Decoder, TightFillBasicPaletteAndStreams) {
    ZStream z0, z1;
    Bytes s;
    // fill
    s.update(1).rect(0, 0, 8, 2, enc::Tight).u8(0x80).tpx(0x336699);
    // basic copy, < 12 bytes => uncompressed (2x1 = 6 bytes)
    s.update(1).rect(0, 2, 2, 1, enc::Tight).u8(0x00).tpx(0xFF0000).tpx(0x00FF00);
    // basic copy compressed on stream 0 (4x2 = 24 bytes)
    Bytes d;
    for (unsigned i = 0; i < 8; ++i) d.tpx(0x000100u * (i + 1));
    auto zd = z0.deflateSync(d);
    s.update(1).rect(0, 3, 4, 2, enc::Tight).u8(0x00).u8(static_cast<unsigned>(zd.size())).raw(zd);
    // again on the same stream (persistence)
    zd = z0.deflateSync(d);
    s.update(1).rect(4, 3, 4, 2, enc::Tight).u8(0x00).u8(static_cast<unsigned>(zd.size())).raw(zd);
    // palette filter, 2 colours, 8x2 -> 2 bytes, uncompressed, explicit filter on stream 1
    s.update(1).rect(0, 5, 8, 2, enc::Tight).u8(0x50).u8(1).u8(1).tpx(0x000001).tpx(0x000002).u8(0xF0).u8(0x0F);
    // palette filter, 3 colours, 8x2 = 16 index bytes, compressed on stream 1
    Bytes idx;
    for (unsigned i = 0; i < 16; ++i) idx.u8(i % 3);
    zd = z1.deflateSync(idx);
    s.update(1).rect(0, 7, 8, 2, enc::Tight).u8(0x50).u8(1).u8(2).tpx(0xA0).tpx(0xB0).tpx(0xC0).u8(static_cast<unsigned>(zd.size())).raw(zd);
    // stream 0 reset flag followed by a fresh zlib stream
    ZStream fresh;
    zd = fresh.deflateSync(d);
    s.update(1).rect(0, 9, 4, 2, enc::Tight).u8(0x01).u8(static_cast<unsigned>(zd.size())).raw(zd);
    const auto f = decodeBoth(s, 8, 12);
    EXPECT_EQ(f.at(7, 1), A | 0x336699u);
    EXPECT_EQ(f.at(0, 2), A | 0xFF0000u);
    EXPECT_EQ(f.at(1, 2), A | 0x00FF00u);
    EXPECT_EQ(f.at(0, 3), A | 0x000100u);
    EXPECT_EQ(f.at(3, 4), A | 0x000800u);
    EXPECT_EQ(f.at(7, 4), A | 0x000800u);
    EXPECT_EQ(f.at(0, 5), A | 2u);
    EXPECT_EQ(f.at(4, 5), A | 1u);
    EXPECT_EQ(f.at(0, 6), A | 1u);
    EXPECT_EQ(f.at(7, 6), A | 2u);
    EXPECT_EQ(f.at(0, 7), A | 0xA0u);
    EXPECT_EQ(f.at(1, 7), A | 0xB0u);
    EXPECT_EQ(f.at(2, 7), A | 0xC0u);
    EXPECT_EQ(f.at(0, 8), A | 0xC0u);  // index 8 % 3 == 2
    EXPECT_EQ(f.at(3, 10), A | 0x000800u);
}

TEST(Decoder, TightThreeByteCompactLength) {
    ZStream z;
    Bytes d;
    std::uint32_t v = 12345;
    for (unsigned i = 0; i < 100 * 80; ++i) {  // incompressible noise => > 16383 bytes compressed
        v = v * 1664525u + 1013904223u;
        d.tpx(v >> 8);
    }
    const auto zd = z.deflateSync(d);
    ASSERT_GT(zd.size(), 16384u);
    Bytes s;
    s.update(1).rect(0, 0, 100, 80, enc::Tight).u8(0x00);
    s.u8((zd.size() & 0x7F) | 0x80).u8(((zd.size() >> 7) & 0x7F) | 0x80).u8(static_cast<unsigned>(zd.size() >> 14)).raw(zd);
    Harness h(100, 80);
    ASSERT_TRUE(h.feed(s).has_value());
    v = 12345 * 1664525u + 1013904223u;
    EXPECT_EQ(h.at(0, 0), A | ((v >> 8) & 0xFFFFFFu));
}

TEST(Decoder, PseudoEncodingsCursorDesktopSizeLastRect) {
    Harness h(8, 8);
    Bytes s;
    s.update(0xFFFF);  // LastRect-terminated update
    s.rect(1, 2, 2, 2, enc::Cursor).px(0xFFFFFF).px(0x000000).px(0x111111).px(0x222222).u8(0x80).u8(0x40);
    s.rect(0, 0, 16, 12, enc::DesktopSize);
    s.rect(15, 11, 1, 1, enc::Raw).px(0x00ABCD);
    s.rect(0, 0, 0, 0, enc::LastRect);
    ASSERT_TRUE(h.feedByteWise(s).has_value());
    const auto f = h.sink.snapshot();
    EXPECT_EQ(f.width, 16);
    EXPECT_EQ(f.height, 12);
    EXPECT_EQ(f.at(15, 11), A | 0x00ABCDu);
    EXPECT_EQ(f.frames, 1u);
    EXPECT_EQ(f.cursor.width, 2);
    EXPECT_EQ(f.cursor.hotspotX, 1);
    EXPECT_EQ(f.cursor.hotspotY, 2);
    ASSERT_EQ(f.cursor.pixels.size(), 4u);
    EXPECT_EQ(f.cursor.pixels[0], 0xFFFFFFFFu);       // opaque
    EXPECT_EQ(f.cursor.pixels[1], 0x00000000u);       // transparent
    EXPECT_EQ(f.cursor.pixels[2], 0x00111111u);       // transparent
    EXPECT_EQ(f.cursor.pixels[3], 0xFF222222u);       // opaque
    EXPECT_TRUE(h.session.capabilities().remoteCursor);
    EXPECT_EQ(h.session.capabilities().width, 16);
}

TEST(Decoder, ExtendedDesktopSizeAndSetDesktopSize) {
    Harness h(8, 8);
    EXPECT_FALSE(h.session.capabilities().resize);
    EXPECT_EQ(h.session.requestDesktopSize(32, 16).error().code, rws::ErrorCode::Unsupported);
    Bytes s;
    s.update(1).rect(0, 0, 8, 8, enc::ExtendedDesktopSize).u8(1).u8(0).u8(0).u8(0).u32(77).u16(0).u16(0).u16(8).u16(8).u32(0);
    ASSERT_TRUE(h.feed(s).has_value());
    EXPECT_TRUE(h.session.capabilities().resize);
    h.session.output().clear();
    ASSERT_TRUE(h.session.requestDesktopSize(32, 16).has_value());
    const Bytes expected = Bytes().u8(251).u8(0).u16(32).u16(16).u8(1).u8(0).u32(77).u16(0).u16(0).u16(32).u16(16).u32(0);
    EXPECT_EQ(h.session.output(), static_cast<const std::vector<std::uint8_t>&>(expected));
    // server refuses (reason 1 = client, status 1 = prohibited): geometry unchanged, failure reported
    Bytes refuse;
    refuse.update(1).rect(1, 1, 32, 16, enc::ExtendedDesktopSize).u8(0).u8(0).u8(0).u8(0);
    ASSERT_TRUE(h.feed(refuse).has_value());
    EXPECT_EQ(h.session.capabilities().width, 8);
    ASSERT_EQ(h.events.resizeResults.size(), 1u);
    EXPECT_FALSE(h.events.resizeResults[0].first);
    // server accepts a later request
    ASSERT_TRUE(h.session.requestDesktopSize(32, 16).has_value());
    Bytes ok;
    ok.update(1).rect(1, 0, 32, 16, enc::ExtendedDesktopSize).u8(1).u8(0).u8(0).u8(0).u32(77).u16(0).u16(0).u16(32).u16(16).u32(0);
    ASSERT_TRUE(h.feed(ok).has_value());
    EXPECT_EQ(h.session.capabilities().width, 32);
    EXPECT_EQ(h.sink.snapshot().resizes, 2u);
    ASSERT_EQ(h.events.resizeResults.size(), 2u);
    EXPECT_TRUE(h.events.resizeResults[1].first);
}

TEST(Decoder, BellAndCutTextLatin1ToUtf8) {
    Harness h;
    Bytes s;
    s.u8(2);
    s.u8(3).u8(0).u8(0).u8(0).u32(4).u8('n').u8('a').u8(0xEF).u8('f');  // "naïf" in Latin-1
    ASSERT_TRUE(h.feedByteWise(s).has_value());
    const auto f = h.sink.snapshot();
    EXPECT_EQ(f.bells, 1u);
    EXPECT_EQ(f.cutText, "na\xC3\xAF" "f");
}

TEST(Decoder, OversizedCutTextIsSkippedNotBuffered) {
    rws::rfb::SessionConfig cfg;
    cfg.limits.maxCutTextLength = 16;
    Harness h(8, 8, PixelFormat::canonical(), cfg);
    Bytes s;
    s.u8(3).u8(0).u8(0).u8(0).u32(1000);
    for (int i = 0; i < 1000; ++i) s.u8('x');
    s.u8(2);  // bell after the skipped text proves we stayed in sync
    ASSERT_TRUE(h.feed(s).has_value());
    EXPECT_EQ(h.sink.snapshot().cutText, "");
    EXPECT_EQ(h.sink.snapshot().bells, 1u);
}
