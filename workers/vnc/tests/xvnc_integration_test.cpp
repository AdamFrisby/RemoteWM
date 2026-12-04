// Integration tests against a real TigerVNC Xvnc (GPL, run as a separate process only).
// Verifies connect, framebuffer content, key + pointer injection, ExtendedDesktopSize resize,
// VNC authentication and the VeNCrypt TLS paths. Skipped when Xvnc is not installed.
#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#include "rws/rfb/client.h"
#include "rws/rfb/des.h"
#include "rws/rfb/memory_sink.h"

using namespace rws::rfb;
using ms = std::chrono::milliseconds;
namespace fs = std::filesystem;

namespace {

struct Events : ISessionEvents {
    std::string password;
    std::string pin;          // accept only this fingerprint when set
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
};

template <typename Pred>
bool eventually(Pred p, ms timeout = ms(10000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (p()) return true;
        std::this_thread::sleep_for(ms(20));
    }
    return p();
}

std::string run(const std::string& cmd) {
    std::string out;
    FILE* f = ::popen(cmd.c_str(), "r");
    if (!f) return out;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), f)) out += buf;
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
        if (::access("/usr/bin/Xvnc", X_OK) != 0) GTEST_SKIP() << "Xvnc not installed";
        display_ = 70 + (static_cast<int>(::getpid()) % 300) + counter_++;
        port_ = static_cast<std::uint16_t>(15900 + display_);
        dir_ = fs::temp_directory_path() / ("rws-xvnc-" + std::to_string(::getpid()) + "-" + std::to_string(display_));
        fs::create_directories(dir_);
    }
    void TearDown() override {
        for (pid_t p : pids_) ::kill(p, SIGTERM);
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
            for (auto& a : args) argv.push_back(a.data());
            argv.push_back(nullptr);
            ::execvp(argv[0], argv.data());
            _exit(127);
        }
        pids_.push_back(pid);
        return pid;
    }

    bool startXvnc(const std::vector<std::string>& extra) {
        std::vector<std::string> args = {"Xvnc", displayName(), "-rfbport", std::to_string(port_), "-localhost", "-geometry", "640x480",
                                         "-depth", "24", "-AcceptSetDesktopSize=1", "-AlwaysShared=1"};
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
    for (Bgra p : s.pixels) n += p == c;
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
    ASSERT_TRUE(eventually([&] { return run(env + "xdotool getmouselocation 2>/dev/null").find("x:123 y:77") != std::string::npos; }))
        << run(env + "xdotool getmouselocation 2>&1");

    // Key injection observed by a real X client (xterm -> shell `read`).
    for (char ch : std::string("rws42ok")) {
        client.sendKey(static_cast<std::uint32_t>(ch), true);
        client.sendKey(static_cast<std::uint32_t>(ch), false);
    }
    client.sendKey(0xFF0D, true);  // XK_Return
    client.sendKey(0xFF0D, false);
    ASSERT_TRUE(eventually([&] {
        std::ifstream f(typed);
        std::string line;
        std::getline(f, line);
        return line == "rws42ok";
    })) << "typed file: " << run("cat '" + typed + "' 2>&1");

    // Resize via ExtendedDesktopSize / SetDesktopSize.
    ASSERT_TRUE(eventually([&] { return client.capabilities().resize; })) << "server did not advertise ExtendedDesktopSize";
    client.requestDesktopSize(800, 600);
    ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.width == 800 && s.height == 600; }, ms(10000)));
    EXPECT_NE(run(env + "xdpyinfo 2>/dev/null | grep dimensions").find("800x600"), std::string::npos);
    {
        std::lock_guard lock(ev.mu);
        ASSERT_FALSE(ev.resizes.empty());
        EXPECT_TRUE(ev.resizes.back().first);
    }
    ASSERT_TRUE(eventually([&] { return countColour(sink.snapshot(), 0xFF336699u) > 50000; }, ms(15000)));
    const auto st = client.stats();
    std::printf("[xvnc] frames=%llu rects=%llu tight=%llu zrle=%llu hextile=%llu raw=%llu copy=%llu bytes_in=%llu cursor=%d\n",
                static_cast<unsigned long long>(st.frames), static_cast<unsigned long long>(st.rects),
                static_cast<unsigned long long>(st.rectsTight), static_cast<unsigned long long>(st.rectsZrle),
                static_cast<unsigned long long>(st.rectsHextile), static_cast<unsigned long long>(st.rectsRaw),
                static_cast<unsigned long long>(st.rectsCopy), static_cast<unsigned long long>(st.bytesIn),
                client.capabilities().remoteCursor);
    EXPECT_EQ(client.state(), SessionState::Running);
}

class XvncEncodings : public XvncTest, public ::testing::WithParamInterface<std::int32_t> {};

// Each real encoding against a real server must reproduce the same pixels.
TEST_P(XvncEncodings, EachEncodingDecodesRealServerOutput) {
    ASSERT_TRUE(startXvnc({"-SecurityTypes", "None"})) << xvncLog();
    spawn({"xterm", "-bg", "#336699", "-fg", "#f0f0f0", "-geometry", "90x30+0+0", "-e", "sh", "-c", "ls -la /usr/bin | head -25; sleep 60"}, "xterm.log");
    MemoryFrameSink sink;
    Events ev;
    auto cfg = config();
    cfg.session.policy.allowNone = true;
    cfg.session.encodings = {GetParam(), encoding::CopyRect, encoding::DesktopSize, encoding::LastRect};
    Client client(cfg, sink, ev);
    ASSERT_TRUE(client.start().has_value());
    ASSERT_TRUE(eventually([&] { return countColour(sink.snapshot(), 0xFF336699u) > 50000; }, ms(15000))) << client.failure().error.message;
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
        case encoding::Tight: EXPECT_GT(st.rectsTight, 0u); break;
        case encoding::ZRLE: EXPECT_GT(st.rectsZrle, 0u); break;
        case encoding::Hextile: EXPECT_GT(st.rectsHextile, 0u); break;
        case encoding::RRE: EXPECT_GT(st.rectsRre + st.rectsRaw, 0u); break;
        default: EXPECT_GT(st.rectsRaw, 0u); break;
    }
    EXPECT_EQ(client.state(), SessionState::Running);
}
INSTANTIATE_TEST_SUITE_P(Real, XvncEncodings, ::testing::Values(encoding::Raw, encoding::RRE, encoding::Hextile, encoding::ZRLE, encoding::Tight));

TEST_F(XvncTest, VncAuthRightAndWrongPassword) {
    const std::string pwFile = writePasswordFile("tiger42x");
    ASSERT_TRUE(startXvnc({"-SecurityTypes", "VncAuth", "-PasswordFile", pwFile})) << xvncLog();
    {
        MemoryFrameSink sink;
        Events ev;
        ev.password = "tiger42x";
        Client client(config(), sink, ev);
        ASSERT_TRUE(client.start().has_value());
        ASSERT_TRUE(client.waitForState(SessionState::Running, ms(10000))) << client.failure().error.message << "\n" << xvncLog();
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
    run("openssl req -x509 -newkey rsa:2048 -nodes -keyout '" + key + "' -out '" + cert + "' -subj /CN=localhost -days 2 2>&1");
    ASSERT_TRUE(fs::exists(cert));
    std::string expected = run("openssl x509 -in '" + cert + "' -noout -fingerprint -sha256");
    expected = expected.substr(expected.find('=') + 1);
    std::string fp;
    for (char c : expected)
        if (std::isxdigit(static_cast<unsigned char>(c))) fp.push_back(static_cast<char>(std::tolower(c)));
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
        ASSERT_TRUE(client.waitForState(SessionState::Running, ms(10000))) << client.failure().error.message << "\n" << xvncLog();
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(10000)));
        const auto caps = client.capabilities();
        EXPECT_EQ(caps.security, SecurityScheme::X509Vnc);
        EXPECT_TRUE(caps.encrypted);
        EXPECT_TRUE(caps.serverIdentityVerified);
        EXPECT_EQ(ev.seenFingerprint, fp);
        client.sendPointer(50, 60, 0);
        const std::string env = "DISPLAY=" + displayName() + " ";
        EXPECT_TRUE(eventually([&] { return run(env + "xdotool getmouselocation 2>/dev/null").find("x:50 y:60") != std::string::npos; }));
        std::printf("[xvnc-tls] security=%s encrypted=%d fingerprint=%s frames=%llu\n", toString(caps.security), caps.encrypted,
                    ev.seenFingerprint.c_str(), static_cast<unsigned long long>(client.stats().frames));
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
        EXPECT_EQ(client.failure().error.code, rws::ErrorCode::IdentityMismatch);
    }
}

TEST_F(XvncTest, VeNCryptAnonymousTlsVncRequiresOptIn) {
    const std::string pwFile = writePasswordFile("tiger42x");
    if (!startXvnc({"-SecurityTypes", "TLSVnc", "-PasswordFile", pwFile})) GTEST_SKIP() << "Xvnc does not support TLSVnc: " << xvncLog();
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
            GTEST_SKIP() << "anonymous TLS cipher suites not interoperable with this OpenSSL/GnuTLS pair: " << client.failure().error.message;
        ASSERT_TRUE(ok) << client.failure().error.message << "\n" << xvncLog();
        ASSERT_TRUE(sink.waitFor([](const auto& s) { return s.frames >= 1; }, ms(10000)));
        EXPECT_TRUE(client.capabilities().encrypted);
        EXPECT_FALSE(client.capabilities().serverIdentityVerified);
        EXPECT_EQ(client.capabilities().security, SecurityScheme::TlsVnc);
    }
}
