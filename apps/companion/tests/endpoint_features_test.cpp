// Integration tests for the companion as the authenticated carrier of endpoint-side features:
// projection scope, stream tunnel, client library and CompanionStore. Real relay on loopback,
// real TLS; the Xvnc and seamless-agent tests spawn the real programs and skip when missing.
#include <arpa/inet.h>
#include <fcntl.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <sstream>
#include <thread>

#include "companion.pb.h"
#include "relay.h"
#include "remotewm/companion_client/client.h"
#include "remotewm/projection/fake_provider.h"
#include "remotewm/projection/platform_stubs.h"
#include "remotewm/projection/xvnc_provider.h"
#include "remotewm/rfb/des.h"
#include "tls.h"
#ifdef REMOTEWM_HAVE_SEAMLESS
#include "remotewm/seamless/agent_client.h"
#endif

using namespace remotewm;
using namespace remotewm::companion;
namespace cc = remotewm::companion_client;
namespace pj = remotewm::projection;
using namespace std::chrono_literals;
using testing::HasSubstr;
using testing::Not;

namespace {

constexpr int kHealth = 1, kEnumerate = 9, kProject = 10, kManage = 11, kSeamless = 12;

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool haveProgram(const char* name) {
    return std::system((std::string("command -v ") + name + " >/dev/null 2>&1").c_str()) == 0;
}

bool waitUntil(const std::function<bool()>& pred, std::chrono::milliseconds timeout = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(20ms);
    }
    return true;
}

int connectLoopback(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        ::close(fd);
        return -1;
    }
    timeval tv{15, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return fd;
}

bool readN(int fd, void* out, std::size_t n) {
    auto* p = static_cast<std::uint8_t*>(out);
    while (n > 0) {
        const ssize_t r = ::recv(fd, p, n, 0);
        if (r <= 0)
            return false;
        p += r;
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

bool writeN(int fd, const void* data, std::size_t n) {
    auto* p = static_cast<const std::uint8_t*>(data);
    while (n > 0) {
        const ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0)
            return false;
        p += w;
        n -= static_cast<std::size_t>(w);
    }
    return true;
}

// Records the single onClosed callback of a tunnel.
struct ClosedProbe {
    std::mutex m;
    std::condition_variable cv;
    int calls = 0;
    cc::TunnelClosed last;
    cc::TunnelOptions options(std::chrono::milliseconds acceptTimeout = 30s) {
        cc::TunnelOptions o;
        o.acceptTimeout = acceptTimeout;
        o.onClosed = [this](const cc::TunnelClosed& c) {
            std::lock_guard lock(m);
            ++calls;
            last = c;
            cv.notify_all();
        };
        return o;
    }
    bool wait(std::chrono::milliseconds timeout = 8s) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [this] { return calls > 0; });
    }
};

// A relay + state store on loopback with a real clock.
class Harness {
public:
    explicit Harness(RelayConfig cfg = {}, std::shared_ptr<pj::IVirtualDesktopProvider> provider = nullptr) {
        char tmpl[] = "/tmp/remotewm-companion-endpoint-XXXXXX";
        EXPECT_NE(::mkdtemp(tmpl), nullptr);
        dir = tmpl;
        store = std::make_unique<StateStore>(dir / "state");
        EXPECT_TRUE(store->init("test-companion"));
        cfg.name = "test-companion";
        cfg.listenAddress = "127.0.0.1";
        cfg.port = 0;
        cfg.interfaceBroadcasts = false;
        cfg.ioTimeout = 3000ms;
        if (cfg.projectionRuntimeDir.empty() && !cfg.projectionOutputs.empty()) {
            cfg.projectionRuntimeDir = (dir / "run").string();
            std::filesystem::create_directories(cfg.projectionRuntimeDir);
        }
        server = std::make_unique<RelayServer>(cfg, *store);
        if (provider)
            server->setProjectionProvider(std::move(provider), "test-provider");
        auto port = server->start();
        EXPECT_TRUE(port) << (port ? "" : port.error().message);
        address = cc::CompanionAddress{"127.0.0.1", port.value_or(0), 5000ms};
    }
    ~Harness() {
        server.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::string code(const std::vector<int>& scopes) {
        auto c = store->createEnrolmentCode(scopes, 60s, nowMs());
        EXPECT_TRUE(c) << (c ? "" : c.error().message);
        return c.value_or("");
    }
    cc::Client enrolled(const std::vector<int>& scopes, const char* name = "desk-controller") {
        auto id = cc::generateIdentity(name);
        EXPECT_TRUE(id);
        cc::Client client(address, *id);
        auto r = client.enrol(code(scopes), name);
        EXPECT_TRUE(r) << (r ? "" : r.error().message);
        identities.push_back(*id);
        return client;
    }
    std::string auditLog() const {
        std::ifstream in(dir / "state" / "audit.log");
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    std::filesystem::path dir;
    std::unique_ptr<StateStore> store;
    std::unique_ptr<RelayServer> server;
    cc::CompanionAddress address;
    std::vector<cc::Identity> identities;
};

// The "seamless agent socket" as far as the companion can tell: a unix-socket echo server.
class UnixEchoServer {
public:
    explicit UnixEchoServer(const std::string& socketPath) : path(socketPath) {
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
        EXPECT_EQ(::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
        EXPECT_EQ(::listen(fd_, 8), 0);
        thread_ = std::thread([this] { run(); });
    }
    ~UnixEchoServer() {
        stop_ = true;
        thread_.join();
        for (auto& t : workers_)
            t.join();
        ::close(fd_);
        ::unlink(path.c_str());
    }
    void closeClients() { drop_ = true; }
    std::atomic<int> accepted{0};
    std::atomic<int> finished{0};
    const std::string path;

private:
    void run() {
        while (!stop_) {
            pollfd p{fd_, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0)
                continue;
            const int c = ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (c < 0)
                continue;
            ++accepted;
            workers_.emplace_back([this, c] {
                std::vector<char> buf(32 * 1024);
                while (!stop_ && !drop_) {
                    pollfd cp{c, POLLIN, 0};
                    if (::poll(&cp, 1, 50) <= 0)
                        continue;
                    const ssize_t n = ::recv(c, buf.data(), buf.size(), 0);
                    if (n <= 0)
                        break;
                    if (!writeN(c, buf.data(), static_cast<std::size_t>(n)))
                        break;
                }
                ::close(c);
                ++finished;
            });
        }
    }
    int fd_ = -1;
    std::atomic<bool> stop_{false}, drop_{false};
    std::thread thread_;
    std::vector<std::thread> workers_;
};

// ---- Minimal RFB 3.8 client (RFC 6143): handshake, VncAuth, one raw framebuffer update ----

std::uint16_t be16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}
std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

struct RfbSession {
    int fd = -1;
    std::vector<std::uint8_t> securityTypes;
    std::uint32_t authResult = 0xFFFFFFFF;
    std::uint16_t width = 0, height = 0;
    std::uint8_t bitsPerPixel = 0;
    std::string name;
    ~RfbSession() {
        if (fd >= 0)
            ::close(fd);
    }

    // Returns "" on success, otherwise what failed.
    std::string handshake(std::uint16_t port, std::string_view password) {
        fd = connectLoopback(port);
        if (fd < 0)
            return "connect";
        char banner[12];
        if (!readN(fd, banner, 12))
            return "banner";
        if (std::string_view(banner, 4) != "RFB ")
            return "not RFB";
        if (!writeN(fd, "RFB 003.008\n", 12))
            return "version";
        std::uint8_t count = 0;
        if (!readN(fd, &count, 1) || count == 0)
            return "security types";
        securityTypes.resize(count);
        if (!readN(fd, securityTypes.data(), count))
            return "security list";
        const std::uint8_t vncAuth = 2;
        if (std::ranges::find(securityTypes, vncAuth) == securityTypes.end())
            return "VncAuth not offered";
        if (!writeN(fd, &vncAuth, 1))
            return "choose";
        std::uint8_t challenge[16], response[16];
        if (!readN(fd, challenge, 16))
            return "challenge";
        rfb::vncAuthResponse({reinterpret_cast<const std::uint8_t*>(password.data()), password.size()}, challenge,
                             response);
        if (!writeN(fd, response, 16))
            return "response";
        std::uint8_t res[4];
        if (!readN(fd, res, 4))
            return "auth result";
        authResult = be32(res);
        if (authResult != 0)
            return "auth rejected";
        const std::uint8_t shared = 1;
        if (!writeN(fd, &shared, 1))
            return "client init";
        std::uint8_t init[24];
        if (!readN(fd, init, 24))
            return "server init";
        width = be16(init);
        height = be16(init + 2);
        bitsPerPixel = init[4];
        const std::uint32_t nameLen = be32(init + 20);
        if (nameLen > 4096)
            return "name length";
        name.resize(nameLen);
        if (nameLen && !readN(fd, name.data(), nameLen))
            return "name";
        // SetEncodings: Raw only, so every rectangle is w*h*bpp/8 bytes.
        const std::uint8_t enc[8] = {2, 0, 0, 1, 0, 0, 0, 0};
        if (!writeN(fd, enc, sizeof enc))
            return "set encodings";
        return {};
    }

    // Requests the full framebuffer (non-incremental) and reports how many pixel bytes arrived,
    // how many were non-zero and how many were 0xFF (white areas).
    std::string fullUpdate(std::size_t& pixelBytes, std::size_t& nonZero, std::size_t& white) {
        pixelBytes = nonZero = white = 0;
        const std::uint8_t req[10] = {3,
                                      0,
                                      0,
                                      0,
                                      0,
                                      0,
                                      static_cast<std::uint8_t>(width >> 8),
                                      static_cast<std::uint8_t>(width),
                                      static_cast<std::uint8_t>(height >> 8),
                                      static_cast<std::uint8_t>(height)};
        if (!writeN(fd, req, sizeof req))
            return "update request";
        for (;;) {
            std::uint8_t type = 0;
            if (!readN(fd, &type, 1))
                return "message type";
            if (type == 2)
                continue;     // Bell
            if (type == 3) {  // ServerCutText
                std::uint8_t h[7];
                if (!readN(fd, h, 7))
                    return "cut text";
                std::vector<char> skip(std::min<std::uint32_t>(be32(h + 3), 1 << 20));
                if (!skip.empty() && !readN(fd, skip.data(), skip.size()))
                    return "cut text body";
                continue;
            }
            if (type != 0)
                return "unexpected message " + std::to_string(type);
            std::uint8_t h[3];
            if (!readN(fd, h, 3))
                return "update header";
            const std::uint16_t rects = be16(h + 1);
            for (std::uint16_t i = 0; i < rects; ++i) {
                std::uint8_t r[12];
                if (!readN(fd, r, 12))
                    return "rect header";
                const std::size_t w = be16(r + 4), hgt = be16(r + 6);
                if (be32(r + 8) != 0)
                    return "non-raw encoding";
                std::vector<std::uint8_t> px(w * hgt * (bitsPerPixel / 8));
                if (!px.empty() && !readN(fd, px.data(), px.size()))
                    return "pixels";
                pixelBytes += px.size();
                nonZero += static_cast<std::size_t>(std::ranges::count_if(px, [](std::uint8_t b) { return b != 0; }));
                white += static_cast<std::size_t>(std::ranges::count(px, std::uint8_t{0xFF}));
            }
            return {};
        }
    }
};

bool pidAlive(int pid) {
    return pid > 0 && ::kill(pid, 0) == 0;
}

}  // namespace

// -------------------------------------------------------------------------------------------------
// Real Xvnc: enrol -> list -> start -> tunnel -> RFB + VncAuth -> framebuffer -> stop -> destroy.

TEST(CompanionProjection, DedicatedVirtualOutputThroughAuthenticatedTunnel) {
    for (const char* p : {"Xvnc", "vncpasswd", "xterm"})
        if (!haveProgram(p))
            GTEST_SKIP() << p << " not installed";

    // The provider is created by the test only so that it can observe process ids; the relay
    // drives it exactly as it drives the one it would create from the configuration.
    char runTmpl[] = "/tmp/remotewm-companion-xvnc-XXXXXX";
    ASSERT_NE(::mkdtemp(runTmpl), nullptr);
    const std::string runDir = runTmpl;
    pj::XvncProviderConfig pc;
    pc.endpoint = EndpointId::generate();
    pc.runtimeDir = runDir;
    pc.outputs = {{"build", {"xterm", "-bg", "white", "-fg", "black", "-geometry", "100x30+0+0"}}};
    auto provider = std::make_shared<pj::XvncVirtualOutputProvider>(pc);
    {
        Harness h({}, provider);

        // Enrolment data for core: identity + pin + scopes persisted by CompanionStore.
        cc::CompanionStore cstore(h.dir / "controller");
        ASSERT_TRUE(cstore.open("desk-controller"));
        auto rec = cstore.enrolAndStore(h.code({kHealth, kEnumerate, kProject, kManage}), h.address);
        ASSERT_TRUE(rec) << rec.error().message;
        EXPECT_TRUE(rec->has(cc::Scope::VirtualDesktopProject));
        EXPECT_FALSE(rec->has(cc::Scope::SeamlessWindows));
        auto made = cstore.clientFor(rec->companionId);
        ASSERT_TRUE(made) << made.error().message;
        cc::Client client = *made;

        auto caps = client.projectionCapabilities();
        ASSERT_TRUE(caps) << caps.error().message;
        EXPECT_EQ(caps->capabilities.bestMode, pj::DesktopProjectionMode::DedicatedVirtualOutput);
        EXPECT_EQ(caps->capabilities.transport, pj::ProjectionTransportKind::CompanionTunnelledRfb);
        EXPECT_FALSE(caps->capabilities.changesPhysicalConsole);
        EXPECT_EQ(caps->projectPermission, pj::PermissionState::Granted);
        EXPECT_EQ(caps->managePermission, pj::PermissionState::Granted);

        auto desktops = client.listDesktops();
        ASSERT_TRUE(desktops) << desktops.error().message;
        ASSERT_EQ(desktops->size(), 1u);
        const auto& d = desktops->front();
        EXPECT_EQ(d.displayName, "build");
        EXPECT_EQ(d.mode, pj::DesktopProjectionMode::DedicatedVirtualOutput);
        EXPECT_EQ(d.companionMarker, "xvnc:build");
        EXPECT_FALSE(d.changesPhysicalConsole);

        cc::StartProjectionRequest req;
        req.projection = ProjectionId::generate();
        req.source = d.id;
        req.canonicalSize = {800, 600};
        req.requestedMode = pj::DesktopProjectionMode::DedicatedVirtualOutput;
        auto started = client.startProjection(req);
        ASSERT_TRUE(started) << started.error().message;
        EXPECT_EQ(started->projection, req.projection);
        EXPECT_EQ(started->negotiatedMode, pj::DesktopProjectionMode::DedicatedVirtualOutput);
        EXPECT_EQ(started->size, (pj::PixelSize{800, 600}));
        ASSERT_EQ(started->rfbPassword.size(), 8u);
        const std::string password1(started->rfbPassword.view());

        auto st = provider->status();
        ASSERT_EQ(st.size(), 1u);
        const int xvncPid = st[0].xvncPid, sessionPid = st[0].sessionPid;
        ASSERT_TRUE(pidAlive(xvncPid));
        ASSERT_TRUE(pidAlive(sessionPid));

        // The same source cannot be attached twice (another projection id).
        cc::StartProjectionRequest second = req;
        second.projection = ProjectionId::generate();
        auto dup = client.startProjection(second);
        ASSERT_FALSE(dup);
        EXPECT_EQ(dup.error().code, ErrorCode::AlreadyExists);

        // RFB through the tunnel: handshake + VncAuth with the one-time password, then pixels.
        ClosedProbe closed;
        auto tunnel = client.openTunnel(cc::TunnelTarget::projectionRfb(started->projection), closed.options());
        ASSERT_TRUE(tunnel) << tunnel.error().message;
        ASSERT_NE((*tunnel)->localPort(), 0);
        EXPECT_TRUE((*tunnel)->isOpen());
        {
            RfbSession rfb;
            ASSERT_EQ(rfb.handshake((*tunnel)->localPort(), password1), "");
            // VncAuth only: the projection's RFB service never offers "None" (type 1).
            EXPECT_THAT(rfb.securityTypes, Not(testing::Contains(1)));
            EXPECT_EQ(rfb.width, 800);
            EXPECT_EQ(rfb.height, 600);
            EXPECT_THAT(rfb.name, HasSubstr("build"));
            std::size_t bytes = 0, nonZero = 0, white = 0;
            // xterm needs a moment to map and paint its white window (at least ~100x100 px of it).
            bool painted = false;
            std::string err;
            for (int i = 0; i < 60 && !painted && err.empty(); ++i) {
                err = rfb.fullUpdate(bytes, nonZero, white);
                painted = white >= 3u * 100u * 100u;
                if (!painted)
                    std::this_thread::sleep_for(250ms);
            }
            ASSERT_EQ(err, "");
            EXPECT_EQ(bytes, 800u * 600u * (rfb.bitsPerPixel / 8u));
            EXPECT_TRUE(painted) << "the application never showed up in the framebuffer (non-zero bytes: " << nonZero
                                 << ", white bytes: " << white << ")";
            RecordProperty("framebuffer_white_bytes", static_cast<int>(white));
            std::printf("framebuffer through tunnel: %zu bytes, %zu non-zero, %zu white\n", bytes, nonZero, white);

            auto status = client.projectionStatus();
            ASSERT_TRUE(status) << status.error().message;
            ASSERT_EQ(status->projections.size(), 1u);
            EXPECT_EQ(status->projections[0].state, cc::ProjectionLifecycle::Live);
            EXPECT_EQ(status->projections[0].openTunnels, 1u);
            ASSERT_GE(status->events.size(), 2u);
            EXPECT_EQ(status->events[0].kind, cc::ProjectionEventKind::Started);
            EXPECT_EQ(status->events[1].kind, cc::ProjectionEventKind::TunnelOpened);
            EXPECT_TRUE(client.projectionStatus(status->lastSeq)->events.empty());

            // The listener took its single client: nobody else can attach to this stream.
            EXPECT_LT(connectLoopback((*tunnel)->localPort()), 0);

            // Default stop: transport closes (tunnel drops, callback fires), applications keep running.
            ASSERT_TRUE(client.stopProjection(started->projection));
            ASSERT_TRUE(closed.wait()) << "tunnel did not report the stop";
            EXPECT_EQ(closed.last.reason, cc::TunnelClosed::Reason::RemoteClosed);
            EXPECT_GT(closed.last.bytesFromCompanion, 800u * 600u);
            std::uint8_t byte;
            EXPECT_FALSE(readN(rfb.fd, &byte, 1)) << "local end must see EOF once the tunnel is gone";
        }
        EXPECT_FALSE((*tunnel)->isOpen());
        EXPECT_EQ(closed.calls, 1);
        EXPECT_TRUE(pidAlive(xvncPid)) << "stop must leave the virtual output running";
        EXPECT_TRUE(pidAlive(sessionPid)) << "stop must leave applications running";
        EXPECT_FALSE(provider->status()[0].attached);
        auto afterStop = client.projectionStatus();
        ASSERT_TRUE(afterStop);
        EXPECT_EQ(afterStop->projections[0].state, cc::ProjectionLifecycle::Stopped);
        EXPECT_EQ(afterStop->projections[0].openTunnels, 0u);
        EXPECT_TRUE(client.stopProjection(started->projection)) << "stop is idempotent";

        // A stopped projection cannot be tunnelled to.
        auto noTunnel = client.openTunnel(cc::TunnelTarget::projectionRfb(started->projection));
        ASSERT_FALSE(noTunnel);
        EXPECT_EQ(noTunnel.error().code, ErrorCode::Unavailable);

        // Re-attach: same output and applications, a fresh one-time password; the old one is dead.
        auto again = client.startProjection(req);
        ASSERT_TRUE(again) << again.error().message;
        const std::string password2(again->rfbPassword.view());
        EXPECT_NE(password2, password1);
        EXPECT_EQ(provider->status()[0].xvncPid, xvncPid);
        {
            auto t2 = client.openTunnel(cc::TunnelTarget::projectionRfb(again->projection));
            ASSERT_TRUE(t2) << t2.error().message;
            RfbSession stale;
            EXPECT_EQ(stale.handshake((*t2)->localPort(), password1), "auth rejected");
        }
        {
            auto t3 = client.openTunnel(cc::TunnelTarget::projectionRfb(again->projection));
            ASSERT_TRUE(t3) << t3.error().message;
            RfbSession fresh;
            EXPECT_EQ(fresh.handshake((*t3)->localPort(), password2), "");
        }

        // Explicit destroy removes the output and its applications.
        ASSERT_TRUE(client.stopProjection(again->projection, {.destroyVirtualOutput = true}));
        EXPECT_TRUE(waitUntil([&] { return !pidAlive(xvncPid) && !pidAlive(sessionPid); }));
        EXPECT_FALSE(provider->status()[0].running);
        auto destroyed = client.projectionStatus();
        ASSERT_TRUE(destroyed);
        EXPECT_EQ(destroyed->projections[0].state, cc::ProjectionLifecycle::Destroyed);

        // Audit: metadata for every step, never the one-time passwords.
        const std::string log = h.auditLog();
        for (const char* op : {"projection.capabilities", "projection.list", "projection.start", "tunnel.open",
                               "tunnel.close", "projection.stop", "projection.destroy", "projection.status"})
            EXPECT_THAT(log, HasSubstr(std::string("\"op\":\"") + op + "\""));
        EXPECT_THAT(log, HasSubstr(req.projection.toString()));
        EXPECT_THAT(log, HasSubstr("\"bytes_from_target\""));
        EXPECT_THAT(log, Not(HasSubstr(password1)));
        EXPECT_THAT(log, Not(HasSubstr(password2)));
    }
    provider.reset();
    std::error_code ec;
    std::filesystem::remove_all(runDir, ec);
}

TEST(CompanionProjection, DestroyAfterPlainStopRemovesTheOutput) {
    for (const char* p : {"Xvnc", "vncpasswd", "xterm"})
        if (!haveProgram(p))
            GTEST_SKIP() << p << " not installed";
    RelayConfig cfg;  // this time the relay builds the provider from its configuration
    cfg.projectionOutputs = {{"scratch", {"xterm"}}};
    Harness h(cfg);
    auto client = h.enrolled({kHealth, kEnumerate, kProject, kManage});
    auto desktops = client.listDesktops();
    ASSERT_TRUE(desktops) << desktops.error().message;
    ASSERT_EQ(desktops->size(), 1u);
    cc::StartProjectionRequest req;
    req.source = desktops->front().id;
    req.canonicalSize = {640, 480};
    auto started = client.startProjection(req);  // companion picks the id and the descriptor's mode
    ASSERT_TRUE(started) << started.error().message;
    EXPECT_FALSE(started->projection.isNil());
    EXPECT_EQ(started->negotiatedMode, pj::DesktopProjectionMode::DedicatedVirtualOutput);
    // [c]: keeps the pattern from matching the shell that runs pgrep.
    auto xvncCount = [] { return std::system("pgrep -f 'Xvn[c].*RemoteWM scratch' >/dev/null 2>&1") == 0; };
    EXPECT_TRUE(xvncCount());
    ASSERT_TRUE(client.stopProjection(started->projection));
    EXPECT_TRUE(xvncCount()) << "plain stop keeps the output";
    ASSERT_TRUE(client.stopProjection(started->projection, {.destroyVirtualOutput = true}));
    EXPECT_TRUE(waitUntil([&] { return !xvncCount(); })) << "destroy removes it";
}

// -------------------------------------------------------------------------------------------------
// Scopes, ownership, confirmation, fail-safe (deterministic provider; no external programs).

class CompanionScopes : public testing::Test {
protected:
    void SetUp() override {
        fake = std::make_shared<pj::FakeProvider>();
        fake->addDesktop("Build", pj::DesktopProjectionMode::Independent, "stable-build");
        fake->addDesktop("Console", pj::DesktopProjectionMode::ActiveOnly, "stable-console");
        RelayConfig cfg;
        cfg.maxProjectionStartsPerMinute = 6;
        h = std::make_unique<Harness>(cfg, fake);
    }
    cc::StartProjectionRequest request(const cc::Client&, const std::string& name) {
        cc::StartProjectionRequest r;
        r.source = fake->desktop(name)->id;
        r.canonicalSize = {1280, 720};
        return r;
    }
    std::shared_ptr<pj::FakeProvider> fake;
    std::unique_ptr<Harness> h;
};

TEST_F(CompanionScopes, ControllerWithoutProjectionScopeGetsPermissionRequired) {
    auto healthOnly = h->enrolled({kHealth}, "health-only");
    auto caps = healthOnly.projectionCapabilities();
    ASSERT_TRUE(caps) << caps.error().message;
    EXPECT_EQ(caps->enumeratePermission, pj::PermissionState::Required);
    EXPECT_EQ(caps->projectPermission, pj::PermissionState::Required);
    EXPECT_EQ(caps->managePermission, pj::PermissionState::Required);
    EXPECT_EQ(caps->capabilities.bestMode, pj::DesktopProjectionMode::Unsupported)
        << "nothing about the endpoint is disclosed";
    EXPECT_THAT(caps->capabilities.unsupportedReason, HasSubstr("permission required"));

    auto list = healthOnly.listDesktops();
    ASSERT_FALSE(list);
    EXPECT_EQ(list.error().code, ErrorCode::PermissionDenied);
    EXPECT_TRUE(cc::isPermissionRequired(list.error()));
    EXPECT_THAT(list.error().message, HasSubstr("vdesktop.enumerate"));

    auto start = healthOnly.startProjection(request(healthOnly, "Build"));
    ASSERT_FALSE(start);
    EXPECT_TRUE(cc::isPermissionRequired(start.error()));
    EXPECT_THAT(start.error().message, HasSubstr("vdesktop.project"));
    EXPECT_TRUE(cc::isPermissionRequired(healthOnly.stopProjection(ProjectionId::generate()).error()));
    EXPECT_TRUE(cc::isPermissionRequired(healthOnly.projectionStatus().error()));
    auto t = healthOnly.openTunnel(cc::TunnelTarget::projectionRfb(ProjectionId::generate()));
    ASSERT_FALSE(t);
    EXPECT_TRUE(cc::isPermissionRequired(t.error()));
    auto s = healthOnly.openTunnel(cc::TunnelTarget::seamlessAgent());
    ASSERT_FALSE(s);
    EXPECT_TRUE(cc::isPermissionRequired(s.error()));
    EXPECT_THAT(s.error().message, HasSubstr("seamless"));
    EXPECT_EQ(fake->calls.enumerate, 0);
    EXPECT_EQ(fake->calls.start, 0);

    // Scopes are independent (VDESK-009): enumerate does not imply project, project not manage.
    auto viewer = h->enrolled({kHealth, kEnumerate}, "viewer");
    EXPECT_TRUE(viewer.listDesktops());
    EXPECT_TRUE(cc::isPermissionRequired(viewer.startProjection(request(viewer, "Build")).error()));
    auto operatorNoManage = h->enrolled({kHealth, kEnumerate, kProject}, "operator");
    auto started = operatorNoManage.startProjection(request(operatorNoManage, "Build"));
    ASSERT_TRUE(started) << started.error().message;
    auto destroy = operatorNoManage.stopProjection(started->projection, {.destroyVirtualOutput = true});
    ASSERT_FALSE(destroy);
    EXPECT_TRUE(cc::isPermissionRequired(destroy.error()));
    EXPECT_THAT(destroy.error().message, HasSubstr("voutput.manage"));
    EXPECT_EQ(fake->calls.destroyed, 0);
    EXPECT_TRUE(operatorNoManage.stopProjection(started->projection));
    EXPECT_THAT(h->auditLog(), HasSubstr("STATUS_PERMISSION_DENIED"));

    // Health reports what this build implements.
    auto health = operatorNoManage.health();
    ASSERT_TRUE(health);
    EXPECT_THAT(health->implementedScopes,
                testing::ElementsAre(cc::Scope::HealthRead, cc::Scope::RelayWake, cc::Scope::VirtualDesktopEnumerate,
                                     cc::Scope::VirtualDesktopProject, cc::Scope::VirtualOutputManage,
                                     cc::Scope::SeamlessWindows));
}

TEST_F(CompanionScopes, ConsoleImpactNeedsConfirmationAndModesAreNeverSubstituted) {
    auto client = h->enrolled({kHealth, kEnumerate, kProject});
    auto desktops = client.listDesktops();
    ASSERT_TRUE(desktops);
    ASSERT_EQ(desktops->size(), 2u);
    EXPECT_EQ((*desktops)[1].mode, pj::DesktopProjectionMode::ActiveOnly);
    EXPECT_TRUE((*desktops)[1].changesPhysicalConsole);
    EXPECT_EQ((*desktops)[0].providerStableId, "stable-build");
    EXPECT_EQ((*desktops)[0].identityStability, pj::IdentityStability::AcrossReboot);

    auto req = request(client, "Console");
    auto refused = client.startProjection(req);
    ASSERT_FALSE(refused);
    EXPECT_TRUE(cc::isConfirmationRequired(refused.error())) << refused.error().message;
    EXPECT_EQ(fake->calls.activate, 0) << "the console must not be touched before confirmation";
    EXPECT_EQ(fake->calls.start, 0);

    // Asking for Independent on an active-only source is refused, not downgraded.
    req.requestedMode = pj::DesktopProjectionMode::Independent;
    req.confirmConsoleImpact = true;
    auto wrongMode = client.startProjection(req);
    ASSERT_FALSE(wrongMode);
    EXPECT_EQ(wrongMode.error().code, ErrorCode::Unsupported);
    EXPECT_EQ(fake->calls.start, 0);

    req.requestedMode = pj::DesktopProjectionMode::ActiveOnly;
    auto ok = client.startProjection(req);
    ASSERT_TRUE(ok) << ok.error().message;
    EXPECT_EQ(ok->negotiatedMode, pj::DesktopProjectionMode::ActiveOnly);
    EXPECT_TRUE(ok->changesPhysicalConsole);
    EXPECT_EQ(fake->calls.activate, 1);
    EXPECT_THAT(h->auditLog(), HasSubstr("STATUS_CONFIRMATION_REQUIRED"));

    // Unknown source / bad size.
    cc::StartProjectionRequest bogus;
    bogus.source = VirtualDesktopId::generate();
    EXPECT_EQ(client.startProjection(bogus).error().code, ErrorCode::NotFound);
    bogus.canonicalSize = {1, 1};
    EXPECT_EQ(client.startProjection(bogus).error().code, ErrorCode::InvalidArgument);
}

TEST_F(CompanionScopes, TunnelsReachOnlyOwnedTargets) {
    auto alice = h->enrolled({kHealth, kEnumerate, kProject, kSeamless}, "alice");
    auto bob = h->enrolled({kHealth, kEnumerate, kProject}, "bob");
    auto started = alice.startProjection(request(alice, "Build"));
    ASSERT_TRUE(started) << started.error().message;

    // Unknown projection, and somebody else's projection: both NotFound (indistinguishable).
    EXPECT_EQ(alice.openTunnel(cc::TunnelTarget::projectionRfb(ProjectionId::generate())).error().code,
              ErrorCode::NotFound);
    EXPECT_EQ(bob.openTunnel(cc::TunnelTarget::projectionRfb(started->projection)).error().code, ErrorCode::NotFound);
    EXPECT_EQ(bob.stopProjection(started->projection).error().code, ErrorCode::NotFound);
    EXPECT_TRUE(bob.projectionStatus()->projections.empty());
    EXPECT_TRUE(bob.projectionStatus()->events.empty());
    // Bob cannot take over Alice's projection id either.
    auto steal = request(bob, "Build");
    steal.projection = started->projection;
    EXPECT_EQ(bob.startProjection(steal).error().code, ErrorCode::AlreadyExists);
    EXPECT_EQ(fake->calls.stop, 0);

    // No seamless agent configured on this companion: honest Unsupported.
    EXPECT_EQ(alice.openTunnel(cc::TunnelTarget::seamlessAgent()).error().code, ErrorCode::Unsupported);

    // A raw request that names no owned target (here: only unknown fields, as a client trying
    // "host:port" would send) is refused. The protocol has no way to express an arbitrary address.
    {
        namespace pb = remotewm::companion::v1;
        auto ctx =
            tls::Context::create(tls::Identity{h->identities[0].certificatePem, h->identities[0].privateKeyPem}, false);
        ASSERT_TRUE(ctx);
        for (const bool seamlessFalse : {false, true}) {
            auto conn = tls::Connection::connect(**ctx, "127.0.0.1", h->address.port, 3000ms);
            ASSERT_TRUE(conn);
            pb::Request req;
            req.set_protocol_version(1);
            auto* ot = req.mutable_open_tunnel();
            if (seamlessFalse)
                ot->set_seamless_agent(false);
            // Field 15 (string "127.0.0.1:22") and field 16 (varint 22): not part of the protocol.
            auto* unknown = ot->GetReflection()->MutableUnknownFields(ot);
            unknown->AddLengthDelimited(15, "127.0.0.1:22");
            unknown->AddVarint(16, 22);
            std::string bytes;
            ASSERT_TRUE(req.SerializeToString(&bytes));
            ASSERT_TRUE(tls::writeFrame(**conn, bytes));
            auto frame = tls::readFrame(**conn);
            ASSERT_TRUE(frame);
            pb::Response resp;
            ASSERT_TRUE(resp.ParseFromString(*frame));
            EXPECT_EQ(resp.status(), pb::STATUS_INVALID_ARGUMENT);
            EXPECT_FALSE(resp.has_open_tunnel());
            // The connection stays a framed request channel: it did not become a stream.
            pb::Request health;
            health.set_protocol_version(1);
            health.mutable_health();
            ASSERT_TRUE(health.SerializeToString(&bytes));
            ASSERT_TRUE(tls::writeFrame(**conn, bytes));
            auto again = tls::readFrame(**conn);
            ASSERT_TRUE(again);
            ASSERT_TRUE(resp.ParseFromString(*again));
            EXPECT_EQ(resp.status(), pb::STATUS_OK);
        }
    }

    // The projection's transport is gone (the fake never listened): the tunnel is refused and the
    // projection fails safe into Error instead of being silently re-pointed anywhere.
    auto dead = alice.openTunnel(cc::TunnelTarget::projectionRfb(started->projection));
    ASSERT_FALSE(dead);
    EXPECT_EQ(dead.error().code, ErrorCode::Unavailable);
    auto status = alice.projectionStatus();
    ASSERT_TRUE(status);
    ASSERT_EQ(status->projections.size(), 1u);
    EXPECT_EQ(status->projections[0].state, cc::ProjectionLifecycle::Error);
    EXPECT_EQ(status->events.back().kind, cc::ProjectionEventKind::TransportFailed);
    EXPECT_THAT(h->auditLog(), HasSubstr("\"target\":\"invalid\""));
    EXPECT_THAT(h->auditLog(), HasSubstr("STATUS_NOT_FOUND"));
}

TEST_F(CompanionScopes, RevocationDetachesProjectionsAndStartsAreRateLimited) {
    auto client = h->enrolled({kHealth, kEnumerate, kProject});
    auto req = request(client, "Build");
    req.projection = ProjectionId::generate();
    for (int i = 0; i < 6; ++i)
        ASSERT_TRUE(client.startProjection(req)) << i;  // re-attach each time
    auto limited = client.startProjection(req);
    ASSERT_FALSE(limited);
    EXPECT_EQ(limited.error().code, ErrorCode::ResourceExhausted);
    EXPECT_THAT(limited.error().message, HasSubstr("STATUS_RATE_LIMITED"));
    EXPECT_EQ(fake->calls.start, 6);

    ASSERT_FALSE(fake->liveProjections.empty());
    auto controllers = h->store->controllers();
    ASSERT_TRUE(controllers);
    ASSERT_TRUE(h->store->revokeController(controllers->front().fingerprint.substr(0, 16)));
    EXPECT_EQ(client.listDesktops().error().code, ErrorCode::Unauthenticated);
    EXPECT_EQ(client.openTunnel(cc::TunnelTarget::projectionRfb(req.projection)).error().code,
              ErrorCode::Unauthenticated);
    EXPECT_TRUE(fake->liveProjections.empty()) << "a revoked controller's projection must be detached";
    EXPECT_EQ(fake->calls.destroyed, 0) << "revocation never destroys endpoint state";
}

TEST(CompanionProjectionPlatforms, UnsupportedPlatformsReportHonestReasons) {
    for (const bool windows : {true, false}) {
        std::shared_ptr<pj::IVirtualDesktopProvider> stub;
        if (windows)
            stub = pj::makeWindowsProvider();
        else
            stub = pj::makeMacOsProvider();
        Harness h({}, stub);
        auto client = h.enrolled({kHealth, kEnumerate, kProject, kManage});
        auto caps = client.projectionCapabilities();
        ASSERT_TRUE(caps) << caps.error().message;
        EXPECT_EQ(caps->capabilities.bestMode, pj::DesktopProjectionMode::Unsupported);
        EXPECT_EQ(caps->capabilities.transport, pj::ProjectionTransportKind::None);
        EXPECT_THAT(caps->capabilities.unsupportedReason, HasSubstr(windows ? "Windows" : "macOS"));
        EXPECT_EQ(caps->enumeratePermission, pj::PermissionState::Granted);
        auto list = client.listDesktops();
        ASSERT_FALSE(list);
        EXPECT_EQ(list.error().code, ErrorCode::Unsupported);
        EXPECT_THAT(list.error().message, HasSubstr(windows ? "Windows" : "macOS"));
    }
    // Linux without any configured output is just as honest.
    Harness h;
    auto client = h.enrolled({kHealth, kEnumerate, kProject});
    auto caps = client.projectionCapabilities();
    ASSERT_TRUE(caps);
    EXPECT_EQ(caps->capabilities.bestMode, pj::DesktopProjectionMode::Unsupported);
    EXPECT_THAT(caps->capabilities.unsupportedReason, HasSubstr("projection.outputs"));
    EXPECT_EQ(client.listDesktops().error().code, ErrorCode::Unsupported);
    cc::StartProjectionRequest req;
    req.source = VirtualDesktopId::generate();
    EXPECT_EQ(client.startProjection(req).error().code, ErrorCode::Unsupported);
}

// -------------------------------------------------------------------------------------------------
// The tunnel itself, against a test-owned unix socket standing in for the agent.

class CompanionTunnel : public testing::Test {
protected:
    void SetUp() override {
        char tmpl[] = "/tmp/remotewm-companion-sock-XXXXXX";
        ASSERT_NE(::mkdtemp(tmpl), nullptr);
        sockDir = tmpl;
        echo = std::make_unique<UnixEchoServer>(sockDir + "/agent.sock");
        RelayConfig cfg;
        cfg.seamlessAgentUnixSocket = echo->path;
        cfg.maxTunnels = 2;
        h = std::make_unique<Harness>(cfg);
    }
    void TearDown() override {
        h.reset();
        echo.reset();
        std::error_code ec;
        std::filesystem::remove_all(sockDir, ec);
    }
    std::string sockDir;
    std::unique_ptr<UnixEchoServer> echo;
    std::unique_ptr<Harness> h;
};

TEST_F(CompanionTunnel, CarriesLargeStreamsIntactAndClosesWithTheLocalClient) {
    auto client = h->enrolled({kHealth, kSeamless});
    ClosedProbe closed;
    auto tunnel = client.openTunnel(cc::TunnelTarget::seamlessAgent(), closed.options());
    ASSERT_TRUE(tunnel) << tunnel.error().message;
    EXPECT_FALSE((*tunnel)->tunnelId().empty());
    const int fd = connectLoopback((*tunnel)->localPort());
    ASSERT_GE(fd, 0);

    // 6 MiB each way, written while reading: exercises back-pressure in both directions.
    std::vector<std::uint8_t> sent(6 * 1024 * 1024);
    std::uint32_t x = 0x12345678;
    for (auto& b : sent) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(x >> 24);
    }
    std::thread writer([&] { EXPECT_TRUE(writeN(fd, sent.data(), sent.size())); });
    std::vector<std::uint8_t> got(sent.size());
    EXPECT_TRUE(readN(fd, got.data(), got.size()));
    writer.join();
    EXPECT_TRUE(got == sent) << "stream corrupted in the tunnel";

    ::close(fd);  // local client goes away -> tunnel ends -> companion closes the target
    ASSERT_TRUE(closed.wait());
    EXPECT_EQ(closed.last.reason, cc::TunnelClosed::Reason::LocalClosed);
    EXPECT_EQ(closed.last.bytesToCompanion, sent.size());
    EXPECT_EQ(closed.last.bytesFromCompanion, sent.size());
    EXPECT_TRUE(waitUntil([&] { return echo->finished.load() == 1; })) << "companion kept the target connection open";
    EXPECT_TRUE(waitUntil([&] { return h->auditLog().find("\"op\":\"tunnel.close\"") != std::string::npos; }));
    const std::string log = h->auditLog();
    EXPECT_THAT(log, HasSubstr("\"target\":\"seamless\""));
    EXPECT_THAT(log, HasSubstr("\"end\":\"controller_closed\""));
    EXPECT_THAT(log, HasSubstr("\"bytes_to_target\":" + std::to_string(sent.size())));
}

TEST_F(CompanionTunnel, EndsWhenTargetClosesOnCancelOnTimeoutAndOnRevocation) {
    auto client = h->enrolled({kHealth, kSeamless});
    {  // target side closes
        ClosedProbe closed;
        auto tunnel = client.openTunnel(cc::TunnelTarget::seamlessAgent(), closed.options());
        ASSERT_TRUE(tunnel) << tunnel.error().message;
        const int fd = connectLoopback((*tunnel)->localPort());
        ASSERT_GE(fd, 0);
        ASSERT_TRUE(writeN(fd, "ping", 4));
        char buf[4];
        ASSERT_TRUE(readN(fd, buf, 4));
        echo->closeClients();
        ASSERT_TRUE(closed.wait());
        EXPECT_EQ(closed.last.reason, cc::TunnelClosed::Reason::RemoteClosed);
        EXPECT_FALSE(readN(fd, buf, 1));
        ::close(fd);
    }
    echo.reset();
    echo = std::make_unique<UnixEchoServer>(sockDir + "/agent.sock");
    {  // nobody connects locally
        ClosedProbe closed;
        auto tunnel = client.openTunnel(cc::TunnelTarget::seamlessAgent(), closed.options(300ms));
        ASSERT_TRUE(tunnel) << tunnel.error().message;
        ASSERT_TRUE(closed.wait());
        EXPECT_EQ(closed.last.reason, cc::TunnelClosed::Reason::AcceptTimeout);
        EXPECT_LT(connectLoopback((*tunnel)->localPort()), 0) << "listener must be gone";
    }
    {  // explicit close while connected
        ClosedProbe closed;
        auto tunnel = client.openTunnel(cc::TunnelTarget::seamlessAgent(), closed.options());
        ASSERT_TRUE(tunnel) << tunnel.error().message;
        const int fd = connectLoopback((*tunnel)->localPort());
        ASSERT_GE(fd, 0);
        ASSERT_TRUE(writeN(fd, "ping", 4));
        char buf[4];
        ASSERT_TRUE(readN(fd, buf, 4));
        (*tunnel)->close();
        EXPECT_EQ(closed.calls, 1);
        EXPECT_EQ(closed.last.reason, cc::TunnelClosed::Reason::Cancelled);
        EXPECT_FALSE(readN(fd, buf, 1));
        ::close(fd);
    }
    ASSERT_TRUE(waitUntil([&] { return echo->finished.load() == echo->accepted.load(); }));
    {  // tunnel limit, then revocation closes open streams
        ClosedProbe c1, c2;
        auto t1 = client.openTunnel(cc::TunnelTarget::seamlessAgent(), c1.options());
        auto t2 = client.openTunnel(cc::TunnelTarget::seamlessAgent(), c2.options());
        ASSERT_TRUE(t1) << t1.error().message;
        ASSERT_TRUE(t2) << t2.error().message;
        auto t3 = client.openTunnel(cc::TunnelTarget::seamlessAgent());
        ASSERT_FALSE(t3);
        EXPECT_EQ(t3.error().code, ErrorCode::ResourceExhausted);
        const int fd = connectLoopback((*t1)->localPort());
        ASSERT_GE(fd, 0);
        ASSERT_TRUE(writeN(fd, "ping", 4));
        char buf[4];
        ASSERT_TRUE(readN(fd, buf, 4));
        auto controllers = h->store->controllers();
        ASSERT_TRUE(controllers);
        ASSERT_TRUE(h->store->revokeController(controllers->front().fingerprint.substr(0, 16)));
        ASSERT_TRUE(c1.wait()) << "revocation must close an open tunnel";
        EXPECT_EQ(c1.last.reason, cc::TunnelClosed::Reason::RemoteClosed);
        EXPECT_FALSE(readN(fd, buf, 1));
        ::close(fd);
        EXPECT_TRUE(waitUntil([&] { return h->auditLog().find("\"end\":\"revoked\"") != std::string::npos; }));
    }
}

// -------------------------------------------------------------------------------------------------
// Real remotewm-seamless-agent under Xvfb + openbox, reached by seamless::AgentClient through the tunnel.

#ifdef REMOTEWM_HAVE_SEAMLESS
namespace {
pid_t spawnWithDisplay(const std::vector<std::string>& argv, const std::string& display) {
    const pid_t pid = ::fork();
    if (pid != 0)
        return pid;
    if (!display.empty())
        ::setenv("DISPLAY", display.c_str(), 1);
    const int nul = ::open("/dev/null", O_RDWR);
    ::dup2(nul, STDIN_FILENO);
    ::dup2(nul, STDOUT_FILENO);
    if (!::getenv("REMOTEWM_TEST_VERBOSE"))
        ::dup2(nul, STDERR_FILENO);
    for (int fd = 3; fd < 256; ++fd)
        ::close(fd);
    std::vector<char*> args;
    for (const auto& a : argv)
        args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    ::execvp(args[0], args.data());
    ::_exit(127);
}
void reap(pid_t pid) {
    if (pid <= 0)
        return;
    ::kill(pid, SIGTERM);
    for (int i = 0; i < 100; ++i) {
        if (::waitpid(pid, nullptr, WNOHANG) != 0)
            return;
        ::usleep(20000);
    }
    ::kill(pid, SIGKILL);
    ::waitpid(pid, nullptr, 0);
}
}  // namespace

TEST(CompanionSeamless, AgentHelloAndSnapshotArriveThroughTheTunnel) {
    for (const char* p : {"Xvfb", "openbox", "xterm"})
        if (!haveProgram(p))
            GTEST_SKIP() << p << " not installed";
    if (::access(REMOTEWM_AGENT_PATH, X_OK) != 0)
        GTEST_SKIP() << "remotewm-seamless-agent not built (" << REMOTEWM_AGENT_PATH << ")";

    int displayPipe[2];
    ASSERT_EQ(::pipe(displayPipe), 0);
    const pid_t xvfb = ::fork();
    if (xvfb == 0) {
        ::dup2(displayPipe[1], 3);
        for (int fd = 4; fd < 256; ++fd)
            ::close(fd);
        const int nul = ::open("/dev/null", O_WRONLY);
        ::dup2(nul, STDERR_FILENO);
        ::execlp("Xvfb", "Xvfb", "-displayfd", "3", "-screen", "0", "1280x800x24", "-nolisten", "tcp",
                 static_cast<char*>(nullptr));
        ::_exit(127);
    }
    // Everything spawned here is reaped even when an assertion returns early.
    struct Cleanup {
        std::vector<pid_t> pids;
        std::string dir;
        ~Cleanup() {
            for (auto it = pids.rbegin(); it != pids.rend(); ++it)
                reap(*it);
            std::error_code ec;
            if (!dir.empty())
                std::filesystem::remove_all(dir, ec);
        }
    } cleanup;
    cleanup.pids.push_back(xvfb);
    ::close(displayPipe[1]);
    pollfd dp{displayPipe[0], POLLIN, 0};
    ASSERT_GT(::poll(&dp, 1, 15000), 0) << "Xvfb did not start";
    char num[16] = {};
    ASSERT_GT(::read(displayPipe[0], num, sizeof num - 1), 0);
    ::close(displayPipe[0]);
    const std::string display = ":" + std::to_string(std::atoi(num));
    cleanup.pids.push_back(spawnWithDisplay({"openbox"}, display));
    ::usleep(500 * 1000);
    cleanup.pids.push_back(spawnWithDisplay(
        {"xterm", "-T", "tunnelled-alpha", "-geometry", "60x15+20+40", "-e", "sleep", "600"}, display));
    ::usleep(800 * 1000);

    char tmpl[] = "/tmp/remotewm-companion-agent-XXXXXX";
    ASSERT_NE(::mkdtemp(tmpl), nullptr);
    const std::string sockDir = tmpl, sock = sockDir + "/agent.sock";
    cleanup.dir = sockDir;
    const pid_t agent = spawnWithDisplay({REMOTEWM_AGENT_PATH, "--listen-unix", sock}, display);
    cleanup.pids.push_back(agent);
    ASSERT_TRUE(waitUntil([&] { return ::access(sock.c_str(), F_OK) == 0; }, 30s))
        << "agent socket did not appear (agent "
        << (::waitpid(agent, nullptr, WNOHANG) == 0 ? "still starting" : "exited") << ")";
    {
        RelayConfig cfg;
        cfg.seamlessAgentUnixSocket = sock;
        Harness h(cfg);

        // A controller that was not granted the scope cannot reach the agent.
        auto noScope = h.enrolled({kHealth, kEnumerate, kProject}, "no-seamless");
        auto refused = noScope.openTunnel(cc::TunnelTarget::seamlessAgent());
        ASSERT_FALSE(refused);
        EXPECT_TRUE(cc::isPermissionRequired(refused.error()));

        auto client = h.enrolled({kHealth, kSeamless});
        ClosedProbe closed;
        auto tunnel = client.openTunnel(cc::TunnelTarget::seamlessAgent(), closed.options());
        ASSERT_TRUE(tunnel) << tunnel.error().message;

        seamless::AgentClientOptions opts;
        opts.reconnect = false;  // one tunnel == one connection
        seamless::AgentClient agentClient(seamless::AgentEndpoint::tcp((*tunnel)->localPort()), SessionId::generate(),
                                          EndpointId::generate(), opts);
        ASSERT_TRUE(agentClient.start());
        bool hello = false, window = false;
        const auto deadline = std::chrono::steady_clock::now() + 15s;
        while ((!hello || !window) && std::chrono::steady_clock::now() < deadline) {
            agentClient.waitForEvents(200);
            for (const auto& ev : agentClient.drainEvents()) {
                if (const auto* c = std::get_if<seamless::CapabilitiesChanged>(&ev))
                    hello = hello || (c->desktopWidth == 1280 && c->desktopHeight == 800);
            }
            for (const auto& w : agentClient.windows())
                window = window || w.window.title == "tunnelled-alpha";
        }
        EXPECT_TRUE(hello) << "no hello through the tunnel";
        EXPECT_TRUE(window) << "snapshot did not list the xterm";
        EXPECT_EQ(agentClient.state(), seamless::AgentConnectionState::Connected);

        agentClient.stop();
        ASSERT_TRUE(closed.wait());
        EXPECT_EQ(closed.last.reason, cc::TunnelClosed::Reason::LocalClosed);
        EXPECT_GT(closed.last.bytesFromCompanion, 0u);
        EXPECT_THAT(h.auditLog(), Not(HasSubstr("tunnelled-alpha"))) << "window titles are content, not audit metadata";
    }
}
#endif

// -------------------------------------------------------------------------------------------------
// CompanionStore.

TEST(CompanionStoreTest, PersistsIdentityPinsAndScopesWithPrivatePermissions) {
    Harness h;
    const auto dir = h.dir / "controller-store";
    std::string fingerprint, companionId;
    {
        cc::CompanionStore store(dir);
        EXPECT_FALSE(store.enrolAndStore("0000-0000-0000-0000", h.address)) << "must be opened first";
        ASSERT_TRUE(store.open("desk-controller"));
        fingerprint = store.controllerFingerprint();
        EXPECT_EQ(fingerprint.size(), 64u);
        EXPECT_EQ(store.controllerName(), "desk-controller");
        EXPECT_TRUE(store.companions()->empty());

        auto bad = store.enrolAndStore("0000-0000-0000-0000-0000-0000-0000-0000", h.address);
        ASSERT_FALSE(bad);
        EXPECT_EQ(bad.error().code, ErrorCode::Unauthenticated);
        EXPECT_TRUE(store.companions()->empty()) << "a failed enrolment stores nothing";

        auto rec = store.enrolAndStore(h.code({kHealth, kEnumerate, kSeamless}), h.address);
        ASSERT_TRUE(rec) << rec.error().message;
        companionId = rec->companionId;
        EXPECT_EQ(rec->companionId, h.store->companionId());
        EXPECT_EQ(rec->fingerprint, h.store->fingerprint());
        EXPECT_EQ(rec->name, "test-companion");
        EXPECT_THAT(rec->grantedScopes, testing::ElementsAre(cc::Scope::HealthRead, cc::Scope::VirtualDesktopEnumerate,
                                                             cc::Scope::SeamlessWindows));
    }
    struct stat sb{};
    ASSERT_EQ(::stat(dir.c_str(), &sb), 0);
    EXPECT_EQ(sb.st_mode & 0777, 0700u);
    for (const char* f : {"controller_key.pem", "controller_cert.pem", "companions.json"}) {
        ASSERT_EQ(::stat((dir / f).c_str(), &sb), 0) << f;
        EXPECT_EQ(sb.st_mode & 0777, 0600u) << f;
    }
    {
        // The private key lives in its own file only.
        std::ifstream in(dir / "companions.json");
        std::stringstream ss;
        ss << in.rdbuf();
        EXPECT_THAT(ss.str(), Not(HasSubstr("PRIVATE KEY")));
        EXPECT_THAT(ss.str(), HasSubstr(h.store->fingerprint()));
        EXPECT_THAT(ss.str(), HasSubstr("vdesktop.enumerate"));
    }

    // A new process: same identity, same pin; the stored client talks to the companion.
    cc::CompanionStore reopened(dir);
    ASSERT_TRUE(reopened.open("some-other-name"));
    EXPECT_EQ(reopened.controllerFingerprint(), fingerprint);
    EXPECT_EQ(reopened.controllerName(), "desk-controller");
    auto all = reopened.companions();
    ASSERT_TRUE(all);
    ASSERT_EQ(all->size(), 1u);
    EXPECT_EQ(all->front().address.port, h.address.port);
    for (const std::string& key : {companionId, std::string("test-companion"), std::string("127.0.0.1"),
                                   "127.0.0.1:" + std::to_string(h.address.port)})
        EXPECT_TRUE(reopened.find(key)) << key;
    EXPECT_EQ(reopened.find("nope").error().code, ErrorCode::NotFound);
    auto client = reopened.clientFor("test-companion");
    ASSERT_TRUE(client) << client.error().message;
    auto health = client->health();
    ASSERT_TRUE(health) << health.error().message;
    EXPECT_THAT(health->grantedScopes, testing::ElementsAre(cc::Scope::HealthRead, cc::Scope::VirtualDesktopEnumerate,
                                                            cc::Scope::SeamlessWindows));

    // Re-enrolling the same companion replaces its record instead of duplicating it.
    ASSERT_TRUE(reopened.enrolAndStore(h.code({kHealth}), h.address));
    all = reopened.companions();
    ASSERT_EQ(all->size(), 1u);
    EXPECT_THAT(all->front().grantedScopes, testing::ElementsAre(cc::Scope::HealthRead));

    // Fail closed: a key readable by others, a corrupt pin file, half an identity.
    ASSERT_EQ(::chmod((dir / "controller_key.pem").c_str(), 0644), 0);
    cc::CompanionStore loose(dir);
    auto looseOpen = loose.open("desk-controller");
    ASSERT_FALSE(looseOpen);
    EXPECT_EQ(looseOpen.error().code, ErrorCode::PermissionDenied);
    EXPECT_THAT(looseOpen.error().message, Not(HasSubstr("PRIVATE")));
    ASSERT_EQ(::chmod((dir / "controller_key.pem").c_str(), 0600), 0);
    {
        std::ofstream(dir / "companions.json") << "{ not json";
    }
    cc::CompanionStore corrupt(dir);
    ASSERT_TRUE(corrupt.open("desk-controller"));
    EXPECT_FALSE(corrupt.companions());
    EXPECT_FALSE(corrupt.enrolAndStore(h.code({kHealth}), h.address)) << "must not overwrite a corrupt pin file";
    std::filesystem::remove(dir / "companions.json");
    EXPECT_EQ(corrupt.remove(companionId).error().code, ErrorCode::NotFound);
    std::filesystem::remove(dir / "controller_cert.pem");
    cc::CompanionStore half(dir);
    EXPECT_FALSE(half.open("desk-controller")) << "a lone key must not be silently replaced";
}

TEST(CompanionConfigTest, ParsesProjectionAndSeamlessSectionsAndScopeLists) {
    auto c = RelayConfig::fromJson(R"({
      "projection": { "outputs": [ { "name": "build", "session_command": ["openbox-session"] }, { "name": "docs" } ] },
      "seamless": { "agent_unix_socket": "/run/user/1000/remotewm-seamless.sock" },
      "limits": { "max_tunnels": 4, "projection_starts_per_minute": 10 } })");
    ASSERT_TRUE(c) << c.error().message;
    ASSERT_EQ(c->projectionOutputs.size(), 2u);
    EXPECT_EQ(c->projectionOutputs[0].sessionCommand, std::vector<std::string>{"openbox-session"});
    EXPECT_EQ(c->seamlessAgentUnixSocket, "/run/user/1000/remotewm-seamless.sock");
    EXPECT_EQ(c->maxTunnels, 4);
    EXPECT_EQ(c->maxProjectionStartsPerMinute, 10);
    EXPECT_TRUE(RelayConfig::fromJson(RelayConfig::exampleJson()));
    EXPECT_FALSE(RelayConfig::fromJson(R"({"projection":{"outputs":[{"name":"a"},{"name":"a"}]}})"));
    EXPECT_FALSE(RelayConfig::fromJson(R"({"projection":{"outputs":[{"name":"../x"}]}})"));
    EXPECT_FALSE(RelayConfig::fromJson(R"({"seamless":{"agent_unix_socket":"relative.sock"}})"));
    EXPECT_FALSE(RelayConfig::fromJson(R"({"seamless":{"agent_unix_socket":"/a.sock","agent_tcp_port":7000}})"));
    EXPECT_FALSE(
        RelayConfig::fromJson(R"({"seamless":{"agent_host":"10.0.0.1"}})"));  // no such thing as a remote target

    auto scopes = parseScopeList("health,projection,seamless");
    ASSERT_TRUE(scopes);
    EXPECT_THAT(*scopes, testing::ElementsAre(kHealth, kEnumerate, kProject, kManage, kSeamless));
    EXPECT_FALSE(parseScopeList("health,everything"));
    // ADR 0014: unlock is the secure desktop in the stream, logon builds on unlock.
    auto unlock = parseScopeList("health,stream,unlock,logon");
    ASSERT_TRUE(unlock);
    EXPECT_THAT(*unlock, testing::ElementsAre(kHealth, 13, 14, 15));
    EXPECT_STREQ(scopeName(14), "unlock");
    EXPECT_STREQ(scopeName(15), "logon");
    EXPECT_FALSE(parseScopeList("health,unlock"));
    EXPECT_FALSE(parseScopeList("health,stream,logon"));
}
