// Sans-IO handshake, security policy, scheduling and input tests.
#include <gtest/gtest.h>

#include <cstring>

#include "remotewm/rfb/des.h"
#include "test_support.h"

using namespace remotewm::rfb;
using namespace remotewm::rfb::test;
using ms = std::chrono::milliseconds;

namespace {

struct Hs {
    MemoryFrameSink sink;
    RecordingEvents ev;
    Session s;
    Session::Clock::time_point now{};
    Hs(SessionConfig cfg, bool loopback) : s(cfg, sink, ev) { s.start(now, loopback); }
    Bytes take() {
        Bytes b;
        b.raw(s.output());
        s.output().clear();
        return b;
    }
    bool feed(const Bytes& b) { return s.feed(b, now).has_value(); }
};

Bytes serverInitTail(unsigned w, unsigned h, const std::string& name, PixelFormat pf = PixelFormat::canonical()) {
    Bytes b;
    b.u16(w).u16(h);
    std::uint8_t raw[16];
    pf.serialize(raw);
    b.raw({raw, raw + 16});
    b.u32(static_cast<std::uint32_t>(name.size())).str(name);
    return b;
}

unsigned countRequests(const std::vector<std::uint8_t>& out, int incremental = -1) {
    // Output here consists only of 10-byte FramebufferUpdateRequests.
    unsigned n = 0;
    for (std::size_t i = 0; i + 10 <= out.size(); i += 10)
        if (out[i] == 3 && (incremental < 0 || out[i + 1] == incremental))
            ++n;
    return n;
}

}  // namespace

TEST(Handshake, Rfb38NoneOnLoopbackWithExplicitPolicy) {
    SessionConfig cfg;
    cfg.policy.allowNone = true;
    Hs h(cfg, true);
    ASSERT_TRUE(h.feed(Bytes().str("RFB 003.008\n")));
    EXPECT_EQ(h.take(), Bytes().str("RFB 003.008\n"));
    ASSERT_TRUE(h.feed(Bytes().u8(2).u8(2).u8(1)));
    // VNC auth is preferred over None when both are offered and permitted.
    EXPECT_EQ(h.take(), Bytes().u8(2));
    Bytes challenge;
    for (int i = 0; i < 16; ++i)
        challenge.u8(i);
    h.ev.password = "secret";
    ASSERT_TRUE(h.feed(challenge));
    std::uint8_t expected[16];
    vncAuthResponse({reinterpret_cast<const std::uint8_t*>("secret"), 6}, challenge.data(), expected);
    const Bytes resp = h.take();
    ASSERT_EQ(resp.size(), 16u);
    EXPECT_EQ(0, std::memcmp(resp.data(), expected, 16));
    EXPECT_EQ(h.ev.credentialRequests, 1);
    ASSERT_TRUE(h.feed(Bytes().u32(0)));
    EXPECT_EQ(h.take(), Bytes().u8(1));  // ClientInit shared
    ASSERT_TRUE(h.feed(serverInitTail(32, 16, "d\xC3\xA9sk")));
    EXPECT_EQ(h.s.state(), SessionState::Running);
    const Bytes init = h.take();
    // SetPixelFormat(20) + SetEncodings(4+4n) + FramebufferUpdateRequest(10, non-incremental)
    const std::size_t n = defaultEncodings().size() + (jpegAvailable() ? 1 : 0);  // + JPEG quality level
    ASSERT_EQ(init.size(), 20 + 4 + 4 * n + 10);
    {
        // The JPEG quality level is advertised exactly when the engine can decode JPEG; the extended
        // clipboard pseudo-encoding always.
        std::vector<std::int32_t> sent;
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t o = 24 + 4 * i;
            sent.push_back(static_cast<std::int32_t>((static_cast<std::uint32_t>(init[o]) << 24) | (init[o + 1] << 16) |
                                                     (init[o + 2] << 8) | init[o + 3]));
        }
        EXPECT_EQ(std::count(sent.begin(), sent.end(), encoding::JpegQualityLevel0 + 8), jpegAvailable() ? 1 : 0);
        EXPECT_EQ(std::count(sent.begin(), sent.end(), encoding::ExtendedClipboard), 1);
        EXPECT_EQ(h.s.capabilities().jpegQualityLevel, jpegAvailable() ? 8 : -1);
        EXPECT_FALSE(h.s.capabilities().clipboardUtf8);  // advertised, not yet negotiated
    }
    EXPECT_EQ(init[0], 0);
    EXPECT_EQ(init[4], 32);
    EXPECT_EQ(init[20], 2);
    EXPECT_EQ(init[20 + 4 + 4 * n], 3);
    EXPECT_EQ(init[20 + 4 + 4 * n + 1], 0);
    const auto caps = h.s.capabilities();
    EXPECT_EQ(caps.protocolMinor, 8);
    EXPECT_EQ(caps.security, SecurityScheme::VncAuth);
    EXPECT_TRUE(caps.legacyPasswordAuth);
    EXPECT_FALSE(caps.encrypted);
    EXPECT_FALSE(caps.audio);
    EXPECT_FALSE(caps.files);
    EXPECT_FALSE(caps.resize);
    EXPECT_FALSE(caps.remoteCursor);
    EXPECT_EQ(caps.desktopName, "d\xC3\xA9sk");
    EXPECT_EQ(caps.width, 32);
    EXPECT_EQ(h.sink.snapshot().name, "d\xC3\xA9sk");
}

TEST(Handshake, Rfb33And37Flows) {
    SessionConfig cfg;
    cfg.policy.allowNone = true;
    {
        Hs h(cfg, true);  // 3.3: server dictates the type, no SecurityResult for None
        ASSERT_TRUE(h.feed(Bytes().str("RFB 003.003\n").u32(1)));
        EXPECT_EQ(h.take(), Bytes().str("RFB 003.003\n").u8(1));
        ASSERT_TRUE(h.feed(serverInitTail(8, 8, "x")));
        EXPECT_EQ(h.s.state(), SessionState::Running);
        EXPECT_EQ(h.s.capabilities().protocolMinor, 3);
    }
    {
        Hs h(cfg, true);  // 3.7: type list, no SecurityResult for None
        ASSERT_TRUE(h.feed(Bytes().str("RFB 003.007\n").u8(1).u8(1)));
        EXPECT_EQ(h.take(), Bytes().str("RFB 003.007\n").u8(1).u8(1));
        ASSERT_TRUE(h.feed(serverInitTail(8, 8, "x")));
        EXPECT_EQ(h.s.state(), SessionState::Running);
    }
    {
        Hs h(cfg, true);  // 3.3 auth failure has no reason string
        h.ev.password = "pw";
        Bytes b;
        b.str("RFB 003.003\n").u32(2);
        for (int i = 0; i < 16; ++i)
            b.u8(0);
        b.u32(1);
        EXPECT_FALSE(h.feed(b));
        EXPECT_EQ(h.s.failure().kind, FailureKind::AuthenticationFailed);
    }
    {
        Hs h(cfg, true);  // unusual but compatible versions
        ASSERT_TRUE(h.feed(Bytes().str("RFB 003.889\n")));
        EXPECT_EQ(h.take(), Bytes().str("RFB 003.008\n"));
    }
    {
        Hs h(cfg, true);
        ASSERT_TRUE(h.feed(Bytes().str("RFB 003.005\n")));
        EXPECT_EQ(h.take(), Bytes().str("RFB 003.003\n"));
    }
}

TEST(SecurityPolicy, PlainVncOverNonLoopbackIsRefusedUnlessTrustedTunnel) {
    {
        Hs h({}, /*loopback*/ false);
        EXPECT_FALSE(h.feed(Bytes().str("RFB 003.008\n").u8(1).u8(2)));
        EXPECT_EQ(h.s.failure().kind, FailureKind::InsecureTransportRefused);
        EXPECT_EQ(h.s.failure().error.code, remotewm::ErrorCode::PermissionDenied);
        EXPECT_EQ(h.ev.credentialRequests, 0);  // password never requested
        const Bytes out = h.take();
        EXPECT_EQ(out.size(), 12u);  // only the version reply was sent; no type selection
    }
    {
        SessionConfig cfg;
        cfg.policy.trustedTunnel = true;
        Hs h(cfg, false);
        ASSERT_TRUE(h.feed(Bytes().str("RFB 003.008\n").u8(1).u8(2)));
        EXPECT_EQ(h.s.state(), SessionState::Authenticating);
    }
    {
        Hs h({}, false);  // 3.3 path enforces the same policy
        EXPECT_FALSE(h.feed(Bytes().str("RFB 003.003\n").u32(2)));
        EXPECT_EQ(h.s.failure().kind, FailureKind::InsecureTransportRefused);
    }
}

TEST(SecurityPolicy, NoneRequiresExplicitOptInAndLoopback) {
    {
        Hs h({}, true);  // loopback but not opted in
        EXPECT_FALSE(h.feed(Bytes().str("RFB 003.008\n").u8(1).u8(1)));
        EXPECT_EQ(h.s.failure().kind, FailureKind::InsecureTransportRefused);
    }
    {
        SessionConfig cfg;
        cfg.policy.allowNone = true;
        cfg.policy.trustedTunnel = true;
        Hs h(cfg, false);  // opted in but not loopback: still refused (design §15.6)
        EXPECT_FALSE(h.feed(Bytes().str("RFB 003.008\n").u8(1).u8(1)));
        EXPECT_EQ(h.s.failure().kind, FailureKind::InsecureTransportRefused);
    }
}

TEST(SecurityPolicy, PasswordCallbackDeclineCancels) {
    Hs h({}, true);
    h.ev.provideCredentials = false;
    Bytes b;
    b.str("RFB 003.008\n").u8(1).u8(2);
    for (int i = 0; i < 16; ++i)
        b.u8(1);
    EXPECT_FALSE(h.feed(b));
    EXPECT_EQ(h.s.failure().kind, FailureKind::AuthenticationCancelled);
    EXPECT_EQ(h.s.failure().error.code, remotewm::ErrorCode::Cancelled);
}

TEST(VeNCrypt, X509VncNegotiationPinningAndInnerAuth) {
    Hs h({}, /*loopback*/ false);  // encrypted types are fine on non-loopback
    ASSERT_TRUE(h.feed(Bytes().str("RFB 003.008\n").u8(2).u8(2).u8(19)));
    EXPECT_EQ(h.take(), Bytes().str("RFB 003.008\n").u8(19));
    ASSERT_TRUE(h.feed(Bytes().u8(0).u8(2)));
    EXPECT_EQ(h.take(), Bytes().u8(0).u8(2));
    ASSERT_TRUE(h.feed(Bytes().u8(0).u8(3).u32(258).u32(261).u32(2)));  // TLSVnc, X509Vnc, VncAuth
    EXPECT_EQ(h.take(), Bytes().u32(261));  // X509Vnc preferred; anonymous TLS not allowed by default
    EXPECT_FALSE(h.s.takeTlsRequest().has_value());
    ASSERT_TRUE(h.feed(Bytes().u8(1)));
    auto req = h.s.takeTlsRequest();
    ASSERT_TRUE(req.has_value());
    EXPECT_EQ(req->mode, TlsMode::X509);
    CertificateInfo cert;
    cert.der = {1, 2, 3};
    cert.sha256Fingerprint = "ab12";
    h.ev.password = "pw";
    ASSERT_TRUE(h.s.tlsEstablished(cert, h.now).has_value());
    EXPECT_EQ(h.ev.certChecks, 1);
    EXPECT_EQ(h.ev.fingerprint, "ab12");
    Bytes challenge;
    for (int i = 0; i < 16; ++i)
        challenge.u8(i);
    ASSERT_TRUE(h.feed(challenge));
    EXPECT_EQ(h.take().size(), 16u);
    ASSERT_TRUE(h.feed(Bytes().u32(0)));
    ASSERT_TRUE(h.feed(serverInitTail(8, 8, "x")));
    const auto caps = h.s.capabilities();
    EXPECT_TRUE(caps.encrypted);
    EXPECT_TRUE(caps.serverIdentityVerified);
    EXPECT_EQ(caps.security, SecurityScheme::X509Vnc);
}

TEST(VeNCrypt, PinMismatchFailsClosedAndAnonTlsNeedsOptIn) {
    {
        Hs h({}, false);
        ASSERT_TRUE(h.feed(Bytes().str("RFB 003.008\n").u8(1).u8(19).u8(0).u8(2).u8(0).u8(1).u32(262).u8(1)));
        ASSERT_TRUE(h.s.takeTlsRequest().has_value());
        h.ev.acceptCertificate = false;
        CertificateInfo cert;
        cert.der = {1};
        EXPECT_FALSE(h.s.tlsEstablished(cert, h.now).has_value());
        EXPECT_EQ(h.s.failure().kind, FailureKind::ServerIdentityRejected);
        EXPECT_EQ(h.s.failure().error.code, remotewm::ErrorCode::IdentityMismatch);
        EXPECT_EQ(h.ev.credentialRequests, 0);  // credentials are never sent to an unverified server
    }
    {
        Hs h({}, false);  // only anonymous TLS offered, not opted in
        EXPECT_FALSE(h.feed(Bytes().str("RFB 003.008\n").u8(1).u8(19).u8(0).u8(2).u8(0).u8(1).u32(258)));
        EXPECT_EQ(h.s.failure().kind, FailureKind::InsecureTransportRefused);
    }
    {
        SessionConfig cfg;
        cfg.policy.allowAnonymousTls = true;
        Hs h(cfg, false);
        h.ev.username = "u";
        h.ev.password = "p";
        ASSERT_TRUE(
            h.feed(Bytes().str("RFB 003.008\n").u8(1).u8(19).u8(0).u8(2).u8(0).u8(1).u32(259).u8(1)));  // TLSPlain
        auto req = h.s.takeTlsRequest();
        ASSERT_TRUE(req.has_value());
        EXPECT_EQ(req->mode, TlsMode::Anonymous);
        h.take();
        CertificateInfo anon;
        anon.anonymous = true;
        ASSERT_TRUE(h.s.tlsEstablished(anon, h.now).has_value());
        EXPECT_EQ(h.take(), Bytes().u32(1).u32(1).str("u").str("p"));
        EXPECT_TRUE(h.s.capabilities().encrypted);
        EXPECT_FALSE(h.s.capabilities().serverIdentityVerified);
    }
}

TEST(Scheduling, TiersPaceIncrementalRequests) {
    Harness h(8, 8);
    const Bytes emptyUpdate = Bytes().update(0);
    auto t = h.now;
    // Focused: next incremental request is sent immediately after each frame.
    ASSERT_TRUE(h.session.feed(emptyUpdate, t).has_value());
    EXPECT_EQ(countRequests(h.session.output(), 1), 1u);
    h.session.output().clear();
    // Visible: paced at 66 ms.
    h.session.setVisibilityTier(VisibilityTier::Visible, t);
    ASSERT_TRUE(h.session.feed(emptyUpdate, t).has_value());
    EXPECT_EQ(countRequests(h.session.output()), 0u);
    ASSERT_TRUE(h.session.nextDeadline().has_value());
    EXPECT_EQ(*h.session.nextDeadline(), t + ms(66));
    (void)h.session.tick(t + ms(30));
    EXPECT_EQ(countRequests(h.session.output()), 0u);
    (void)h.session.tick(t + ms(66));
    EXPECT_EQ(countRequests(h.session.output(), 1), 1u);
    (void)h.session.tick(t + ms(200));  // outstanding: no duplicates
    EXPECT_EQ(countRequests(h.session.output()), 1u);
    h.session.output().clear();
    // Thumbnail: 500 ms.
    h.session.setVisibilityTier(VisibilityTier::Thumbnail, t);
    t += ms(1000);
    ASSERT_TRUE(h.session.feed(emptyUpdate, t).has_value());
    (void)h.session.tick(t + ms(499));
    EXPECT_EQ(countRequests(h.session.output()), 0u);
    (void)h.session.tick(t + ms(500));
    EXPECT_EQ(countRequests(h.session.output(), 1), 1u);
    h.session.output().clear();
    // Hidden: requests suppressed entirely.
    h.session.setVisibilityTier(VisibilityTier::Hidden, t);
    t += ms(1000);
    ASSERT_TRUE(h.session.feed(emptyUpdate, t).has_value());
    (void)h.session.tick(t + ms(60000));
    EXPECT_EQ(countRequests(h.session.output()), 0u);
    EXPECT_FALSE(h.session.nextDeadline().has_value());
    // Reveal: one non-incremental full refresh.
    h.session.setVisibilityTier(VisibilityTier::Focused, t);
    EXPECT_EQ(countRequests(h.session.output(), 0), 1u);
    EXPECT_EQ(countRequests(h.session.output(), 1), 0u);
    h.session.output().clear();
    h.session.requestFullRefresh(t);
    EXPECT_EQ(countRequests(h.session.output(), 0), 1u);
}

TEST(Scheduling, TargetFpsReplacesTierPacingRequestToRequest) {
    Harness h(8, 8);
    const Bytes emptyUpdate = Bytes().update(0);
    auto t = h.now;
    // The initial request went out at t (debugForceRunning). 10 fps => the next one is due at t+100,
    // however quickly the server answers.
    h.session.setTargetFps(10, t);
    ASSERT_TRUE(h.session.feed(emptyUpdate, t + ms(30)).has_value());
    EXPECT_EQ(countRequests(h.session.output()), 0u);
    ASSERT_TRUE(h.session.nextDeadline().has_value());
    EXPECT_EQ(*h.session.nextDeadline(), t + ms(100));
    (void)h.session.tick(t + ms(99));
    EXPECT_EQ(countRequests(h.session.output()), 0u);
    (void)h.session.tick(t + ms(100));
    EXPECT_EQ(countRequests(h.session.output(), 1), 1u);
    h.session.output().clear();
    // A slow server (answer after 250 ms): the next request goes out at once, no extra pause.
    ASSERT_TRUE(h.session.feed(emptyUpdate, t + ms(350)).has_value());
    EXPECT_EQ(countRequests(h.session.output(), 1), 1u);
    h.session.output().clear();
    // Sixty simulated seconds against an instant server: exactly the target rate.
    t += ms(1000);
    h.session.setTargetFps(5, t);
    ASSERT_TRUE(h.session.feed(emptyUpdate, t).has_value());  // answers the outstanding request
    std::size_t requests = 0;
    for (int i = 0; i < 60000; ++i) {
        const auto now = t + ms(i);
        if (countRequests(h.session.output()) > 0) {  // answer the outstanding request right away
            requests += countRequests(h.session.output());
            h.session.output().clear();
            ASSERT_TRUE(h.session.feed(emptyUpdate, now).has_value());
        }
        (void)h.session.tick(now);
    }
    requests += countRequests(h.session.output());
    h.session.output().clear();
    EXPECT_GE(requests, 298u);
    EXPECT_LE(requests, 301u);
    // The target also replaces the slower tier defaults (thumbnail would be 500 ms).
    t += ms(100000);
    ASSERT_TRUE(h.session.feed(emptyUpdate, t).has_value());
    h.session.output().clear();
    h.session.setVisibilityTier(VisibilityTier::Thumbnail, t);
    h.session.setTargetFps(20, t);
    (void)h.session.tick(t);
    ASSERT_TRUE(h.session.feed(emptyUpdate, t).has_value());
    h.session.output().clear();
    (void)h.session.tick(t + ms(49));
    EXPECT_EQ(countRequests(h.session.output()), 0u);
    (void)h.session.tick(t + ms(50));
    EXPECT_EQ(countRequests(h.session.output(), 1), 1u);
    h.session.output().clear();
    // 0 returns to the tier default: a pause of 500 ms after the frame.
    h.session.setTargetFps(0, t + ms(60));
    ASSERT_TRUE(h.session.feed(emptyUpdate, t + ms(60)).has_value());
    (void)h.session.tick(t + ms(559));
    EXPECT_EQ(countRequests(h.session.output()), 0u);
    (void)h.session.tick(t + ms(560));
    EXPECT_EQ(countRequests(h.session.output(), 1), 1u);
    h.session.output().clear();
    // Hidden stays suppressed whatever the target.
    h.session.setVisibilityTier(VisibilityTier::Hidden, t + ms(600));
    h.session.setTargetFps(30, t + ms(600));
    ASSERT_TRUE(h.session.feed(emptyUpdate, t + ms(600)).has_value());
    (void)h.session.tick(t + ms(60000));
    EXPECT_EQ(countRequests(h.session.output()), 0u);
}

TEST(Scheduling, ResizeTriggersFullRequest) {
    Harness h(8, 8);
    Bytes s;
    s.update(1).rect(0, 0, 16, 16, encoding::DesktopSize);
    ASSERT_TRUE(h.feed(s).has_value());
    const auto& out = h.session.output();
    ASSERT_EQ(out.size(), 10u);
    EXPECT_EQ(out[1], 0);  // non-incremental
    EXPECT_EQ(out[7], 16);
    EXPECT_EQ(out[9], 16);
}

TEST(Input, KeyPointerCutTextAndReleaseAll) {
    Harness h(100, 50);
    ASSERT_TRUE(h.session.sendKey(0xFFE1, true).has_value());  // Shift_L
    ASSERT_TRUE(h.session.sendKey(0x61, true).has_value());
    ASSERT_TRUE(h.session.sendKey(0x61, false).has_value());
    ASSERT_TRUE(h.session.sendPointer(500, 10, 0x01).has_value());  // clamped to framebuffer
    Bytes expected;
    expected.u8(4).u8(1).u16(0).u32(0xFFE1).u8(4).u8(1).u16(0).u32(0x61).u8(4).u8(0).u16(0).u32(0x61);
    expected.u8(5).u8(1).u16(99).u16(10);
    EXPECT_EQ(h.session.output(), static_cast<const std::vector<std::uint8_t>&>(expected));
    h.session.output().clear();
    EXPECT_EQ(h.session.pressedKeyCount(), 1u);
    ASSERT_TRUE(h.session.releaseAll().has_value());
    Bytes rel;
    rel.u8(4).u8(0).u16(0).u32(0xFFE1).u8(5).u8(0).u16(99).u16(10);
    EXPECT_EQ(h.session.output(), static_cast<const std::vector<std::uint8_t>&>(rel));
    EXPECT_EQ(h.session.pressedKeyCount(), 0u);
    h.session.output().clear();
    ASSERT_TRUE(h.session.releaseAll().has_value());
    EXPECT_TRUE(h.session.output().empty());
    ASSERT_TRUE(h.session
                    .clientCutText("na\xC3\xAF"
                                   "f \xE2\x82\xAC")
                    .has_value());  // euro sign is not Latin-1
    Bytes cut;
    cut.u8(6).u8(0).u8(0).u8(0).u32(6).u8('n').u8('a').u8(0xEF).u8('f').u8(' ').u8('?');
    EXPECT_EQ(h.session.output(), static_cast<const std::vector<std::uint8_t>&>(cut));
}

TEST(Input, RejectedBeforeRunning) {
    MemoryFrameSink sink;
    RecordingEvents ev;
    Session s({}, sink, ev);
    EXPECT_EQ(s.sendKey(0x61, true).error().code, remotewm::ErrorCode::Unavailable);
    EXPECT_EQ(s.sendPointer(1, 1, 0).error().code, remotewm::ErrorCode::Unavailable);
    EXPECT_TRUE(s.output().empty());
}

TEST(Text, Latin1Utf8Conversions) {
    const std::uint8_t l1[] = {'a', 0xE9, 0xFF};
    EXPECT_EQ(latin1ToUtf8(l1), "a\xC3\xA9\xC3\xBF");
    EXPECT_EQ(utf8ToLatin1("a\xC3\xA9\xC3\xBF"), std::string("a\xE9\xFF"));
    EXPECT_EQ(utf8ToLatin1("\xF0\x9F\x98\x80x"), "?x");
    EXPECT_EQ(utf8ToLatin1("\xC3"), "?");
}
