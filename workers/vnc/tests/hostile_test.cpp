// Hostile-server table tests (design §26.10, §39.7): every case must end in a clean
// failure (or be tolerated) and never crash, hang or allocate unboundedly. Every prefix
// of every stream is also fed to prove truncated messages are handled.
#include <gtest/gtest.h>

#include "test_support.h"

using namespace remotewm::rfb;
using namespace remotewm::rfb::test;
namespace enc = remotewm::rfb::encoding;

namespace {

struct Case {
    const char* name;
    Bytes stream;
    FailureKind expected;
    remotewm::rfb::SessionConfig cfg = {};
};

// ServerCutText carrying an extended clipboard message: negative length, then flags + payload.
Bytes extClip(std::uint32_t flags, const std::vector<std::uint8_t>& payload = {}) {
    Bytes b;
    b.u8(3).u8(0).u8(0).u8(0).u32(0u - static_cast<std::uint32_t>(4 + payload.size())).u32(flags).raw(payload);
    return b;
}
constexpr std::uint32_t kText = 1u << 0, kCaps = 1u << 24, kRequest = 1u << 25, kNotify = 1u << 27, kProvide = 1u << 28;
constexpr std::uint32_t kServerCaps = kCaps | kText | kRequest | kNotify | kProvide;

std::vector<std::uint8_t> zgarbage() {
    return {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x11, 0x22, 0x33};
}

std::vector<Case> runningCases() {
    std::vector<Case> c;
    auto add = [&](const char* n, Bytes b, FailureKind k) { c.push_back({n, std::move(b), k}); };
    const auto PV = FailureKind::ProtocolViolation;
    const auto LIM = FailureKind::LimitExceeded;
    add("unknown message type", Bytes().u8(200), PV);
    add("rect right of framebuffer", Bytes().update(1).rect(60, 0, 8, 8, enc::Raw), PV);
    add("rect below framebuffer", Bytes().update(1).rect(0, 60, 8, 8, enc::Raw), PV);
    add("rect 65535 wide", Bytes().update(1).rect(0, 0, 65535, 65535, enc::Raw), PV);
    add("rect u16 overflow origin", Bytes().update(1).rect(65535, 65535, 2, 2, enc::Hextile), PV);
    add("unknown encoding", Bytes().update(1).rect(0, 0, 1, 1, 12345), FailureKind::Unsupported);
    add("copyrect source outside", Bytes().update(1).rect(0, 0, 8, 8, enc::CopyRect).u16(60).u16(60), PV);
    add("rre too many subrects", Bytes().update(1).rect(0, 0, 2, 2, enc::RRE).u32(0xFFFFFFFFu).px(0), PV);
    add("rre subrect outside",
        Bytes().update(1).rect(0, 0, 4, 4, enc::RRE).u32(1).px(0).px(1).u16(3).u16(3).u16(2).u16(1), PV);
    add("rre subrect u16 overflow",
        Bytes().update(1).rect(0, 0, 4, 4, enc::RRE).u32(1).px(0).px(1).u16(65535).u16(0).u16(65535).u16(1), PV);
    add("hextile subrect outside tile",
        Bytes().update(1).rect(0, 0, 8, 8, enc::Hextile).u8(2 | 8).px(0).u8(1).u8(0x70).u8(0x10), PV);
    add("zrle corrupt zlib", Bytes().update(1).rect(0, 0, 8, 8, enc::ZRLE).u32(8).raw(zgarbage()), PV);
    add("zrle block too large", Bytes().update(1).rect(0, 0, 8, 8, enc::ZRLE).u32(0xFFFFFFFFu), LIM);
    add("zrle empty block", Bytes().update(1).rect(0, 0, 8, 8, enc::ZRLE).u32(0), PV);
    {
        ZStream z;
        add("zrle invalid subencoding", Bytes().update(1).rect(0, 0, 8, 8, enc::ZRLE).u32(0).raw({}), PV);
        const auto bad = z.deflateSync(Bytes().u8(17));
        add("zrle subencoding 17",
            Bytes().update(1).rect(0, 0, 8, 8, enc::ZRLE).u32(static_cast<std::uint32_t>(bad.size())).raw(bad), PV);
    }
    {
        ZStream z;
        const auto bad = z.deflateSync(Bytes().u8(129));
        add("zrle subencoding 129",
            Bytes().update(1).rect(0, 0, 8, 8, enc::ZRLE).u32(static_cast<std::uint32_t>(bad.size())).raw(bad), PV);
    }
    {
        ZStream z;
        const auto bad = z.deflateSync(Bytes().u8(128).cpx(1).u8(255).u8(255).u8(255));
        add("zrle run exceeds tile",
            Bytes().update(1).rect(0, 0, 8, 8, enc::ZRLE).u32(static_cast<std::uint32_t>(bad.size())).raw(bad), PV);
    }
    {
        ZStream z;
        const auto bad = z.deflateSync(Bytes().u8(130).cpx(1).cpx(2).u8(5));
        add("zrle palette index out of range",
            Bytes().update(1).rect(0, 0, 8, 8, enc::ZRLE).u32(static_cast<std::uint32_t>(bad.size())).raw(bad), PV);
    }
    {
        ZStream z;
        const auto bad = z.deflateSync(Bytes().u8(0).cpx(1));  // raw tile with far too little data
        add("zrle truncated tiles",
            Bytes().update(1).rect(0, 0, 64, 64, enc::ZRLE).u32(static_cast<std::uint32_t>(bad.size())).raw(bad), PV);
    }
    {
        ZStream z;  // decompression bomb: 8 MiB of zeros behind a tiny rectangle
        Bytes plain;
        plain.resize(8u << 20, 0);
        plain[0] = 1;
        const auto bomb = z.deflateSync(plain);
        add("zrle decompression bomb",
            Bytes().update(1).rect(0, 0, 4, 4, enc::ZRLE).u32(static_cast<std::uint32_t>(bomb.size())).raw(bomb), PV);
    }
    add("tight invalid control", Bytes().update(1).rect(0, 0, 4, 4, enc::Tight).u8(0xA0), PV);
    {
        remotewm::rfb::SessionConfig lossless;
        lossless.jpegQuality = -1;  // no quality level advertised: a JPEG rectangle is a server error
        c.push_back({"tight jpeg unadvertised", Bytes().update(1).rect(0, 0, 4, 4, enc::Tight).u8(0x90),
                     FailureKind::Unsupported, lossless});
        remotewm::rfb::SessionConfig explicitList;
        explicitList.encodings = {enc::Tight, enc::Raw};
        c.push_back({"tight jpeg with explicit lossless list", Bytes().update(1).rect(0, 0, 4, 4, enc::Tight).u8(0x90),
                     FailureKind::Unsupported, explicitList});
    }
    if (remotewm::rfb::jpegAvailable()) {
        add("tight jpeg garbage", Bytes().update(1).rect(0, 0, 4, 4, enc::Tight).u8(0x90).u8(8).raw(zgarbage()), PV);
        add("tight jpeg empty", Bytes().update(1).rect(0, 0, 4, 4, enc::Tight).u8(0x90).u8(0), PV);
        add("tight jpeg SOI only",
            Bytes().update(1).rect(0, 0, 4, 4, enc::Tight).u8(0x90).u8(4).u8(0xFF).u8(0xD8).u8(0xFF).u8(0xD9), PV);
    }
    add("ext clipboard shorter than its flags", Bytes().u8(3).u8(0).u8(0).u8(0).u32(0u - 2u).u8(0).u8(0), PV);
    add("ext clipboard caps without sizes", extClip(kServerCaps), PV);
    add("ext clipboard provide corrupt zlib",
        Bytes(extClip(kServerCaps, {0, 0, 0, 0})).raw(extClip(kProvide | kText, zgarbage())), PV);
    {
        ZStream z;  // announces 16 bytes of text, delivers 3
        const auto shortText = z.deflateSync(Bytes().u32(16).u8('a').u8('b').u8('c'));
        add("ext clipboard provide truncated text",
            Bytes(extClip(kServerCaps, {0, 0, 0, 0})).raw(extClip(kProvide | kText, shortText)), PV);
    }
    add("tight gradient", Bytes().update(1).rect(0, 0, 4, 4, enc::Tight).u8(0x40).u8(2), FailureKind::Unsupported);
    add("tight unknown filter", Bytes().update(1).rect(0, 0, 4, 4, enc::Tight).u8(0x40).u8(9), PV);
    add("tight empty rect", Bytes().update(1).rect(0, 0, 0, 4, enc::Tight).u8(0x00), PV);
    add("tight corrupt zlib", Bytes().update(1).rect(0, 0, 4, 4, enc::Tight).u8(0x00).u8(8).raw(zgarbage()), PV);
    add("tight palette index out of range",
        Bytes()
            .update(1)
            .rect(0, 0, 2, 2, enc::Tight)
            .u8(0x40)
            .u8(1)
            .u8(2)
            .tpx(1)
            .tpx(2)
            .tpx(3)
            .u8(0)
            .u8(1)
            .u8(7)
            .u8(0),
        PV);
    add("cursor too large", Bytes().update(1).rect(0, 0, 5000, 5000, enc::Cursor), LIM);
    add("desktopsize zero", Bytes().update(1).rect(0, 0, 0, 0, enc::DesktopSize), LIM);
    add("desktopsize huge", Bytes().update(1).rect(0, 0, 65535, 65535, enc::DesktopSize), LIM);
    add("extdesktopsize huge", Bytes().update(1).rect(0, 0, 40000, 2, enc::ExtendedDesktopSize).u8(0).u8(0).u8(0).u8(0),
        LIM);
    return c;
}

}  // namespace

TEST(Hostile, RunningStateTable) {
    for (auto& c : runningCases()) {
        SCOPED_TRACE(c.name);
        {
            Harness h(64, 64, PixelFormat::canonical(), c.cfg);
            auto st = h.feed(c.stream);
            ASSERT_FALSE(st.has_value());
            EXPECT_EQ(h.session.state(), SessionState::Failed);
            EXPECT_EQ(h.session.failure().kind, c.expected) << h.session.failure().error.message;
            // Once failed, further input is rejected and nothing is emitted.
            EXPECT_FALSE(h.feed(Bytes().u8(2)).has_value());
        }
        {
            Harness h(64, 64, PixelFormat::canonical(), c.cfg);  // byte-wise must reach the same verdict
            (void)h.feedByteWise(c.stream);
            EXPECT_EQ(h.session.failure().kind, c.expected);
        }
        const std::size_t prefixes = std::min<std::size_t>(c.stream.size(), 64);
        for (std::size_t n = 0; n < prefixes; ++n) {  // truncated streams: no crash, no premature success
            Harness h(64, 64, PixelFormat::canonical(), c.cfg);
            (void)h.feed(
                std::vector<std::uint8_t>(c.stream.begin(), c.stream.begin() + static_cast<std::ptrdiff_t>(n)));
            EXPECT_EQ(h.sink.snapshot().frames, 0u);
        }
    }
}

TEST(Hostile, SinkRefusingFramebufferFailsCleanly) {
    struct NullSink : IFrameSink {
        FrameBufferView resize(std::uint16_t, std::uint16_t) override { return {}; }
        void damage(const Rect&) override {}
        void frameComplete() override {}
    } sink;
    RecordingEvents ev;
    Session s({}, sink, ev);
    EXPECT_FALSE(s.debugForceRunning(8, 8, PixelFormat::canonical(), {}).has_value());
    EXPECT_EQ(s.failure().kind, FailureKind::LimitExceeded);
}

namespace {
struct HsCase {
    const char* name;
    Bytes stream;
    FailureKind expected;
    remotewm::ErrorCode code;
};
Bytes serverInit(unsigned w, unsigned h, std::uint32_t nameLen) {
    Bytes b;
    b.str("RFB 003.008\n").u8(1).u8(1).u32(0);
    b.u16(w).u16(h);
    std::uint8_t pf[16];
    PixelFormat::canonical().serialize(pf);
    b.raw({pf, pf + 16});
    b.u32(nameLen);
    return b;
}
}  // namespace

TEST(Hostile, HandshakeTable) {
    using remotewm::ErrorCode;
    std::vector<HsCase> cases;
    cases.push_back(
        {"not rfb", Bytes().str("SSH-2.0-Open"), FailureKind::UnsupportedVersion, ErrorCode::ProtocolError});
    cases.push_back(
        {"version 2.x", Bytes().str("RFB 002.000\n"), FailureKind::UnsupportedVersion, ErrorCode::Unsupported});
    cases.push_back({"version garbage digits", Bytes().str("RFB 0x3.008\n"), FailureKind::UnsupportedVersion,
                     ErrorCode::ProtocolError});
    cases.push_back({"zero types with reason", Bytes().str("RFB 003.008\n").u8(0).u32(4).str("nope"),
                     FailureKind::ServerRefused, ErrorCode::Unavailable});
    cases.push_back({"zero types huge reason", Bytes().str("RFB 003.008\n").u8(0).u32(0xFFFFFFFFu),
                     FailureKind::ServerRefused, ErrorCode::Unavailable});
    cases.push_back({"unknown security only (Apple SRP 36 included)", Bytes().str("RFB 003.008\n").u8(2).u8(99).u8(36),
                     FailureKind::UnsupportedSecurity, ErrorCode::Unsupported});
    cases.push_back({"3.3 unknown security", Bytes().str("RFB 003.003\n").u32(77), FailureKind::UnsupportedSecurity,
                     ErrorCode::Unsupported});
    cases.push_back({"security result failed", Bytes().str("RFB 003.008\n").u8(1).u8(1).u32(1).u32(3).str("bad"),
                     FailureKind::AuthenticationFailed, ErrorCode::Unauthenticated});
    cases.push_back(
        {"huge dimensions", serverInit(65535, 65535, 0), FailureKind::LimitExceeded, ErrorCode::ResourceExhausted});
    cases.push_back({"zero dimensions", serverInit(0, 0, 0), FailureKind::LimitExceeded, ErrorCode::ResourceExhausted});
    cases.push_back(
        {"huge name", serverInit(64, 64, 0x7FFFFFFFu), FailureKind::LimitExceeded, ErrorCode::ResourceExhausted});
    cases.push_back({"vencrypt bad version", Bytes().str("RFB 003.008\n").u8(1).u8(19).u8(9).u8(9),
                     FailureKind::UnsupportedSecurity, ErrorCode::Unsupported});
    cases.push_back({"vencrypt no subtypes", Bytes().str("RFB 003.008\n").u8(1).u8(19).u8(0).u8(2).u8(0).u8(0),
                     FailureKind::ProtocolViolation, ErrorCode::ProtocolError});
    cases.push_back({"vencrypt unknown subtypes",
                     Bytes().str("RFB 003.008\n").u8(1).u8(19).u8(0).u8(2).u8(0).u8(1).u32(9999),
                     FailureKind::UnsupportedSecurity, ErrorCode::Unsupported});
    cases.push_back({"vencrypt plaintext before tls",
                     Bytes().str("RFB 003.008\n").u8(1).u8(19).u8(0).u8(2).u8(0).u8(1).u32(260).u8(1).u8(0x16),
                     FailureKind::ProtocolViolation, ErrorCode::ProtocolError});
    for (auto& c : cases) {
        SCOPED_TRACE(c.name);
        for (int bytewise = 0; bytewise < 2; ++bytewise) {
            MemoryFrameSink sink;
            RecordingEvents ev;
            SessionConfig cfg;
            cfg.policy.allowNone = true;
            cfg.policy.allowNoAuthOverTls = true;
            Session s(cfg, sink, ev);
            s.start({}, /*loopback*/ true);
            if (bytewise) {
                for (std::uint8_t b : c.stream)
                    if (!s.feed({&b, 1}, {}))
                        break;
            } else {
                (void)s.feed(c.stream, {});
            }
            EXPECT_EQ(s.state(), SessionState::Failed);
            EXPECT_EQ(s.failure().kind, c.expected) << s.failure().error.message;
            EXPECT_EQ(s.failure().error.code, c.code);
            EXPECT_EQ(ev.lastFailure.kind, c.expected);
        }
    }
}

TEST(Hostile, HandshakeTimeout) {
    MemoryFrameSink sink;
    RecordingEvents ev;
    SessionConfig cfg;
    cfg.handshakeTimeout = std::chrono::milliseconds(500);
    Session s(cfg, sink, ev);
    Session::Clock::time_point t0{};
    s.start(t0, true);
    EXPECT_TRUE(s.tick(t0 + std::chrono::milliseconds(400)).has_value());
    ASSERT_TRUE(s.nextDeadline().has_value());
    EXPECT_FALSE(s.tick(t0 + std::chrono::milliseconds(600)).has_value());
    EXPECT_EQ(s.failure().kind, FailureKind::Timeout);
    EXPECT_EQ(s.failure().error.code, remotewm::ErrorCode::Timeout);
}
