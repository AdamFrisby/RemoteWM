#include "remotewm/rdp/logic.h"

#include <freerdp/error.h>
#include <gtest/gtest.h>

#include "remotewm/rdp/engine.h"

using namespace remotewm;
using namespace remotewm::rdp;

static RdpConnectParams good() {
    RdpConnectParams p;
    p.host = "host.example";
    p.username = "alice";
    return p;
}

TEST(SettingsPlan, DefaultsAreSecure) {
    auto s = buildSettingsPlan(good());
    ASSERT_TRUE(s.has_value());
    EXPECT_TRUE(s->nla);
    EXPECT_FALSE(s->tls);
    EXPECT_FALSE(s->rdpSecurity);
    EXPECT_FALSE(s->ignoreCertificate);
    EXPECT_TRUE(s->externalCertificateManagement);
    EXPECT_FALSE(s->autoReconnect);
    EXPECT_FALSE(s->audioPlayback);
    EXPECT_EQ(s->colorDepth, 32u);
    EXPECT_EQ(s->port, 3389);
    EXPECT_EQ(s->width, 1920u);
    EXPECT_TRUE(s->gfx);
    EXPECT_FALSE(s->gfxH264);
    EXPECT_TRUE(s->displayControl);
    EXPECT_TRUE(s->clipboard);
}

TEST(SettingsPlan, SecurityPolicies) {
    auto p = good();
    p.security = SecurityPolicy::NlaOrTls;
    auto s = buildSettingsPlan(p);
    ASSERT_TRUE(s);
    EXPECT_TRUE(s->nla && s->tls && !s->rdpSecurity);
    p.security = SecurityPolicy::TlsOnly;
    s = buildSettingsPlan(p);
    ASSERT_TRUE(s);
    EXPECT_TRUE(!s->nla && s->tls && !s->rdpSecurity);
}

TEST(SettingsPlan, ScaleAndEvenWidth) {
    auto p = good();
    p.width = 1367;
    p.scalePercent = 150;
    auto s = buildSettingsPlan(p);
    ASSERT_TRUE(s);
    EXPECT_EQ(s->width, 1366u);
    EXPECT_EQ(s->desktopScaleFactor, 150u);
    EXPECT_EQ(s->deviceScaleFactor, 140u);
    p.scalePercent = 200;
    EXPECT_EQ(buildSettingsPlan(p)->deviceScaleFactor, 180u);
}

TEST(SettingsPlan, RejectsBadInput) {
    auto expectCode = [](const RdpConnectParams& p, ErrorCode c) {
        auto s = buildSettingsPlan(p);
        ASSERT_FALSE(s.has_value());
        EXPECT_EQ(s.error().code, c) << s.error().message;
    };
    auto p = good();
    p.host = "";
    expectCode(p, ErrorCode::InvalidArgument);
    p = good();
    p.host = "a b";
    expectCode(p, ErrorCode::InvalidArgument);
    p = good();
    p.host = "/v:evil";
    expectCode(p, ErrorCode::InvalidArgument);
    p = good();
    p.port = 0;
    expectCode(p, ErrorCode::InvalidArgument);
    p = good();
    p.width = 100;
    expectCode(p, ErrorCode::InvalidArgument);
    p = good();
    p.height = 9000;
    expectCode(p, ErrorCode::InvalidArgument);
    p = good();
    p.scalePercent = 50;
    expectCode(p, ErrorCode::InvalidArgument);
    p = good();
    p.username = "a\nb";
    expectCode(p, ErrorCode::InvalidArgument);
    p = good();
    p.pinnedCertSha256 = "abcd";
    expectCode(p, ErrorCode::InvalidArgument);
    p = good();
    p.colorDepth = 16;
    expectCode(p, ErrorCode::Unsupported);
}

TEST(Engine, OfflineCallsAnswerHonestly) {
    MemoryFrameSink sink;
    RdpEngine e(sink, {});
    EXPECT_EQ(e.state(), ConnectionState::Idle);
    EXPECT_EQ(e.sendKey(0x1E, false, true).error().code, ErrorCode::Unavailable);
    EXPECT_EQ(e.requestMonitorLayout({{}, {}}).error().code, ErrorCode::InvalidArgument);  // zero-sized monitors
    const std::vector<MonitorRequest> two{{Rect{0, 0, 800, 600}, true, 100}, {Rect{800, 0, 800, 600}, false, 100}};
    EXPECT_EQ(e.requestMonitorLayout(two).error().code, ErrorCode::Unavailable);
    EXPECT_EQ(e.setClipboardOffer(ClipFormatSet{true, true, false}).error().code, ErrorCode::Unavailable);
    EXPECT_EQ(e.requestRemoteClipboard(ClipFormat::Html).error().code, ErrorCode::Unavailable);
    EXPECT_FALSE(e.capabilities().audioPlayback);
    EXPECT_FALSE(e.capabilities().driveRedirection);
    EXPECT_FALSE(e.capabilities().multiMonitor);
    EXPECT_EQ(RdpEngine::freerdpBuildVersion().substr(0, 2), "3.");
    // invalid parameters never start a thread
    auto p = good();
    p.gateway.host = "bad host";
    auto st = e.start(p);
    ASSERT_FALSE(st);
    EXPECT_EQ(st.error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(e.state(), ConnectionState::Idle);
}

TEST(Pin, NormalizeAndCompare) {
    const std::string fp(64, 'a');
    std::string colon;
    for (int i = 0; i < 32; ++i)
        colon += (i ? ":AA" : "AA");
    EXPECT_EQ(normalizeFingerprint(colon), fp);
    EXPECT_EQ(normalizeFingerprint("zz"), "");
    EXPECT_EQ(checkPin("", fp), PinStatus::NoPin);
    EXPECT_EQ(checkPin(colon, fp), PinStatus::Match);
    std::string other = fp;
    other[63] = 'b';
    EXPECT_EQ(checkPin(fp, other), PinStatus::Mismatch);
    EXPECT_EQ(checkPin(fp, ""), PinStatus::Mismatch);
    EXPECT_EQ(checkPin(fp, fp.substr(0, 40)), PinStatus::Mismatch);
    EXPECT_EQ(checkPin("garbage!", fp), PinStatus::Mismatch);
}

TEST(Keys, TrackerDrain) {
    PressedKeyTracker t;
    t.onKey({0x1D, false}, true);
    t.onKey({0x1D, true}, true);
    t.onKey({0x1E, false}, true);
    t.onKey({0x1E, false}, true);  // autorepeat
    t.onKey({0x1E, false}, false);
    t.onKey({0x30, false}, false);  // release without press
    EXPECT_EQ(t.size(), 2u);
    EXPECT_TRUE(t.isDown({0x1D, true}));
    auto held = t.drain();
    ASSERT_EQ(held.size(), 2u);
    EXPECT_EQ(held[0], (KeyId{0x1D, false}));
    EXPECT_EQ(held[1], (KeyId{0x1D, true}));
    EXPECT_EQ(t.size(), 0u);
    EXPECT_TRUE(t.drain().empty());
}

static std::vector<std::uint8_t> u16(std::initializer_list<std::uint16_t> units) {
    std::vector<std::uint8_t> v;
    for (auto u : units) {
        v.push_back(static_cast<std::uint8_t>(u & 0xff));
        v.push_back(static_cast<std::uint8_t>(u >> 8));
    }
    return v;
}

TEST(ClipText, Utf8ToUtf16) {
    auto r = utf8ToClipboardUtf16("a\n\xC3\xA9\xF0\x9F\x98\x80", 1024);
    ASSERT_TRUE(r);
    EXPECT_EQ(*r, u16({'a', '\r', '\n', 0xE9, 0xD83D, 0xDE00, 0}));
    r = utf8ToClipboardUtf16("x\r\ny", 1024);
    ASSERT_TRUE(r);
    EXPECT_EQ(*r, u16({'x', '\r', '\n', 'y', 0}));
    r = utf8ToClipboardUtf16("", 1024);
    ASSERT_TRUE(r);
    EXPECT_EQ(*r, u16({0}));
}

TEST(ClipText, Utf8Rejects) {
    EXPECT_EQ(utf8ToClipboardUtf16("\xFF", 64).error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(utf8ToClipboardUtf16("\xC3", 64).error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(utf8ToClipboardUtf16("\xC0\x80", 64).error().code, ErrorCode::InvalidArgument);      // overlong
    EXPECT_EQ(utf8ToClipboardUtf16("\xED\xA0\x80", 64).error().code, ErrorCode::InvalidArgument);  // surrogate
    EXPECT_EQ(utf8ToClipboardUtf16(std::string(100, 'a'), 64).error().code, ErrorCode::ResourceExhausted);
    EXPECT_EQ(utf8ToClipboardUtf16(std::string(40, 'a'), 64).error().code, ErrorCode::ResourceExhausted);
}

TEST(ClipText, Utf16ToUtf8) {
    auto in = u16({'a', '\r', '\n', 0xE9, 0xD83D, 0xDE00, 0, 'z'});
    auto r = clipboardUtf16ToUtf8(in, 1024);
    ASSERT_TRUE(r);
    EXPECT_EQ(*r, "a\n\xC3\xA9\xF0\x9F\x98\x80");
    in = u16({0xD83D, 'x', 0xDE00});  // broken surrogates
    r = clipboardUtf16ToUtf8(in, 1024);
    ASSERT_TRUE(r);
    EXPECT_EQ(*r, "\xEF\xBF\xBDx\xEF\xBF\xBD");
    in = u16({'a'});
    in.push_back(0x41);  // odd trailing byte
    EXPECT_EQ(*clipboardUtf16ToUtf8(in, 1024), "a");
    EXPECT_EQ(clipboardUtf16ToUtf8(in, 2).error().code, ErrorCode::ResourceExhausted);
    EXPECT_EQ(*clipboardUtf16ToUtf8({}, 2), "");
}

TEST(ClipText, RoundTrip) {
    const std::string s = "line1\nline2 \xE2\x82\xAC \xF0\x9F\x8C\x8D";
    auto w = utf8ToClipboardUtf16(s, 4096);
    ASSERT_TRUE(w);
    EXPECT_EQ(*clipboardUtf16ToUtf8(*w, 4096), s);
}

TEST(Paint, ClampRect) {
    EXPECT_EQ(clampRect({10, 10, 20, 20}, 100, 100), (Rect{10, 10, 20, 20}));
    EXPECT_EQ(clampRect({-5, -5, 20, 20}, 100, 100), (Rect{0, 0, 15, 15}));
    EXPECT_EQ(clampRect({90, 95, 20, 20}, 100, 100), (Rect{90, 95, 10, 5}));
    EXPECT_FALSE(clampRect({100, 0, 5, 5}, 100, 100));
    EXPECT_FALSE(clampRect({0, 0, 0, 5}, 100, 100));
    EXPECT_FALSE(clampRect({0, 0, -3, 5}, 100, 100));
    EXPECT_FALSE(clampRect({-10, 0, 5, 5}, 100, 100));
    EXPECT_EQ(clampRect({INT32_MAX - 2, 0, INT32_MAX, 5}, 100, 100), std::nullopt);
    EXPECT_EQ(clampRect({-INT32_MAX, -INT32_MAX, INT32_MAX, INT32_MAX}, 100, 100), std::nullopt);
    EXPECT_EQ(clampRect({0, 0, INT32_MAX, INT32_MAX}, 100, 50), (Rect{0, 0, 100, 50}));
    EXPECT_FALSE(clampRect({0, 0, 1, 1}, 0, 10));
}

TEST(Paint, CopyRectBounds) {
    const std::uint32_t w = 8, h = 4;
    std::vector<std::uint8_t> src(w * h * 4 + 16 * h, 0);  // stride w*4+16
    const std::uint32_t srcStride = w * 4 + 16;
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w * 4; ++x)
            src[y * srcStride + x] = static_cast<std::uint8_t>(1 + y * 40 + x);
    std::vector<std::uint8_t> dstPx(w * h * 4, 0);
    FrameBuffer dst{dstPx.data(), w, h, w * 4};
    EXPECT_TRUE(copyRect32(src.data(), w, h, srcStride, dst, {2, 1, 3, 2}));
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const bool inside = x >= 2 && x < 5 && y >= 1 && y < 3;
            EXPECT_EQ(dstPx[(y * w + x) * 4], inside ? src[y * srcStride + x * 4] : 0) << x << "," << y;
        }
    EXPECT_FALSE(copyRect32(src.data(), w, h, srcStride, dst, {6, 0, 3, 1}));  // exceeds width
    EXPECT_FALSE(copyRect32(src.data(), w, h, srcStride, dst, {0, 3, 1, 2}));  // exceeds height
    EXPECT_FALSE(copyRect32(src.data(), w, h, srcStride, dst, {-1, 0, 2, 1}));
    EXPECT_FALSE(copyRect32(src.data(), w + 1, h, srcStride, dst, {0, 0, 1, 1}));  // size mismatch
    EXPECT_FALSE(copyRect32(src.data(), w, h, w * 4 - 1, dst, {0, 0, 1, 1}));      // bad stride
    EXPECT_FALSE(copyRect32(nullptr, w, h, srcStride, dst, {0, 0, 1, 1}));
    FrameBuffer bad{dstPx.data(), w, h, w * 2};
    EXPECT_FALSE(copyRect32(src.data(), w, h, srcStride, bad, {0, 0, 1, 1}));
    EXPECT_TRUE(validDesktopSize(3840, 2160));
    EXPECT_FALSE(validDesktopSize(100000, 100000));
}

TEST(Resize, Debouncer) {
    using namespace std::chrono_literals;
    ResizeDebouncer d;
    auto t0 = ResizeDebouncer::Clock::now();
    EXPECT_EQ(d.admit(100, 100, 1920, 1080, t0, false).error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(d.admit(1920, 1080, 1920, 1080, t0, true).error().code, ErrorCode::AlreadyExists);
    EXPECT_EQ(d.admit(1900, 1080, 1920, 1080, t0, false).error().code, ErrorCode::AlreadyExists);  // <15 %
    EXPECT_TRUE(d.admit(1900, 1080, 1920, 1080, t0, true));
    ASSERT_TRUE(d.admit(1280, 720, 1920, 1080, t0, false));
    d.sent(t0);
    EXPECT_EQ(d.admit(1024, 768, 1920, 1080, t0 + 1s, true).error().code, ErrorCode::Unavailable);  // outstanding
    d.applied();
    EXPECT_EQ(d.admit(1024, 768, 1280, 720, t0 + 2s, false).error().code, ErrorCode::Unavailable);  // rate limit
    EXPECT_TRUE(d.admit(1024, 768, 1280, 720, t0 + 2s, true));
    EXPECT_TRUE(d.admit(800, 600, 1280, 720, t0 + 6s, false));
    d.sent(t0 + 6s);
    EXPECT_TRUE(d.outstanding(t0 + 7s));
    EXPECT_FALSE(d.outstanding(t0 + 12s));  // timeout recovery
}

TEST(ErrorMap, Classes) {
    auto e = mapFreeRdpError(FREERDP_ERROR_AUTHENTICATION_FAILED);
    EXPECT_EQ(e.error.code, ErrorCode::Unauthenticated);
    EXPECT_EQ(e.kind, RdpErrorKind::Authentication);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_CONNECT_LOGON_FAILURE).error.code, ErrorCode::Unauthenticated);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_CONNECT_WRONG_PASSWORD).kind, RdpErrorKind::Authentication);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_CONNECT_ACCOUNT_LOCKED_OUT).error.code, ErrorCode::Unauthenticated);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_CONNECT_FAILED).error.code, ErrorCode::Unavailable);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_DNS_NAME_NOT_FOUND).kind, RdpErrorKind::Network);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_TLS_CONNECT_FAILED).kind, RdpErrorKind::Security);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_SECURITY_NEGO_CONNECT_FAILED).error.code, ErrorCode::ProtocolError);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_CONNECT_CANCELLED).error.code, ErrorCode::Cancelled);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_CONNECT_ACCESS_DENIED).error.code, ErrorCode::PermissionDenied);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_CONNECT_ACTIVATION_TIMEOUT).error.code, ErrorCode::Timeout);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_LOGOFF_BY_USER).kind, RdpErrorKind::ServerDisconnect);
    EXPECT_EQ(mapFreeRdpError(MAKE_FREERDP_ERROR(ERRINFO, 0x102)).kind, RdpErrorKind::Licence);
    EXPECT_EQ(mapFreeRdpError(MAKE_FREERDP_ERROR(ERRINFO, 0x102)).error.code, ErrorCode::PermissionDenied);
    EXPECT_EQ(mapFreeRdpError(FREERDP_ERROR_SUCCESS).kind, RdpErrorKind::None);
    EXPECT_EQ(mapFreeRdpError(0xDEADBEEF).error.code, ErrorCode::ProtocolError);
    EXPECT_EQ(e.error.message.find("password"), std::string::npos);
}

// ---- H.264 (RDPGFX AVC420/AVC444) ----
TEST(GfxH264, OptionParsing) {
    EXPECT_EQ(parseGfxH264Option(""), GfxH264Option::Auto);
    EXPECT_EQ(parseGfxH264Option("auto"), GfxH264Option::Auto);
    EXPECT_EQ(parseGfxH264Option("off"), GfxH264Option::Off);
    EXPECT_FALSE(parseGfxH264Option("on").has_value());
    EXPECT_FALSE(parseGfxH264Option("OFF").has_value());
    EXPECT_FALSE(parseGfxH264Option("yes").has_value());
}

TEST(GfxH264, Decision) {
    const H264Support none{false, false, "FreeRDP 3.33.1 built without H.264 (WITH_GFX_H264=OFF)"};
    const H264Support noLib{true, false, "no decoder"};
    const H264Support ok{true, true, "OpenH264"};
    EXPECT_FALSE(none.available());
    EXPECT_FALSE(noLib.available());  // built with H.264 but libopenh264 missing: never advertise AVC
    EXPECT_TRUE(ok.available());
    auto d = decideGfxH264(GfxH264Option::Auto, true, ok);
    EXPECT_TRUE(d.enable);
    EXPECT_FALSE(decideGfxH264(GfxH264Option::Off, true, ok).enable);
    EXPECT_NE(decideGfxH264(GfxH264Option::Off, true, ok).reason.find("rdp.gfx_h264=off"), std::string::npos);
    EXPECT_FALSE(decideGfxH264(GfxH264Option::Auto, false, ok).enable);  // no RDPGFX, no AVC
    d = decideGfxH264(GfxH264Option::Auto, true, none);
    EXPECT_FALSE(d.enable);
    EXPECT_EQ(d.reason, none.detail);
    EXPECT_FALSE(decideGfxH264(GfxH264Option::Auto, true, noLib).enable);
}

TEST(GfxH264, PlanCarriesDecision) {
    auto p = good();
    p.gfxH264 = true;
    EXPECT_TRUE(buildSettingsPlan(p)->gfxH264);
    p.gfx = false;
    EXPECT_FALSE(buildSettingsPlan(p)->gfxH264);
}

TEST(GfxH264, ProbeIsConsistentWithLinkedFreeRdp) {
    // Whatever FreeRDP the tests link: the probe is stable and only "available" when both halves are true.
    const auto a = RdpEngine::h264Support();
    const auto b = RdpEngine::h264Support();
    EXPECT_EQ(a.built, b.built);
    EXPECT_EQ(a.decoder, b.decoder);
    EXPECT_FALSE(a.detail.empty());
    if (!a.built) {
        EXPECT_FALSE(a.decoder);
    }
}

// ---- capability refusals: terminal, explained, never retried ----
static GfxNegotiation krdpRefusal() {  // what KRdp 6.6 does to a client without AVC420
    GfxNegotiation g;
    g.channelOpened = true;
    g.capsConfirmed = false;
    g.offeredH264 = false;
    g.h264Available = false;
    g.msSinceChannelOpen = 6;
    return g;
}

TEST(CapabilityRefusal, KrdpWithoutH264IsTerminal) {
    const auto code = MAKE_FREERDP_ERROR(ERRINFO, ERRINFO_RPC_INITIATED_DISCONNECT);
    // Without the gfx context this is an ordinary (retryable) server disconnect.
    EXPECT_EQ(mapFreeRdpError(code).kind, RdpErrorKind::ServerDisconnect);
    auto r = classifyCapabilityRefusal(code, krdpRefusal());
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->kind, RdpErrorKind::Capability);
    EXPECT_EQ(r->error.code, ErrorCode::Unsupported);  // not PermissionDenied (core would ask for credentials)
    EXPECT_EQ(r->freerdpCode, code);
    EXPECT_NE(r->error.message.find("requires H.264 (AVC420)"), std::string::npos);
    EXPECT_NE(r->error.message.find("cannot decode"), std::string::npos);
    EXPECT_NE(r->error.message.find("ERRINFO_RPC_INITIATED_DISCONNECT"), std::string::npos);
    EXPECT_STREQ(toString(r->kind), "capability");
    // H.264 could have been offered but the profile turned it off: the message says so.
    auto g = krdpRefusal();
    g.h264Available = true;
    r = classifyCapabilityRefusal(code, g);
    ASSERT_TRUE(r.has_value());
    EXPECT_NE(r->error.message.find("rdp.gfx_h264=off"), std::string::npos);
}

TEST(CapabilityRefusal, ExplicitGraphicsErrorInfo) {
    GfxNegotiation g;  // even without any gfx context
    for (std::uint32_t info : {ERRINFO_GRAPHICS_SUBSYSTEM_FAILED, ERRINFO_GRAPHICS_MODE_NOT_SUPPORTED}) {
        auto r = classifyCapabilityRefusal(MAKE_FREERDP_ERROR(ERRINFO, info), g);
        ASSERT_TRUE(r.has_value()) << info;
        EXPECT_EQ(r->kind, RdpErrorKind::Capability);
        EXPECT_EQ(r->error.code, ErrorCode::Unsupported);
    }
    g.offeredH264 = true;
    auto r = classifyCapabilityRefusal(MAKE_FREERDP_ERROR(ERRINFO, ERRINFO_GRAPHICS_SUBSYSTEM_FAILED), g);
    ASSERT_TRUE(r.has_value());
    EXPECT_NE(r->error.message.find("refused this client's graphics capabilities"), std::string::npos);
    // A failed graphics reset may be transient: stays retryable.
    EXPECT_FALSE(classifyCapabilityRefusal(MAKE_FREERDP_ERROR(ERRINFO, ERRINFO_GRAPHICS_SUBSYSTEM_RESET_FAILED), g));
}

TEST(CapabilityRefusal, OrdinaryDisconnectsStayRetryable) {
    const auto rpc = MAKE_FREERDP_ERROR(ERRINFO, ERRINFO_RPC_INITIATED_DISCONNECT);
    auto g = krdpRefusal();
    g.capsConfirmed = true;  // the server accepted our caps: an admin/user disconnect later on
    EXPECT_FALSE(classifyCapabilityRefusal(rpc, g));
    g = krdpRefusal();
    g.msSinceChannelOpen = kGfxRefusalWindowMs + 1;  // long after the exchange
    EXPECT_FALSE(classifyCapabilityRefusal(rpc, g));
    g = krdpRefusal();
    g.channelOpened = false;  // no RDPGFX at all (e.g. classic path) -> nothing to blame on caps
    EXPECT_FALSE(classifyCapabilityRefusal(rpc, g));
    g = krdpRefusal();
    g.offeredH264 = true;  // we did offer H.264: not this refusal
    EXPECT_FALSE(classifyCapabilityRefusal(rpc, g));
    // Other disconnect reasons are never capability refusals, whatever the gfx state.
    for (std::uint32_t code : {static_cast<std::uint32_t>(FREERDP_ERROR_RPC_INITIATED_LOGOFF),
                               static_cast<std::uint32_t>(FREERDP_ERROR_DISCONNECTED_BY_OTHER_CONNECTION),
                               static_cast<std::uint32_t>(FREERDP_ERROR_RPC_INITIATED_DISCONNECT_BY_USER),
                               static_cast<std::uint32_t>(FREERDP_ERROR_LOGOFF_BY_USER),
                               static_cast<std::uint32_t>(FREERDP_ERROR_CONNECT_TRANSPORT_FAILED),
                               static_cast<std::uint32_t>(FREERDP_ERROR_SUCCESS),
                               static_cast<std::uint32_t>(MAKE_FREERDP_ERROR(ERRINFO, 0x102))})
        EXPECT_FALSE(classifyCapabilityRefusal(code, krdpRefusal())) << code;
}

TEST(ErrorMap, SecurityNames) {
    EXPECT_STREQ(securityProtocolName(0), "rdp");
    EXPECT_STREQ(securityProtocolName(1), "tls");
    EXPECT_STREQ(securityProtocolName(2), "nla");
    EXPECT_STREQ(securityProtocolName(8), "nla-ext");
}
