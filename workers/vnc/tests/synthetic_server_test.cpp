// End-to-end tests of the threaded Client against the in-tree synthetic RFB server:
// handshake matrix (version x security), encoding matrix, pixel formats, input, misbehaviour.
#include "remotewm/rfb_testing/synthetic_server.h"

#include <gtest/gtest.h>

#include <thread>

#include "remotewm/rfb/client.h"
#include "remotewm/rfb/memory_sink.h"

using namespace remotewm::rfb;
using namespace remotewm::rfb::testing;
using ms = std::chrono::milliseconds;

namespace {

struct Events : ISessionEvents {
    std::string password;
    std::atomic<int> requests{0};
    std::mutex mu;
    std::vector<std::pair<bool, std::uint16_t>> resizes;
    bool requestCredentials(const CredentialRequest&, Credentials& out) override {
        ++requests;
        out.password.assign(password.data(), password.size());
        return true;
    }
    void desktopResizeResult(bool ok, std::uint16_t status) override {
        std::lock_guard lock(mu);
        resizes.emplace_back(ok, status);
    }
    std::vector<DesktopSizeOutcome> outcomes;
    void desktopSizeRequestSettled(const DesktopSizeOutcome& o) override {
        std::lock_guard lock(mu);
        outcomes.push_back(o);
    }
    std::vector<DesktopSizeOutcome> settled() {
        std::lock_guard lock(mu);
        return outcomes;
    }
};

ClientConfig configFor(const SyntheticServer& server) {
    ClientConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = server.port();
    cfg.session.policy.allowNone = true;  // explicit test mode on loopback
    cfg.session.handshakeTimeout = ms(3000);
    return cfg;
}

template <typename Pred>
bool eventually(Pred p, ms timeout = ms(5000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (p())
            return true;
        std::this_thread::sleep_for(ms(5));
    }
    return p();
}

std::size_t mismatches(const MemoryFrameSink::Snapshot& f, const PixelFormat& wire, bool copyRect) {
    PixelCodec codec(wire);
    std::size_t bad = 0;
    for (std::uint32_t y = 0; y < f.height; ++y)
        for (std::uint32_t x = 0; x < f.width; ++x) {
            std::uint32_t sx = x, sy = y;
            if (copyRect && x >= f.width - 32u && y >= f.height - 32u) {
                sx = x - (f.width - 32u);
                sy = y - (f.height - 32u);
            }
            if (f.at(x, y) != codec.quantise(patternPixel(sx, sy, f.width, f.height, 0)))
                ++bad;
        }
    return bad;
}

}  // namespace

struct MatrixParam {
    const char* version;
    bool auth;
    std::int32_t encoding;
    const char* name;
};

class HandshakeEncodingMatrix : public ::testing::TestWithParam<MatrixParam> {};

TEST_P(HandshakeEncodingMatrix, ConnectsAndDecodesExactPattern) {
    const auto p = GetParam();
    SyntheticServerOptions opt;
    opt.version = p.version;
    opt.vncAuth = p.auth;
    opt.password = "s3cr3tpw";
    opt.forceEncoding = p.encoding;
    opt.width = 200;
    opt.height = 150;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    ev.password = "s3cr3tpw";
    Client client(configFor(server), sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(client.waitForState(SessionState::Running, ms(5000))) << client.failure().error.message;
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(5000)));
    const auto f = sink.snapshot();
    EXPECT_EQ(f.width, 200);
    EXPECT_EQ(f.height, 150);
    EXPECT_EQ(mismatches(f, PixelFormat::canonical(), false), 0u);
    EXPECT_EQ(ev.requests.load(), p.auth ? 1 : 0);  // password requested only when needed
    const auto caps = client.capabilities();
    EXPECT_EQ(caps.security, p.auth ? SecurityScheme::VncAuth : SecurityScheme::None);
    EXPECT_FALSE(caps.encrypted);
    EXPECT_FALSE(caps.audio);
    EXPECT_FALSE(caps.files);
    EXPECT_TRUE(caps.resize);        // synthetic server advertises ExtendedDesktopSize
    EXPECT_TRUE(caps.remoteCursor);  // and sends a cursor shape
    EXPECT_EQ(f.cursor.width, 12);
    EXPECT_EQ(f.cursor.hotspotX, 2);
    EXPECT_EQ(f.name, "remotewm-synthetic");
    const auto st = client.stats();
    switch (p.encoding) {
        case 0:
            EXPECT_GT(st.rectsRaw, 0u);
            break;
        case 2:
            EXPECT_GT(st.rectsRre, 0u);
            break;
        case 5:
            EXPECT_GT(st.rectsHextile, 0u);
            break;
        case 16:
            EXPECT_GT(st.rectsZrle, 0u);
            break;
        case 7:
            EXPECT_GT(st.rectsTight, 0u);
            break;
        default:
            break;
    }
    client.stop();
    EXPECT_EQ(client.state(), SessionState::Closed);
}

INSTANTIATE_TEST_SUITE_P(All, HandshakeEncodingMatrix,
                         ::testing::Values(MatrixParam{"RFB 003.008\n", false, 0, "v38_none_raw"},
                                           MatrixParam{"RFB 003.008\n", true, 16, "v38_auth_zrle"},
                                           MatrixParam{"RFB 003.008\n", false, 5, "v38_none_hextile"},
                                           MatrixParam{"RFB 003.008\n", true, 7, "v38_auth_tight"},
                                           MatrixParam{"RFB 003.008\n", false, 2, "v38_none_rre"},
                                           MatrixParam{"RFB 003.007\n", false, 16, "v37_none_zrle"},
                                           MatrixParam{"RFB 003.007\n", true, 5, "v37_auth_hextile"},
                                           MatrixParam{"RFB 003.003\n", false, 7, "v33_none_tight"},
                                           MatrixParam{"RFB 003.003\n", true, 0, "v33_auth_raw"},
                                           MatrixParam{"RFB 003.889\n", true, 2, "v3889_auth_rre"}),
                         [](const auto& paramInfo) { return std::string(paramInfo.param.name); });

TEST(SyntheticServer, WrongPasswordIsAuthenticationFailed) {
    for (const char* version : {"RFB 003.008\n", "RFB 003.007\n", "RFB 003.003\n"}) {
        SyntheticServerOptions opt;
        opt.version = version;
        opt.vncAuth = true;
        opt.password = "rightpw";
        SyntheticServer server(opt);
        ASSERT_TRUE(server.start());
        MemoryFrameSink sink;
        Events ev;
        ev.password = "wrongpw";
        Client client(configFor(server), sink, ev);
        ASSERT_TRUE(client.start().has_value());
        EXPECT_FALSE(client.waitForState(SessionState::Running, ms(5000)));
        EXPECT_EQ(client.state(), SessionState::Failed);
        EXPECT_EQ(client.failure().kind, FailureKind::AuthenticationFailed) << version;
        EXPECT_EQ(client.failure().error.code, remotewm::ErrorCode::Unauthenticated);
    }
}

TEST(SyntheticServer, DefaultEncodingPreferenceUsesTightPlusCopyRect) {
    SyntheticServerOptions opt;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    Client client(configFor(server), sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(5000))) << client.failure().error.message;
    EXPECT_EQ(mismatches(sink.snapshot(), PixelFormat::canonical(), true), 0u);
    ASSERT_TRUE(eventually([&] { return client.stats().rectsCopy == 1; }));
    EXPECT_GT(client.stats().rectsTight, 0u);
}

struct FormatParam {
    PixelFormat format;
    std::int32_t encoding;
    const char* name;
};
class NativeFormatMatrix : public ::testing::TestWithParam<FormatParam> {};

// "Server-selected format fallback" (design §26.3): keep the server's native format and convert.
TEST_P(NativeFormatMatrix, ConvertsServerNativeFormat) {
    const auto p = GetParam();
    SyntheticServerOptions opt;
    opt.nativeFormat = p.format;
    opt.forceEncoding = p.encoding;
    opt.width = 160;
    opt.height = 120;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    auto cfg = configFor(server);
    cfg.session.requestCanonicalFormat = false;
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(5000))) << client.failure().error.message;
    EXPECT_EQ(mismatches(sink.snapshot(), p.format, false), 0u);
    EXPECT_EQ(client.capabilities().wireFormat, p.format);
    for (const auto& e : server.events())
        EXPECT_NE(e.kind, InputEvent::Kind::SetPixelFormat);
}

namespace {
PixelFormat rgbx32be() {
    PixelFormat p;
    p.bigEndian = true;
    p.redShift = 24;
    p.greenShift = 16;
    p.blueShift = 8;  // colour in the high three bytes: exercises the "high" CPIXEL rule
    return p;
}
PixelFormat rgb30() {
    PixelFormat p;
    p.depth = 30;
    p.redMax = p.greenMax = p.blueMax = 1023;
    p.redShift = 20;
    p.greenShift = 10;
    p.blueShift = 0;
    return p;
}
}  // namespace

INSTANTIATE_TEST_SUITE_P(
    All, NativeFormatMatrix,
    ::testing::Values(FormatParam{PixelFormat::rgb565(false), 0, "rgb565le_raw"},
                      FormatParam{PixelFormat::rgb565(true), 16, "rgb565be_zrle"},
                      FormatParam{PixelFormat::rgb565(true), 5, "rgb565be_hextile"},
                      FormatParam{PixelFormat::rgb565(false), 7, "rgb565le_tight"},
                      FormatParam{PixelFormat::bgr233(), 16, "bgr233_zrle"},
                      FormatParam{PixelFormat::bgr233(), 2, "bgr233_rre"}, FormatParam{rgbx32be(), 16, "rgbx32be_zrle"},
                      FormatParam{rgbx32be(), 7, "rgbx32be_tight"}, FormatParam{rgbx32be(), 5, "rgbx32be_hextile"},
                      FormatParam{rgb30(), 16, "rgb30_zrle"}, FormatParam{rgb30(), 7, "rgb30_tight"}),
    [](const auto& paramInfo) { return std::string(paramInfo.param.name); });

TEST(SyntheticServer, InputEventsClipboardBellAndResize) {
    SyntheticServerOptions opt;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    Client client(configFor(server), sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(5000)));
    client.sendKey(0xFFE1, true);
    client.sendKey(0x41, true);
    client.sendPointer(10, 20, 1);
    client.releaseAll();
    // Extended clipboard: an announcement replaces the previous one, so let each exchange finish.
    ASSERT_TRUE(eventually([&] { return client.capabilities().clipboardUtf8; }));
    client.clientCutText("h\xC3\xA9llo");
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.cutText == "echo:h\xC3\xA9llo"; }, ms(5000)));
    client.clientCutText("bell");
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.bells == 1 && s.cutText == "echo:h\xC3\xA9llo"; }, ms(5000)));
    std::vector<InputEvent> keys, pointers;
    for (const auto& e : server.events()) {
        if (e.kind == InputEvent::Kind::Key)
            keys.push_back(e);
        if (e.kind == InputEvent::Kind::Pointer)
            pointers.push_back(e);
    }
    ASSERT_EQ(keys.size(), 4u);
    EXPECT_EQ(keys[0].keysym, 0xFFE1u);
    EXPECT_TRUE(keys[0].down);
    EXPECT_EQ(keys[1].keysym, 0x41u);
    EXPECT_FALSE(keys[2].down);  // releaseAll released both
    EXPECT_FALSE(keys[3].down);
    ASSERT_EQ(pointers.size(), 2u);
    EXPECT_EQ(pointers[0].x, 10);
    EXPECT_EQ(pointers[0].y, 20);
    EXPECT_EQ(pointers[0].buttons, 1);
    EXPECT_EQ(pointers[1].buttons, 0);

    // Client-initiated resize via SetDesktopSize / ExtendedDesktopSize.
    ASSERT_TRUE(eventually([&] { return client.capabilities().resize; }));
    client.requestDesktopSize(400, 300);
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.width == 400 && s.height == 300; }, ms(5000)));
    EXPECT_EQ(mismatches(sink.snapshot(), PixelFormat::canonical(), true), 0u);
    {
        std::lock_guard lock(ev.mu);
        ASSERT_EQ(ev.resizes.size(), 1u);
        EXPECT_TRUE(ev.resizes[0].first);
    }
    EXPECT_EQ(client.capabilities().width, 400);
}

TEST(SyntheticServer, ExtendedClipboardUtf8RoundTripAndLatin1Fallback) {
    const std::string text =
        "za\xC5\xBC\xC3\xB3\xC5\x82\xC4\x87 \xE2\x9C\x93\nsecond line";  // not representable in Latin-1
    {
        SyntheticServerOptions opt;
        SyntheticServer server(opt);
        ASSERT_TRUE(server.start());
        MemoryFrameSink sink;
        Events ev;
        Client client(configFor(server), sink, ev);
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(eventually([&] { return client.capabilities().clipboardUtf8; })) << client.failure().error.message;
        client.clientCutText(text);
        ASSERT_TRUE(sink.waitFor([&](const auto& s) { return s.cutText == "echo:" + text; }, ms(5000)))
            << sink.snapshot().cutText;
        bool seen = false;
        for (const auto& e : server.events())
            seen = seen || (e.kind == InputEvent::Kind::CutText && e.text == text);
        EXPECT_TRUE(seen);
        client.clientCutText("bell");  // a second exchange on the same connection
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.bells == 1; }, ms(5000)));
        EXPECT_EQ(client.state(), SessionState::Running);
    }
    {
        SyntheticServerOptions opt;
        opt.extendedClipboard = false;  // a server without the extension: Latin-1 with '?' substitution, as before
        SyntheticServer server(opt);
        ASSERT_TRUE(server.start());
        MemoryFrameSink sink;
        Events ev;
        Client client(configFor(server), sink, ev);
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(5000)));
        client.clientCutText("h\xC3\xA9llo \xE2\x9C\x93");
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.cutText == "echo:h\xC3\xA9llo ?"; }, ms(5000)))
            << sink.snapshot().cutText;
        EXPECT_FALSE(client.capabilities().clipboardUtf8);
    }
}

TEST(SyntheticServer, TightJpegDecodedOnlyWhenAdvertised) {
    if (!SyntheticServer::jpegSupported() || !jpegAvailable())
        GTEST_SKIP() << "built without libturbojpeg";
    SyntheticServerOptions opt;
    opt.tightJpeg = true;
    opt.forceEncoding = 7;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    {
        MemoryFrameSink sink;
        Events ev;
        Client client(configFor(server), sink, ev);  // default encodings: Tight + JPEG quality level 8
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(5000)))
            << client.failure().error.message;
        EXPECT_EQ(client.capabilities().jpegQualityLevel, 8);
        // Stats are published after the read batch that delivered the frame: wait for them.
        EXPECT_TRUE(eventually([&] { return client.stats().rectsTightJpeg > 0; }));
        EXPECT_GT(server.jpegRectsSent(), 0u);
        // Lossy but close: quality 95, no chroma subsampling.
        const auto f = sink.snapshot();
        ASSERT_EQ(f.width, 320);
        double sum = 0;
        unsigned worst = 0;
        for (std::uint32_t y = 0; y < f.height; ++y)
            for (std::uint32_t x = 0; x < f.width; ++x) {
                const Bgra got = f.at(x, y), want = patternPixel(x, y, f.width, f.height, 0);
                EXPECT_EQ(got >> 24, 0xFFu);
                for (int sh : {0, 8, 16}) {
                    const unsigned d = static_cast<unsigned>(
                        std::abs(static_cast<int>((got >> sh) & 0xFF) - static_cast<int>((want >> sh) & 0xFF)));
                    sum += d;
                    worst = std::max(worst, d);
                }
                if (::testing::Test::HasFailure())
                    return;
            }
        const double mean = sum / (3.0 * f.width * f.height);
        std::printf("[synthetic/jpeg] jpeg rects=%llu mean abs error=%.3f worst=%u\n",
                    static_cast<unsigned long long>(client.stats().rectsTightJpeg), mean, worst);
        EXPECT_LT(mean, 3.0);
        EXPECT_EQ(client.state(), SessionState::Running);
    }
    {
        MemoryFrameSink sink;
        Events ev;
        auto cfg = configFor(server);
        cfg.session.jpegQuality = -1;  // lossless only: the same server must not send JPEG
        Client client(cfg, sink, ev);
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(5000)))
            << client.failure().error.message;
        EXPECT_EQ(client.capabilities().jpegQualityLevel, -1);
        EXPECT_TRUE(eventually([&] { return client.stats().rectsTight > 0; }));
        EXPECT_EQ(client.stats().rectsTightJpeg, 0u);
        EXPECT_EQ(mismatches(sink.snapshot(), PixelFormat::canonical(), false), 0u);
    }
}

TEST(SyntheticServer, TargetFpsCapsUpdateRequestRate) {
    SyntheticServerOptions opt;
    opt.animate = true;  // the pattern changes every 100 ms: an unpaced client requests ~10 updates/s
    opt.forceEncoding = 16;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    Client client(configFor(server), sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 3; }, ms(5000)));
    auto requests = [&] {
        std::size_t n = 0;
        for (const auto& e : server.events())
            n += e.kind == InputEvent::Kind::UpdateRequest;
        return n;
    };
    client.setTargetFps(3);
    std::this_thread::sleep_for(ms(500));  // let the new cadence settle
    auto before = requests();
    std::this_thread::sleep_for(ms(2000));
    const auto paced = requests() - before;
    EXPECT_LE(paced, 8u) << "3 fps target over 2 s";  // hard upper bound: 6 + scheduling slack
    EXPECT_GE(paced, 3u);
    client.setTargetFps(0);  // back to the focused default
    std::this_thread::sleep_for(ms(300));
    before = requests();
    std::this_thread::sleep_for(ms(2000));
    const auto free = requests() - before;
    EXPECT_GE(free, 12u) << "unpaced over 2 s";
    std::printf("[synthetic/fps] update requests in 2 s: target 3 fps -> %zu, default -> %zu\n", paced, free);
    EXPECT_EQ(client.state(), SessionState::Running);
}

TEST(SyntheticServer, ResizeRefusedIsReportedAndGeometryKept) {
    SyntheticServerOptions opt;
    opt.allowResize = false;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    Client client(configFor(server), sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(eventually([&] { return client.capabilities().resize; }));
    client.requestDesktopSize(400, 300);
    ASSERT_TRUE(eventually([&] {
        std::lock_guard lock(ev.mu);
        return ev.resizes.size() == 1;
    }));
    EXPECT_FALSE(ev.resizes[0].first);
    EXPECT_EQ(client.capabilities().width, 320);
    EXPECT_EQ(client.state(), SessionState::Running);
}

// ---- every SetDesktopSize request is settled exactly once (DesktopSizeOutcome) ----
namespace {
struct ResizeRun {
    std::vector<DesktopSizeOutcome> outcomes;
    Capabilities caps;
    SessionState state = SessionState::Idle;
    std::size_t setDesktopSizeSeen = 0;
};
// Connects, requests 400x300 once the handshake settled, waits for the outcome, then lingers to catch duplicates.
ResizeRun requestOnce(SyntheticServerOptions opt, ms timeout = ms(5000), bool waitForResizeCap = true) {
    ResizeRun run;
    SyntheticServer server(opt);
    EXPECT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    auto cfg = configFor(server);
    cfg.session.desktopSizeTimeout = timeout;
    Client client(cfg, sink, ev);
    EXPECT_TRUE(client.start().has_value());
    EXPECT_TRUE(client.waitForState(SessionState::Running, ms(5000)));
    if (waitForResizeCap) {
        EXPECT_TRUE(eventually([&] { return client.capabilities().resize; }));
    } else {
        EXPECT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(5000)));
    }
    client.requestDesktopSize(400, 300);
    EXPECT_TRUE(eventually([&] { return !ev.settled().empty(); }, timeout + ms(5000)));
    std::this_thread::sleep_for(ms(150));
    run.outcomes = ev.settled();
    run.caps = client.capabilities();
    run.state = client.state();
    for (const auto& e : server.events())
        run.setDesktopSizeSeen += e.kind == InputEvent::Kind::SetDesktopSize;
    return run;
}
}  // namespace

TEST(SyntheticServerResize, AcceptedRequestSettlesAppliedWithTheNewSize) {
    const auto run = requestOnce({});
    ASSERT_EQ(run.outcomes.size(), 1u);
    EXPECT_TRUE(run.outcomes[0].applied);
    EXPECT_TRUE(run.outcomes[0].status.has_value());
    EXPECT_EQ(run.outcomes[0].width, 400);
    EXPECT_EQ(run.outcomes[0].height, 300);
    EXPECT_EQ(run.caps.width, 400);
    EXPECT_EQ(run.setDesktopSizeSeen, 1u);
}

TEST(SyntheticServerResize, RefusalStatusesMapToDistinctErrors) {
    const std::pair<std::uint16_t, remotewm::ErrorCode> cases[] = {{1, remotewm::ErrorCode::PermissionDenied},
                                                                   {2, remotewm::ErrorCode::ResourceExhausted},
                                                                   {3, remotewm::ErrorCode::InvalidArgument},
                                                                   {9, remotewm::ErrorCode::Unknown}};
    for (const auto& [status, code] : cases) {
        SyntheticServerOptions opt;
        opt.allowResize = false;
        opt.resizeRefusalStatus = status;
        const auto run = requestOnce(opt);
        ASSERT_EQ(run.outcomes.size(), 1u) << status;
        EXPECT_FALSE(run.outcomes[0].applied);
        ASSERT_FALSE(run.outcomes[0].status.has_value());
        EXPECT_EQ(run.outcomes[0].status.error().code, code) << status;
        EXPECT_EQ(run.outcomes[0].serverStatus, status);
        EXPECT_EQ(run.outcomes[0].width, 320);
        EXPECT_EQ(run.outcomes[0].height, 240);
        EXPECT_EQ(run.caps.width, 320);
        EXPECT_EQ(run.state, SessionState::Running);
    }
}

TEST(SyntheticServerResize, ServerWithoutExtendedDesktopSizeIsUnsupportedAndNothingIsSent) {
    SyntheticServerOptions opt;
    opt.extendedDesktopSize = false;
    const auto run = requestOnce(opt, ms(5000), false);
    EXPECT_FALSE(run.caps.resize);
    ASSERT_EQ(run.outcomes.size(), 1u);
    EXPECT_FALSE(run.outcomes[0].applied);
    ASSERT_FALSE(run.outcomes[0].status.has_value());
    EXPECT_EQ(run.outcomes[0].status.error().code, remotewm::ErrorCode::Unsupported);
    EXPECT_EQ(run.outcomes[0].width, 320);
    EXPECT_EQ(run.outcomes[0].height, 240);
    EXPECT_EQ(run.setDesktopSizeSeen, 0u);
}

TEST(SyntheticServerResize, ServerThatNeverAnswersTimesOutAndTheSessionSurvives) {
    SyntheticServerOptions opt;
    opt.ignoreSetDesktopSize = true;
    const auto t0 = std::chrono::steady_clock::now();
    const auto run = requestOnce(opt, ms(400));
    const auto took = std::chrono::steady_clock::now() - t0;
    ASSERT_EQ(run.outcomes.size(), 1u);
    EXPECT_FALSE(run.outcomes[0].applied);
    ASSERT_FALSE(run.outcomes[0].status.has_value());
    EXPECT_EQ(run.outcomes[0].status.error().code, remotewm::ErrorCode::Timeout);
    EXPECT_EQ(run.outcomes[0].width, 320);
    EXPECT_EQ(run.outcomes[0].height, 240);
    EXPECT_EQ(run.setDesktopSizeSeen, 1u);  // it was asked
    EXPECT_EQ(run.state, SessionState::Running);
    EXPECT_GE(took, ms(400));
}

TEST(SyntheticServerResize, ServerGrantingAnotherSizeIsNotReportedAsApplied) {
    SyntheticServerOptions opt;
    opt.resizeGrantWidth = 384;
    opt.resizeGrantHeight = 288;
    const auto run = requestOnce(opt);
    ASSERT_EQ(run.outcomes.size(), 1u);
    EXPECT_FALSE(run.outcomes[0].applied);
    ASSERT_FALSE(run.outcomes[0].status.has_value());
    EXPECT_EQ(run.outcomes[0].status.error().code, remotewm::ErrorCode::Unavailable);
    EXPECT_EQ(run.outcomes[0].width, 384);
    EXPECT_EQ(run.outcomes[0].height, 288);
    EXPECT_EQ(run.caps.width, 384);
}

TEST(SyntheticServer, ServerResizeMidStreamIsFollowed) {
    SyntheticServerOptions opt;
    opt.misbehave = Misbehaviour::ResizeMidStream;
    opt.forceEncoding = 16;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    Client client(configFor(server), sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(
        sink.waitFor([](const auto& s) { return s.width == 160 && s.height == 120 && s.frames >= 3; }, ms(5000)))
        << client.failure().error.message;
    EXPECT_EQ(mismatches(sink.snapshot(), PixelFormat::canonical(), false), 0u);
    EXPECT_EQ(client.state(), SessionState::Running);
}

TEST(SyntheticServer, ContinuousUpdatesPushFramesWithoutRequestsWhileFocused) {
    // docs/performance/latency.md: with ContinuousUpdates + Fence the server pushes updates; the focused tile sends
    // no FramebufferUpdateRequest per frame. Other tiers go back to request pacing (frame-rate caps).
    SyntheticServerOptions opt;
    opt.animate = true;  // a new frame every 100 ms
    opt.forceEncoding = 16;
    opt.sendExtensionMessages = true;  // announces EndOfContinuousUpdates (+ a fence, xvp)
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    Client client(configFor(server), sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 3; }, ms(5000)));
    auto requests = [&] {
        std::size_t n = 0;
        for (const auto& e : server.events())
            n += e.kind == InputEvent::Kind::UpdateRequest;
        return n;
    };
    std::this_thread::sleep_for(ms(300));
    auto before = requests();
    auto framesBefore = sink.snapshot().frames;
    std::this_thread::sleep_for(ms(2000));
    EXPECT_LE(requests() - before, 1u) << "pushed updates need no per-frame request";
    EXPECT_GE(sink.snapshot().frames - framesBefore, 12u) << "~20 frames pushed in 2 s";
    client.setVisibilityTier(VisibilityTier::Visible);  // capped tier: back to requests
    std::this_thread::sleep_for(ms(500));
    before = requests();
    std::this_thread::sleep_for(ms(2000));
    EXPECT_GE(requests() - before, 3u) << "request pacing resumed after EndOfContinuousUpdates";
    EXPECT_EQ(client.state(), SessionState::Running);
}

TEST(SyntheticServer, AnimatedPatternAtTiers) {
    SyntheticServerOptions opt;
    opt.animate = true;
    opt.forceEncoding = 16;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    Client client(configFor(server), sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 4; }, ms(5000)));  // focused: ~10 fps source
    client.setVisibilityTier(VisibilityTier::Hidden);
    std::this_thread::sleep_for(ms(300));
    const auto before = sink.snapshot().frames;
    std::this_thread::sleep_for(ms(500));
    EXPECT_LE(sink.snapshot().frames, before + 1);     // suppressed while hidden
    EXPECT_EQ(client.state(), SessionState::Running);  // transport kept alive
    client.setVisibilityTier(VisibilityTier::Focused);
    ASSERT_TRUE(sink.waitFor([&](const auto& s) { return s.frames >= before + 3; }, ms(5000)));  // reveal resumes
}

struct MisParam {
    Misbehaviour mis;
    FailureKind expected;
    const char* name;
};
class MisbehaviourTable : public ::testing::TestWithParam<MisParam> {};

TEST_P(MisbehaviourTable, FailsCleanly) {
    const auto p = GetParam();
    if ((p.mis == Misbehaviour::JpegWrongSize || p.mis == Misbehaviour::JpegTruncated) &&
        !(SyntheticServer::jpegSupported() && jpegAvailable()))
        GTEST_SKIP() << "built without libturbojpeg";
    SyntheticServerOptions opt;
    opt.misbehave = p.mis;
    SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    MemoryFrameSink sink;
    Events ev;
    auto cfg = configFor(server);
    cfg.session.handshakeTimeout = ms(400);
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(eventually([&] { return client.state() == SessionState::Failed; }, ms(8000)));
    EXPECT_EQ(client.failure().kind, p.expected) << client.failure().error.message;
    EXPECT_FALSE(client.failure().error.message.empty());
    client.stop();
}

INSTANTIATE_TEST_SUITE_P(
    All, MisbehaviourTable,
    ::testing::Values(MisParam{Misbehaviour::OversizedRect, FailureKind::ProtocolViolation, "oversized_rect"},
                      MisParam{Misbehaviour::TruncatedStream, FailureKind::ConnectionLost, "truncated_stream"},
                      MisParam{Misbehaviour::HugeCutText, FailureKind::ConnectionLost,
                               "huge_cut_text_skipped_then_eof"},
                      MisParam{Misbehaviour::ZlibBomb, FailureKind::ProtocolViolation, "zlib_bomb"},
                      MisParam{Misbehaviour::HugeDimensions, FailureKind::LimitExceeded, "huge_dimensions"},
                      MisParam{Misbehaviour::HugeName, FailureKind::LimitExceeded, "huge_name"},
                      MisParam{Misbehaviour::UnknownSecurity, FailureKind::UnsupportedSecurity, "unknown_security"},
                      MisParam{Misbehaviour::GarbageVersion, FailureKind::UnsupportedVersion, "garbage_version"},
                      MisParam{Misbehaviour::StallHandshake, FailureKind::Timeout, "stalled_handshake_times_out"},
                      MisParam{Misbehaviour::JpegWrongSize, FailureKind::ProtocolViolation, "jpeg_wrong_size"},
                      MisParam{Misbehaviour::JpegTruncated, FailureKind::ProtocolViolation, "jpeg_truncated"}),
    [](const auto& paramInfo) { return std::string(paramInfo.param.name); });

TEST(ClientLifecycle, ConnectFailureIsDistinct) {
    MemoryFrameSink sink;
    Events ev;
    ClientConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 1;  // nothing listens here
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(eventually([&] { return client.state() == SessionState::Failed; }));
    EXPECT_EQ(client.failure().kind, FailureKind::ConnectFailed);
}
