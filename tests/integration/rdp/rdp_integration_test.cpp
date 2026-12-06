// Integration tests of remotewm::rdp::RdpEngine against a real RDP server (freerdp-shadow-cli on
// Xvfb, NLA). Environment is prepared by run_rdp_integration.sh. Test order matters only for
// the last test (it kills the server).
#include <gtest/gtest.h>
#include <signal.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#include "remotewm/base/log.h"
#include "remotewm/rdp/engine.h"

using namespace remotewm;
using namespace remotewm::rdp;
using namespace std::chrono_literals;

namespace {

std::string env(const char* k) {
    const char* v = std::getenv(k);
    return v ? v : "";
}

std::string sh(const std::string& cmd) {
    std::string out;
    if (FILE* f = popen(cmd.c_str(), "r")) {
        char buf[512];
        while (std::fgets(buf, sizeof buf, f))
            out += buf;
        pclose(f);
    }
    return out;
}
std::string slurp(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
template <typename F>
bool waitFor(F&& pred, std::chrono::milliseconds timeout = 10s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (pred())
            return true;
        std::this_thread::sleep_for(25ms);
    }
    return pred();
}

std::string g_fingerprint;  // learned by the first (trust-on-first-use) test

struct Session {
    MemoryFrameSink sink;
    std::mutex m;
    std::vector<ConnectionState> states;
    std::optional<RdpError> error;
    std::vector<CertificateInfo> certs;
    int credentialRequests = 0;
    int pointerShapes = 0;
    std::string remoteClip;
    std::string password = env("REMOTEWM_RDP_TEST_PASSWORD");
    CertDecision tofu = CertDecision::AcceptOnce;
    std::unique_ptr<RdpEngine> engine;

    RdpConnectParams params() const {
        RdpConnectParams p;
        p.host = env("REMOTEWM_RDP_TEST_HOST");
        p.port = static_cast<std::uint16_t>(std::atoi(env("REMOTEWM_RDP_TEST_PORT").c_str()));
        p.username = env("REMOTEWM_RDP_TEST_USER");
        p.width = 1024;
        p.height = 768;
        p.security = SecurityPolicy::NlaRequired;
        p.connectTimeoutMs = 5000;
        return p;
    }
    void start(const RdpConnectParams& p) {
        RdpCallbacks cb;
        cb.onState = [this](ConnectionState s, const std::optional<RdpError>& e) {
            std::lock_guard lk(m);
            states.push_back(s);
            if (e)
                error = e;
        };
        cb.onCredentials = [this](const CredentialRequest& r) -> std::optional<Credentials> {
            std::lock_guard lk(m);
            ++credentialRequests;
            Credentials c;
            c.username = r.usernameHint;
            c.password = SecureString(password);
            return c;
        };
        cb.onCertificate = [this](const CertificateInfo& c) {
            std::lock_guard lk(m);
            certs.push_back(c);
            return tofu;
        };
        cb.onPointerShape = [this](const PointerShape& s) {
            std::lock_guard lk(m);
            if (s.bgra.size() == static_cast<std::size_t>(s.width) * s.height * 4)
                ++pointerShapes;
        };
        engine = std::make_unique<RdpEngine>(sink, cb);
        auto st = engine->start(p);
        ASSERT_TRUE(st.has_value()) << st.error().message;
    }
    bool waitState(ConnectionState s, std::chrono::milliseconds t = 15s) {
        return waitFor([&] { return engine->state() == s; }, t);
    }
    // Waits until the engine left Connecting (either way).
    ConnectionState settle() {
        waitFor(
            [&] {
                auto s = engine->state();
                return s == ConnectionState::Connected || s == ConnectionState::Disconnected;
            },
            20s);
        return engine->state();
    }
    std::array<int, 3> rgbAt(std::uint32_t x, std::uint32_t y) {
        auto s = sink.snapshot();
        if (x >= s.width || y >= s.height)
            return {-1, -1, -1};
        const std::uint8_t* p = s.bgrx.data() + (static_cast<std::size_t>(y) * s.width + x) * 4;
        return {p[2], p[1], p[0]};
    }
    std::string errorText() {
        std::lock_guard lk(m);
        return error ? std::string(toString(error->error.code)) + "/" + toString(error->kind) + ": " +
                           error->error.message
                     : "none";
    }
};

bool near(const std::array<int, 3>& a, int r, int g, int b, int tol = 12) {
    return std::abs(a[0] - r) <= tol && std::abs(a[1] - g) <= tol && std::abs(a[2] - b) <= tol;
}

class RdpIntegration : public ::testing::Test {
protected:
    void SetUp() override {
        if (env("REMOTEWM_RDP_TEST_PORT").empty())
            GTEST_SKIP() << "run via run_rdp_integration.sh";
        log::setLevel(log::Level::Warn);
    }
};

}  // namespace

TEST_F(RdpIntegration, A_ConnectTofuFramebufferAndInput) {
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
    Session s;
    s.start(s.params());
    ASSERT_EQ(s.settle(), ConnectionState::Connected) << s.errorText();

    // certificate reported, credentials requested exactly once through the callback
    {
        std::lock_guard lk(s.m);
        ASSERT_EQ(s.certs.size(), 1u);
        EXPECT_EQ(s.certs[0].fingerprintSha256.size(), 64u);
        EXPECT_EQ(s.certs[0].pin, PinStatus::NoPin);
        EXPECT_EQ(s.credentialRequests, 1);
        g_fingerprint = s.certs[0].fingerprintSha256;
        ASSERT_GE(s.states.size(), 2u);
        EXPECT_EQ(s.states[0], ConnectionState::Connecting);
        EXPECT_EQ(s.states[1], ConnectionState::Connected);
    }
    const auto caps = s.engine->capabilities();
    EXPECT_TRUE(caps.securityProtocol == "nla" || caps.securityProtocol == "nla-ext") << caps.securityProtocol;
    EXPECT_EQ(caps.desktopWidth, 1024u);
    EXPECT_EQ(caps.desktopHeight, 768u);
    EXPECT_EQ(caps.colorDepth, 32u);
    EXPECT_FALSE(caps.audioPlayback);
    EXPECT_FALSE(caps.multiMonitor);
    EXPECT_EQ(caps.freerdpVersion.substr(0, 2), "3.");
    std::printf(
        "[caps] security=%s gfx=%d disp=%d clipboard=%d suppress=%d relmouse=%d unicode=%d hwheel=%d xbuttons=%d\n",
        caps.securityProtocol.c_str(), caps.gfxPipeline, caps.dynamicResolution, caps.clipboardText,
        caps.suppressOutput, caps.relativeMouse, caps.unicodeInput, caps.horizontalWheel, caps.extendedMouseButtons);

    // framebuffer: solid root colour #3366cc away from the xev window
    ASSERT_TRUE(waitFor([&] { return near(s.rgbAt(800, 600), 0x33, 0x66, 0xcc); }, 10s))
        << "pixel=" << s.rgbAt(800, 600)[0] << "," << s.rgbAt(800, 600)[1] << "," << s.rgbAt(800, 600)[2];
    EXPECT_GT(s.engine->metrics().frames, 0u);
    EXPECT_GT(s.engine->metrics().damageRects, 0u);
    EXPECT_EQ(s.engine->metrics().droppedRects, 0u);

    // damage: change the root colour remotely and observe the update
    const auto framesBefore = s.engine->metrics().frames;
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " cc3300");
    EXPECT_TRUE(waitFor([&] { return near(s.rgbAt(800, 600), 0xcc, 0x33, 0x00); }, 10s))
        << "pixel=" << s.rgbAt(800, 600)[0] << "," << s.rgbAt(800, 600)[1] << "," << s.rgbAt(800, 600)[2];
    EXPECT_GT(s.engine->metrics().frames, framesBefore);

    // mouse: absolute move observed by the X server
    ASSERT_TRUE(s.engine->sendMouseMove(123, 77));
    EXPECT_TRUE(waitFor([&] { return sh("xdotool getmouselocation").find("x:123 y:77") != std::string::npos; }, 5s))
        << sh("xdotool getmouselocation");

    // keyboard + button into the xev window (pointer focus; no WM running)
    const std::string xevLog = env("REMOTEWM_RDP_TEST_XEV_LOG");
    ASSERT_TRUE(s.engine->sendMouseMove(150, 120));
    std::this_thread::sleep_for(300ms);
    ASSERT_TRUE(s.engine->sendMouseButton(MouseButton::Left, true, 150, 120));
    ASSERT_TRUE(s.engine->sendMouseButton(MouseButton::Left, false, 150, 120));
    ASSERT_TRUE(s.engine->sendKey(0x1E, false, true));  // 'a'
    ASSERT_TRUE(s.engine->sendKey(0x1E, false, false));
    EXPECT_TRUE(waitFor(
        [&] {
            const std::string l = slurp(xevLog);
            return l.find("ButtonPress") != std::string::npos && l.find("keysym 0x61, a") != std::string::npos;
        },
        5s))
        << "xev log tail: " << sh("tail -30 " + xevLog);

    // held modifier is released by releaseAllKeys (M0.1 held-modifier release)
    ASSERT_TRUE(s.engine->sendKey(0x2A, false, true));  // left shift down, never released by "user"
    EXPECT_EQ(s.engine->pressedKeyCount(), 1u);
    EXPECT_TRUE(waitFor([&] { return slurp(xevLog).find("Shift_L") != std::string::npos; }, 5s));
    ASSERT_TRUE(s.engine->releaseAllKeys());
    EXPECT_EQ(s.engine->pressedKeyCount(), 0u);
    EXPECT_TRUE(waitFor(
        [&] {
            const std::string l = slurp(xevLog);
            const auto pos = l.rfind("KeyRelease");
            return pos != std::string::npos && l.find("Shift_L", pos) != std::string::npos;
        },
        5s))
        << "xev log tail: " << sh("tail -12 " + xevLog);

    // wheel is accepted; optional features answer honestly according to negotiated capabilities
    EXPECT_TRUE(s.engine->sendWheel(120, false, 150, 120));
    if (!s.engine->capabilities().dynamicResolution) {
        const std::vector<MonitorRequest> two{{Rect{0, 0, 800, 600}, true, 100}, {Rect{800, 0, 800, 600}, false, 100}};
        EXPECT_EQ(s.engine->requestMonitorLayout(two).error().code, ErrorCode::Unsupported);
    }
    auto rs = s.engine->requestResize(800, 600, 100, true);
    if (!caps.dynamicResolution && !s.engine->capabilities().dynamicResolution) {
        ASSERT_FALSE(rs);
        EXPECT_EQ(rs.error().code, ErrorCode::Unsupported);
    } else {
        std::printf("[disp] requestResize -> %s\n", rs ? "sent" : rs.error().message.c_str());
    }
    auto so = s.engine->setOutputSuppressed(true);
    EXPECT_EQ(so.has_value(), caps.suppressOutput);
    if (so) {
        EXPECT_TRUE(s.engine->setOutputSuppressed(false));
    }
    auto cl = s.engine->setClipboardText("remotewm clip \xE2\x82\xAC");
    EXPECT_EQ(cl.has_value(), s.engine->capabilities().clipboardText) << (cl ? "" : cl.error().message);
    if (!cl) {
        EXPECT_EQ(cl.error().code, ErrorCode::Unsupported);
    }

    EXPECT_EQ(s.engine->state(), ConnectionState::Connected);
    s.engine->stop();
    EXPECT_EQ(s.engine->state(), ConnectionState::Disconnected);
    EXPECT_FALSE(s.engine->lastError().has_value()) << s.errorText();  // user-requested stop is not an error
    const auto m = s.engine->metrics();
    std::printf("[metrics] frames=%llu rects=%llu bytes_in=%lld bytes_out=%lld pointer_shapes=%d\n",
                static_cast<unsigned long long>(m.frames), static_cast<unsigned long long>(m.damageRects),
                m.bytesIn ? static_cast<long long>(*m.bytesIn) : -1LL,
                m.bytesOut ? static_cast<long long>(*m.bytesOut) : -1LL, s.pointerShapes);
    EXPECT_EQ(s.engine->sendKey(0x1E, false, true).error().code, ErrorCode::Unavailable);
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
}

TEST_F(RdpIntegration, B_PinnedFingerprintMatches) {
    ASSERT_EQ(g_fingerprint.size(), 64u) << "needs test A";
    Session s;
    s.tofu = CertDecision::Reject;  // must be irrelevant when the pin matches
    auto p = s.params();
    p.pinnedCertSha256 = g_fingerprint;
    s.start(p);
    ASSERT_EQ(s.settle(), ConnectionState::Connected) << s.errorText();
    std::lock_guard lk(s.m);
    ASSERT_EQ(s.certs.size(), 1u);
    EXPECT_EQ(s.certs[0].pin, PinStatus::Match);
}

TEST_F(RdpIntegration, C_ChangedPinFailsClosedBeforeCredentials) {
    Session s;
    s.tofu = CertDecision::AcceptOnce;  // must NOT override a mismatch
    auto p = s.params();
    p.pinnedCertSha256 = std::string(64, '0');
    s.start(p);
    ASSERT_EQ(s.settle(), ConnectionState::Disconnected);
    std::lock_guard lk(s.m);
    ASSERT_TRUE(s.error.has_value());
    EXPECT_EQ(s.error->error.code, ErrorCode::IdentityMismatch) << s.error->error.message;
    EXPECT_EQ(s.error->kind, RdpErrorKind::Identity);
    ASSERT_EQ(s.certs.size(), 1u);
    EXPECT_EQ(s.certs[0].pin, PinStatus::Mismatch);
    EXPECT_EQ(s.certs[0].fingerprintSha256, g_fingerprint);
    EXPECT_EQ(s.credentialRequests, 0) << "credentials must not be replayed after an identity change";
    EXPECT_EQ(s.sink.snapshot().frames, 0u);
}

TEST_F(RdpIntegration, D_UntrustedUnknownCertificateRejected) {
    Session s;
    s.tofu = CertDecision::Reject;
    s.start(s.params());
    ASSERT_EQ(s.settle(), ConnectionState::Disconnected);
    std::lock_guard lk(s.m);
    ASSERT_TRUE(s.error.has_value());
    EXPECT_EQ(s.error->error.code, ErrorCode::PermissionDenied);  // unverified first use is not a mismatch
    EXPECT_EQ(s.error->kind, RdpErrorKind::Identity);
    EXPECT_EQ(s.credentialRequests, 0);
}

TEST_F(RdpIntegration, E_WrongPasswordIsAuthError) {
    Session s;
    s.password = "definitely-wrong";
    s.start(s.params());
    ASSERT_EQ(s.settle(), ConnectionState::Disconnected);
    std::lock_guard lk(s.m);
    ASSERT_TRUE(s.error.has_value());
    EXPECT_EQ(s.error->error.code, ErrorCode::Unauthenticated) << s.error->error.message;
    EXPECT_EQ(s.error->kind, RdpErrorKind::Authentication);
    EXPECT_EQ(s.credentialRequests, 1);
}

TEST_F(RdpIntegration, F_ConnectionRefusedIsNetworkError) {
    Session s;
    auto p = s.params();
    p.port = 1;
    s.start(p);
    ASSERT_EQ(s.settle(), ConnectionState::Disconnected);
    std::lock_guard lk(s.m);
    ASSERT_TRUE(s.error.has_value());
    EXPECT_EQ(s.error->error.code, ErrorCode::Unavailable) << s.error->error.message;
    EXPECT_EQ(s.error->kind, RdpErrorKind::Network);
}

TEST_F(RdpIntegration, G_StopDuringConnectDoesNotHang) {
    Session s;
    auto p = s.params();
    p.host = "10.255.255.1";  // blackhole
    s.start(p);
    std::this_thread::sleep_for(200ms);
    const auto t0 = std::chrono::steady_clock::now();
    s.engine->stop();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 8s);
    EXPECT_EQ(s.engine->state(), ConnectionState::Disconnected);
}

TEST_F(RdpIntegration, Z_SurvivesServerKill) {
    Session s;
    s.start(s.params());
    ASSERT_EQ(s.settle(), ConnectionState::Connected) << s.errorText();
    ASSERT_TRUE(waitFor([&] { return s.engine->metrics().frames > 0; }, 10s));
    const int pid = std::atoi(env("REMOTEWM_RDP_TEST_SERVER_PID").c_str());
    ASSERT_GT(pid, 1);
    ASSERT_EQ(::kill(pid, SIGKILL), 0);
    ASSERT_TRUE(s.waitState(ConnectionState::Disconnected, 15s));
    {
        std::lock_guard lk(s.m);
        ASSERT_TRUE(s.error.has_value());
        EXPECT_EQ(s.error->error.code, ErrorCode::Unavailable) << s.error->error.message;
        EXPECT_EQ(s.states.back(), ConnectionState::Disconnected);
    }
    EXPECT_EQ(s.engine->sendMouseMove(1, 1).error().code, ErrorCode::Unavailable);
    EXPECT_EQ(s.engine->pressedKeyCount(), 0u);
    s.engine->stop();  // idempotent after a remote disconnect
    s.engine.reset();  // clean destruction
    SUCCEED();
}
