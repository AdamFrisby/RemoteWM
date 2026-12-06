// Integration tests against a real TigerVNC Xvnc (GPL, run as a separate process only).
// Verifies connect, framebuffer content, key + pointer injection, ExtendedDesktopSize resize,
// VNC authentication and the VeNCrypt TLS paths. Skipped when Xvnc is not installed.
#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#include "remotewm/rfb/client.h"
#include "remotewm/rfb/des.h"
#include "remotewm/rfb/memory_sink.h"

using namespace remotewm::rfb;
using ms = std::chrono::milliseconds;
namespace fs = std::filesystem;

namespace {

struct Events : ISessionEvents {
    std::string password;
    std::string pin;  // accept only this fingerprint when set
    bool acceptAny = false;
    std::mutex mu;
    std::string seenFingerprint;
    std::vector<std::pair<bool, std::uint16_t>> resizes;
    bool requestCredentials(const CredentialRequest&, Credentials& out) override {
        out.password.assign(password.data(), password.size());
        return true;
    }
    bool verifyServerCertificate(const CertificateInfo& info) override {
        std::lock_guard lock(mu);
        seenFingerprint = info.sha256Fingerprint;
        return acceptAny || (!pin.empty() && pin == info.sha256Fingerprint);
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

template <typename Pred>
bool eventually(Pred p, ms timeout = ms(10000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (p())
            return true;
        std::this_thread::sleep_for(ms(20));
    }
    return p();
}

std::string run(const std::string& cmd) {
    std::string out;
    FILE* f = ::popen(cmd.c_str(), "r");
    if (!f)
        return out;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), f))
        out += buf;
    ::pclose(f);
    return out;
}

bool portOpen(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    const bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    ::close(fd);
    return ok;
}

class XvncTest : public ::testing::Test {
protected:
    fs::path dir_;
    std::vector<pid_t> pids_;
    int display_ = 0;
    std::uint16_t port_ = 0;
    static int counter_;

    void SetUp() override {
        if (::access("/usr/bin/Xvnc", X_OK) != 0)
            GTEST_SKIP() << "Xvnc not installed";
        display_ = 70 + (static_cast<int>(::getpid()) % 300) + counter_++;
        port_ = static_cast<std::uint16_t>(15900 + display_);
        dir_ = fs::temp_directory_path() /
               ("remotewm-xvnc-" + std::to_string(::getpid()) + "-" + std::to_string(display_));
        fs::create_directories(dir_);
    }
    void TearDown() override {
        for (pid_t p : pids_)
            ::kill(p, SIGTERM);
        for (pid_t p : pids_) {
            int st = 0;
            ::waitpid(p, &st, 0);
        }
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    std::string displayName() const { return ":" + std::to_string(display_); }

    pid_t spawn(std::vector<std::string> args, const std::string& logName) {
        const pid_t pid = ::fork();
        if (pid == 0) {
            const std::string log = (dir_ / logName).string();
            FILE* f = std::freopen(log.c_str(), "w", stderr);
            (void)f;
            f = std::freopen("/dev/null", "w", stdout);
            ::setenv("DISPLAY", displayName().c_str(), 1);
            std::vector<char*> argv;
            for (auto& a : args)
                argv.push_back(a.data());
            argv.push_back(nullptr);
            ::execvp(argv[0], argv.data());
            _exit(127);
        }
        pids_.push_back(pid);
        return pid;
    }

    bool startXvnc(const std::vector<std::string>& extra) {
        std::vector<std::string> args = {
            "Xvnc",    displayName(), "-rfbport", std::to_string(port_),     "-localhost",     "-geometry",
            "640x480", "-depth",      "24",       "-AcceptSetDesktopSize=1", "-AlwaysShared=1"};
        args.insert(args.end(), extra.begin(), extra.end());
        spawn(args, "xvnc.log");
        return eventually([&] { return portOpen(port_); }, ms(10000));
    }
    std::string xvncLog() const {
        std::ifstream f(dir_ / "xvnc.log");
        return std::string(std::istreambuf_iterator<char>(f), {});
    }

    // TigerVNC password file: the 8-byte password DES-encrypted under the well-known fixed
    // obfuscation key (with the same bit-reversal quirk as VNC authentication).
    std::string writePasswordFile(const std::string& password) {
        const std::uint8_t fixedKey[8] = {23, 82, 107, 6, 35, 78, 88, 7};
        std::uint8_t plain[16] = {0}, out[16];
        std::memcpy(plain, password.data(), std::min<std::size_t>(password.size(), 8));
        vncAuthResponse(fixedKey, plain, out);
        const std::string path = (dir_ / "passwd").string();
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(out), 8);
        f.close();
        ::chmod(path.c_str(), 0600);
        return path;
    }

    ClientConfig config() const {
        ClientConfig cfg;
        cfg.host = "127.0.0.1";
        cfg.port = port_;
        return cfg;
    }
};
int XvncTest::counter_ = 0;

std::size_t countColour(const MemoryFrameSink::Snapshot& s, Bgra c) {
    std::size_t n = 0;
    for (Bgra p : s.pixels)
        n += p == c;
    return n;
}

}  // namespace

TEST_F(XvncTest, NoneAuthFramebufferInputAndResize) {
    ASSERT_TRUE(startXvnc({"-SecurityTypes", "None"})) << xvncLog();
    const std::string typed = (dir_ / "typed.txt").string();
    // A large xterm painted in a known colour; it also receives our key events (no WM: focus follows pointer).
    spawn({"xterm", "-bg", "#336699", "-fg", "#f0f0f0", "-geometry", "90x30+0+0", "-e", "sh", "-c",
           "read line; printf '%s' \"$line\" > '" + typed + "'; sleep 60"},
          "xterm.log");
    MemoryFrameSink sink;
    Events ev;
    auto cfg = config();
    cfg.session.policy.allowNone = true;
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(client.waitForState(SessionState::Running, ms(10000))) << client.failure().error.message;
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(10000)));
    {
        const auto s = sink.snapshot();
        EXPECT_EQ(s.width, 640);
        EXPECT_EQ(s.height, 480);
    }
    // Framebuffer content: the xterm background colour must show up exactly.
    ASSERT_TRUE(eventually([&] { return countColour(sink.snapshot(), 0xFF336699u) > 50000; }, ms(15000)))
        << "pixels of #336699: " << countColour(sink.snapshot(), 0xFF336699u);
    const auto caps = client.capabilities();
    EXPECT_EQ(caps.protocolMinor, 8);
    EXPECT_EQ(caps.security, SecurityScheme::None);
    EXPECT_FALSE(caps.encrypted);
    EXPECT_FALSE(caps.audio);
    EXPECT_FALSE(caps.files);
    std::printf("[xvnc] desktop=\"%s\" %ux%u colour-pixels=%zu\n", caps.desktopName.c_str(), caps.width, caps.height,
                countColour(sink.snapshot(), 0xFF336699u));

    // Pointer injection observed by the X server.
    client.sendPointer(123, 77, 0);
    const std::string env = "DISPLAY=" + displayName() + " ";
    ASSERT_TRUE(eventually([&] {
        return run(env + "xdotool getmouselocation 2>/dev/null").find("x:123 y:77") != std::string::npos;
    })) << run(env + "xdotool getmouselocation 2>&1");

    // Key injection observed by a real X client (xterm -> shell `read`).
    for (char ch : std::string("remotewm42ok")) {
        client.sendKey(static_cast<std::uint32_t>(ch), true);
        client.sendKey(static_cast<std::uint32_t>(ch), false);
    }
    client.sendKey(0xFF0D, true);  // XK_Return
    client.sendKey(0xFF0D, false);
    ASSERT_TRUE(eventually([&] {
        std::ifstream f(typed);
        std::string line;
        std::getline(f, line);
        return line == "remotewm42ok";
    })) << "typed file: "
        << run("cat '" + typed + "' 2>&1");

    // Resize via ExtendedDesktopSize / SetDesktopSize.
    ASSERT_TRUE(eventually([&] { return client.capabilities().resize; }))
        << "server did not advertise ExtendedDesktopSize";
    client.requestDesktopSize(800, 600);
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.width == 800 && s.height == 600; }, ms(10000)));
    EXPECT_NE(run(env + "xdpyinfo 2>/dev/null | grep dimensions").find("800x600"), std::string::npos);
    {
        std::lock_guard lock(ev.mu);
        ASSERT_FALSE(ev.resizes.empty());
        EXPECT_TRUE(ev.resizes.back().first);
    }
    ASSERT_TRUE(eventually([&] { return !ev.settled().empty(); }));
    {
        const auto outcomes = ev.settled();
        ASSERT_EQ(outcomes.size(), 1u);
        EXPECT_TRUE(outcomes[0].applied);
        EXPECT_EQ(outcomes[0].width, 800);
        EXPECT_EQ(outcomes[0].height, 600);
    }
    ASSERT_TRUE(eventually([&] { return countColour(sink.snapshot(), 0xFF336699u) > 50000; }, ms(15000)));
    const auto st = client.stats();
    std::printf(
        "[xvnc] frames=%llu rects=%llu tight=%llu zrle=%llu hextile=%llu raw=%llu copy=%llu bytes_in=%llu cursor=%d\n",
        static_cast<unsigned long long>(st.frames), static_cast<unsigned long long>(st.rects),
        static_cast<unsigned long long>(st.rectsTight), static_cast<unsigned long long>(st.rectsZrle),
        static_cast<unsigned long long>(st.rectsHextile), static_cast<unsigned long long>(st.rectsRaw),
        static_cast<unsigned long long>(st.rectsCopy), static_cast<unsigned long long>(st.bytesIn),
        client.capabilities().remoteCursor);
    EXPECT_EQ(client.state(), SessionState::Running);
}

// The administrator forbids client-initiated resizes: the request is settled as a refusal, the desktop
// keeps its size and the session stays up.
TEST_F(XvncTest, SetDesktopSizeRefusedByServerPolicyIsSettledAsFailure) {
    ASSERT_TRUE(startXvnc({"-SecurityTypes", "None", "-AcceptSetDesktopSize=0"})) << xvncLog();
    MemoryFrameSink sink;
    Events ev;
    ClientConfig cfg;
    cfg.port = port_;
    cfg.session.policy.allowNone = true;
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(client.waitForState(SessionState::Running, ms(10000))) << client.failure().error.message << "\n"
                                                                       << xvncLog();
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(10000)));
    ASSERT_TRUE(eventually([&] { return client.capabilities().resize; }, ms(3000)))
        << "Xvnc stopped advertising ExtendedDesktopSize";
    client.requestDesktopSize(800, 600);
    ASSERT_TRUE(eventually([&] { return !ev.settled().empty(); })) << "no outcome for a refused SetDesktopSize\n"
                                                                   << xvncLog();
    std::this_thread::sleep_for(ms(200));
    const auto outcomes = ev.settled();
    ASSERT_EQ(outcomes.size(), 1u);
    EXPECT_FALSE(outcomes[0].applied);
    ASSERT_FALSE(outcomes[0].status.has_value());
    EXPECT_EQ(outcomes[0].status.error().code, remotewm::ErrorCode::PermissionDenied);
    EXPECT_EQ(outcomes[0].serverStatus, 1);  // "administratively prohibited"
    EXPECT_EQ(outcomes[0].width, 640);
    EXPECT_EQ(outcomes[0].height, 480);
    EXPECT_EQ(client.capabilities().width, 640);
    EXPECT_EQ(client.state(), SessionState::Running);
    const std::string env = "DISPLAY=" + displayName() + " ";
    EXPECT_NE(run(env + "xdpyinfo 2>/dev/null | grep dimensions").find("640x480"), std::string::npos);
}

class XvncEncodings : public XvncTest, public ::testing::WithParamInterface<std::int32_t> {};

// Each real encoding against a real server must reproduce the same pixels.
TEST_P(XvncEncodings, EachEncodingDecodesRealServerOutput) {
    ASSERT_TRUE(startXvnc({"-SecurityTypes", "None"})) << xvncLog();
    spawn({"xterm", "-bg", "#336699", "-fg", "#f0f0f0", "-geometry", "90x30+0+0", "-e", "sh", "-c",
           "ls -la /usr/bin | head -25; sleep 60"},
          "xterm.log");
    MemoryFrameSink sink;
    Events ev;
    auto cfg = config();
    cfg.session.policy.allowNone = true;
    cfg.session.encodings = {GetParam(), encoding::CopyRect, encoding::DesktopSize, encoding::LastRect};
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(eventually([&] { return countColour(sink.snapshot(), 0xFF336699u) > 50000; }, ms(15000)))
        << client.failure().error.message;
    std::this_thread::sleep_for(ms(300));
    // Reference: a second connection using Raw only must see identical pixels.
    MemoryFrameSink rawSink;
    Events ev2;
    auto rawCfg = cfg;
    rawCfg.session.encodings = {encoding::Raw, encoding::DesktopSize};
    Client rawClient(rawCfg, rawSink, ev2);
    ASSERT_TRUE(rawClient.start().has_value());
    ASSERT_TRUE(eventually([&] { return countColour(rawSink.snapshot(), 0xFF336699u) > 50000; }, ms(15000)));
    ASSERT_TRUE(eventually([&] { return sink.snapshot().pixels == rawSink.snapshot().pixels; }, ms(5000)));
    const auto st = client.stats();
    switch (GetParam()) {
        case encoding::Tight:
            EXPECT_GT(st.rectsTight, 0u);
            break;
        case encoding::ZRLE:
            EXPECT_GT(st.rectsZrle, 0u);
            break;
        case encoding::Hextile:
            EXPECT_GT(st.rectsHextile, 0u);
            break;
        case encoding::RRE:
            EXPECT_GT(st.rectsRre + st.rectsRaw, 0u);
            break;
        default:
            EXPECT_GT(st.rectsRaw, 0u);
            break;
    }
    EXPECT_EQ(client.state(), SessionState::Running);
}
INSTANTIATE_TEST_SUITE_P(Real, XvncEncodings,
                         ::testing::Values(encoding::Raw, encoding::RRE, encoding::Hextile, encoding::ZRLE,
                                           encoding::Tight));

// Tight JPEG from a real server: TigerVNC only sends JPEG for photographic content, and only to a
// client that advertised a quality level. Compared against a lossless (Raw) view of the same screen.
TEST_F(XvncTest, TightJpegPhotographicContentMatchesLosslessView) {
    if (!jpegAvailable())
        GTEST_SKIP() << "engine built without libturbojpeg";
    ASSERT_TRUE(startXvnc({"-SecurityTypes", "None"})) << xvncLog();
    const std::string image = (dir_ / "plasma.png").string();
    const std::string env = "DISPLAY=" + displayName() + " ";
    run("convert -size 640x480 plasma:fractal -depth 8 '" + image + "' 2>&1");
    if (!fs::exists(image))
        GTEST_SKIP() << "ImageMagick cannot render the test image";
    spawn({"display", "-window", "root", image}, "display.log");

    auto distinctColours = [](const MemoryFrameSink::Snapshot& f) {
        std::vector<Bgra> px = f.pixels;
        std::sort(px.begin(), px.end());
        return static_cast<std::size_t>(std::unique(px.begin(), px.end()) - px.begin());
    };
    MemoryFrameSink rawSink;
    Events ev2;
    auto rawCfg = config();
    rawCfg.session.policy.allowNone = true;
    rawCfg.session.encodings = {encoding::Raw, encoding::DesktopSize};
    Client rawClient(rawCfg, rawSink, ev2);
    ASSERT_TRUE(rawClient.start().has_value());
    if (!eventually([&] { return distinctColours(rawSink.snapshot()) > 5000; }, ms(15000)))
        GTEST_SKIP() << "could not paint a photographic root window (colours: " << distinctColours(rawSink.snapshot())
                     << ")";

    MemoryFrameSink sink;
    Events ev;
    auto cfg = config();
    cfg.session.policy.allowNone = true;  // default encodings: Tight preferred, JPEG quality level 8
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(client.waitForState(SessionState::Running, ms(10000))) << client.failure().error.message;
    EXPECT_EQ(client.capabilities().jpegQualityLevel, 8);
    auto meanError = [&] {
        const auto a = sink.snapshot(), b = rawSink.snapshot();
        if (a.pixels.size() != b.pixels.size() || a.pixels.empty())
            return 1e9;
        double sum = 0;
        for (std::size_t i = 0; i < a.pixels.size(); ++i)
            for (int sh : {0, 8, 16})
                sum += std::abs(static_cast<int>((a.pixels[i] >> sh) & 0xFF) -
                                static_cast<int>((b.pixels[i] >> sh) & 0xFF));
        return sum / (3.0 * static_cast<double>(a.pixels.size()));
    };
    ASSERT_TRUE(eventually([&] { return client.stats().rectsTightJpeg > 0 && meanError() < 6.0; }, ms(15000)))
        << "jpeg rects=" << client.stats().rectsTightJpeg << " mean error=" << meanError() << " "
        << client.failure().error.message;
    const auto st = client.stats();
    std::printf("[xvnc/jpeg] tight rects=%llu of which jpeg=%llu, mean abs error vs raw=%.3f, colours=%zu\n",
                static_cast<unsigned long long>(st.rectsTight), static_cast<unsigned long long>(st.rectsTightJpeg),
                meanError(), distinctColours(rawSink.snapshot()));
    for (Bgra p : sink.snapshot().pixels)
        ASSERT_EQ(p >> 24, 0xFFu);
    EXPECT_EQ(client.state(), SessionState::Running);

    // Lossless-only client against the same screen: no JPEG, identical pixels.
    MemoryFrameSink exactSink;
    Events ev3;
    auto exactCfg = cfg;
    exactCfg.session.jpegQuality = -1;
    Client exact(exactCfg, exactSink, ev3);
    ASSERT_TRUE(exact.start().has_value());
    ASSERT_TRUE(eventually(
        [&] {
            return !exactSink.snapshot().pixels.empty() && exactSink.snapshot().pixels == rawSink.snapshot().pixels;
        },
        ms(15000)));
    EXPECT_EQ(exact.stats().rectsTightJpeg, 0u);
    EXPECT_GT(exact.stats().rectsTight, 0u);
}

// Extended clipboard against TigerVNC: UTF-8 text beyond Latin-1 in both directions, observed by real
// X clients (xterm pastes what we announce; we receive what is selected in an xterm).
TEST_F(XvncTest, ExtendedClipboardUtf8BothWays) {
    ASSERT_TRUE(
        startXvnc({"-SecurityTypes", "None", "-SendPrimary=1", "-SetPrimary=1", "-AcceptCutText=1", "-SendCutText=1"}))
        << xvncLog();
    const std::string pasted = (dir_ / "pasted.txt").string();
    const std::string toRemote =
        "za\xC5\xBC\xC3\xB3\xC5\x82\xC4\x87-\xE2\x9C\x93-gr\xC3\xBC\xC3\x9F"
        "e";  // "zażółć-✓-grüße"
    const std::string fromRemote =
        "\xC5\xBC\xC3\xB3\xC5\x82w-\xE2\x82\xAC-na\xC3\xAF"
        "f";  // "żółw-€-naïf"
    // Top xterm: every non-empty line typed/pasted into it lands in a file. Bottom xterm: shows a line to select.
    spawn({"env", "LC_ALL=C.UTF-8", "xterm", "-u8", "-bg", "#336699", "-fg", "#f0f0f0", "-geometry", "80x10+0+0", "-e",
           "sh", "-c", "while read line; do [ -n \"$line\" ] && printf '%s' \"$line\" > '" + pasted + "'; done"},
          "xterm-a.log");
    spawn({"env", "LC_ALL=C.UTF-8", "xterm", "-u8", "-bg", "#996633", "-fg", "#f0f0f0", "-geometry", "80x6+0+260", "-e",
           "sh", "-c", "printf '" + fromRemote + "'; sleep 120"},
          "xterm-b.log");
    MemoryFrameSink sink;
    Events ev;
    auto cfg = config();
    cfg.session.policy.allowNone = true;
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(client.waitForState(SessionState::Running, ms(10000))) << client.failure().error.message;
    ASSERT_TRUE(eventually([&] { return client.capabilities().clipboardUtf8; }))
        << "TigerVNC did not negotiate the extended clipboard";
    ASSERT_TRUE(eventually(
        [&] {
            return countColour(sink.snapshot(), 0xFF336699u) > 20000 &&
                   countColour(sink.snapshot(), 0xFF996633u) > 10000;
        },
        ms(15000)));

    // Controller -> remote: announce, then middle-click paste in the top xterm (X PRIMARY, owned by Xvnc
    // on our behalf); Xvnc asks us for the text only now.
    client.clientCutText(toRemote);
    auto pastedText = [&] {
        std::ifstream f(pasted);
        return std::string(std::istreambuf_iterator<char>(f), {});
    };
    ASSERT_TRUE(eventually(
        [&] {
            client.sendPointer(120, 60, 0);
            client.sendPointer(120, 60, 2);  // middle button
            client.sendPointer(120, 60, 0);
            std::this_thread::sleep_for(ms(150));
            client.sendKey(0xFF0D, true);
            client.sendKey(0xFF0D, false);
            std::this_thread::sleep_for(ms(150));
            return pastedText().find(toRemote) != std::string::npos;
        },
        ms(10000)))
        << "pasted: '" << pastedText() << "'\n"
        << xvncLog();
    std::printf("[xvnc/clipboard] remote application received %zu bytes of UTF-8 intact\n", toRemote.size());

    // Remote -> controller: triple-click selects the line in the bottom xterm; Xvnc announces it, we fetch it.
    auto rstrip = [](std::string t) {
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' '))
            t.pop_back();
        return t;
    };
    ASSERT_TRUE(eventually(
        [&] {
            for (int i = 0; i < 3; ++i) {
                client.sendPointer(60, 270, 1);
                client.sendPointer(60, 270, 0);
            }
            std::this_thread::sleep_for(ms(400));
            return rstrip(sink.snapshot().cutText) == fromRemote;
        },
        ms(10000)))
        << "cut text: '" << sink.snapshot().cutText << "'\n"
        << xvncLog();
    std::printf("[xvnc/clipboard] controller received \"%s\"\n", rstrip(sink.snapshot().cutText).c_str());
    EXPECT_EQ(client.state(), SessionState::Running);
}

// SetVisibility.target_fps against a real server that always has something new to send.
TEST_F(XvncTest, TargetFpsPacesARealBusyServer) {
    ASSERT_TRUE(startXvnc({"-SecurityTypes", "None"})) << xvncLog();
    spawn({"xterm", "-bg", "#336699", "-fg", "#f0f0f0", "-geometry", "90x30+0+0", "-e", "sh", "-c",
           "while :; do date +%s%N; done"},
          "xterm.log");
    MemoryFrameSink sink(false);
    Events ev;
    auto cfg = config();
    cfg.session.policy.allowNone = true;
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 5; }, ms(15000))) << client.failure().error.message;
    auto framesIn = [&](ms d) {
        const auto before = client.stats().frames;
        std::this_thread::sleep_for(d);
        return client.stats().frames - before;
    };
    const auto unpaced = framesIn(ms(2000));
    client.setTargetFps(5);
    std::this_thread::sleep_for(ms(500));
    const auto paced = framesIn(ms(2000));
    client.setTargetFps(0);
    std::this_thread::sleep_for(ms(300));
    const auto again = framesIn(ms(2000));
    std::printf("[xvnc/fps] frames in 2 s: default %llu, target 5 fps %llu, default again %llu\n",
                static_cast<unsigned long long>(unpaced), static_cast<unsigned long long>(paced),
                static_cast<unsigned long long>(again));
    EXPECT_GE(unpaced, 30u);  // the screen really is busy
    EXPECT_LE(paced, 12u);    // 10 expected; hard upper bound with slack
    EXPECT_GE(paced, 6u);
    EXPECT_GE(again, 30u);
    EXPECT_EQ(client.state(), SessionState::Running);
}

TEST_F(XvncTest, VncAuthRightAndWrongPassword) {
    const std::string pwFile = writePasswordFile("tiger42x");
    ASSERT_TRUE(startXvnc({"-SecurityTypes", "VncAuth", "-PasswordFile", pwFile})) << xvncLog();
    {
        MemoryFrameSink sink;
        Events ev;
        ev.password = "tiger42x";
        Client client(config(), sink, ev);
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(client.waitForState(SessionState::Running, ms(10000))) << client.failure().error.message << "\n"
                                                                           << xvncLog();
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(10000)));
        EXPECT_EQ(client.capabilities().security, SecurityScheme::VncAuth);
        EXPECT_TRUE(client.capabilities().legacyPasswordAuth);
        EXPECT_FALSE(client.capabilities().encrypted);
    }
    {
        MemoryFrameSink sink;
        Events ev;
        ev.password = "wrong";
        Client client(config(), sink, ev);
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(eventually([&] { return client.state() == SessionState::Failed; }));
        EXPECT_EQ(client.failure().kind, FailureKind::AuthenticationFailed) << client.failure().error.message;
    }
}

TEST_F(XvncTest, VeNCryptX509VncWithPinning) {
    const std::string cert = (dir_ / "cert.pem").string(), key = (dir_ / "key.pem").string();
    run("openssl req -x509 -newkey rsa:2048 -nodes -keyout '" + key + "' -out '" + cert +
        "' -subj /CN=localhost -days 2 2>&1");
    ASSERT_TRUE(fs::exists(cert));
    std::string expected = run("openssl x509 -in '" + cert + "' -noout -fingerprint -sha256");
    expected = expected.substr(expected.find('=') + 1);
    std::string fp;
    for (char c : expected)
        if (std::isxdigit(static_cast<unsigned char>(c)))
            fp.push_back(static_cast<char>(std::tolower(c)));
    ASSERT_EQ(fp.size(), 64u);
    const std::string pwFile = writePasswordFile("tiger42x");
    if (!startXvnc({"-SecurityTypes", "X509Vnc", "-X509Cert", cert, "-X509Key", key, "-PasswordFile", pwFile}))
        GTEST_SKIP() << "Xvnc in this image does not support X509Vnc: " << xvncLog();
    {
        MemoryFrameSink sink;
        Events ev;
        ev.password = "tiger42x";
        ev.pin = fp;  // correct pin
        Client client(config(), sink, ev);
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(client.waitForState(SessionState::Running, ms(10000))) << client.failure().error.message << "\n"
                                                                           << xvncLog();
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(10000)));
        const auto caps = client.capabilities();
        EXPECT_EQ(caps.security, SecurityScheme::X509Vnc);
        EXPECT_TRUE(caps.encrypted);
        EXPECT_TRUE(caps.serverIdentityVerified);
        EXPECT_EQ(ev.seenFingerprint, fp);
        client.sendPointer(50, 60, 0);
        const std::string env = "DISPLAY=" + displayName() + " ";
        EXPECT_TRUE(eventually(
            [&] { return run(env + "xdotool getmouselocation 2>/dev/null").find("x:50 y:60") != std::string::npos; }));
        std::printf("[xvnc-tls] security=%s encrypted=%d fingerprint=%s frames=%llu\n", toString(caps.security),
                    caps.encrypted, ev.seenFingerprint.c_str(), static_cast<unsigned long long>(client.stats().frames));
    }
    {
        MemoryFrameSink sink;
        Events ev;
        ev.password = "tiger42x";
        ev.pin = std::string(64, '0');  // changed/unknown identity: fail closed
        Client client(config(), sink, ev);
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(eventually([&] { return client.state() == SessionState::Failed; }));
        EXPECT_EQ(client.failure().kind, FailureKind::ServerIdentityRejected);
        EXPECT_EQ(client.failure().error.code, remotewm::ErrorCode::IdentityMismatch);
    }
}

TEST_F(XvncTest, VeNCryptAnonymousTlsVncRequiresOptIn) {
    const std::string pwFile = writePasswordFile("tiger42x");
    if (!startXvnc({"-SecurityTypes", "TLSVnc", "-PasswordFile", pwFile}))
        GTEST_SKIP() << "Xvnc does not support TLSVnc: " << xvncLog();
    {
        MemoryFrameSink sink;  // default policy refuses anonymous TLS
        Events ev;
        ev.password = "tiger42x";
        Client client(config(), sink, ev);
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(eventually([&] { return client.state() == SessionState::Failed; }));
        EXPECT_EQ(client.failure().kind, FailureKind::InsecureTransportRefused);
    }
    {
        MemoryFrameSink sink;
        Events ev;
        ev.password = "tiger42x";
        auto cfg = config();
        cfg.session.policy.allowAnonymousTls = true;
        Client client(cfg, sink, ev);
        ASSERT_TRUE(client.start().has_value());
        const bool ok = client.waitForState(SessionState::Running, ms(10000));
        if (!ok && client.failure().kind == FailureKind::TlsFailed)
            GTEST_SKIP() << "anonymous TLS cipher suites not interoperable with this OpenSSL/GnuTLS pair: "
                         << client.failure().error.message;
        ASSERT_TRUE(ok) << client.failure().error.message << "\n" << xvncLog();
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(10000)));
        EXPECT_TRUE(client.capabilities().encrypted);
        EXPECT_FALSE(client.capabilities().serverIdentityVerified);
        EXPECT_EQ(client.capabilities().security, SecurityScheme::TlsVnc);
    }
}
