// Integration: really starts Xvnc through XvncVirtualOutputProvider (label: integration).
#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

#include "remotewm/projection/manager.h"
#include "remotewm/projection/xvnc_provider.h"

using namespace remotewm;
using namespace remotewm::projection;

namespace {
bool haveXvnc() {
    return std::system("command -v Xvnc >/dev/null 2>&1 && command -v vncpasswd >/dev/null 2>&1") == 0;
}

// Local addresses of LISTEN sockets on `port`, from /proc/net/tcp{,6}.
std::vector<std::string> listeners(std::uint16_t port) {
    std::vector<std::string> out;
    for (const char* path : {"/proc/net/tcp", "/proc/net/tcp6"}) {
        std::ifstream f(path);
        std::string line;
        std::getline(f, line);
        while (std::getline(f, line)) {
            std::istringstream is(line);
            std::string sl, local, remote, state;
            is >> sl >> local >> remote >> state;
            if (state != "0A")
                continue;
            const auto colon = local.rfind(':');
            if (std::stoul(local.substr(colon + 1), nullptr, 16) == port)
                out.push_back(local.substr(0, colon));
        }
    }
    return out;
}

std::string rfbBanner(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    std::string banner;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
        timeval tv{2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        char buf[12];
        const ssize_t n = ::recv(fd, buf, sizeof buf, MSG_WAITALL);
        if (n > 0)
            banner.assign(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return banner;
}

std::string slurp(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool waitGone(int pid) {
    for (int i = 0; i < 200; ++i) {
        if (::kill(pid, 0) != 0)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
}
}  // namespace

TEST(XvncProviderIntegration, VDESK010_StartsLoopbackOnlyAuthenticatedOutputAndStopsCleanly) {
    if (!haveXvnc())
        GTEST_SKIP() << "Xvnc/vncpasswd not installed";
    XvncProviderConfig cfg;
    cfg.endpoint = EndpointId::generate();
    cfg.outputs = {{"build", {"xterm"}}};
    XvncVirtualOutputProvider provider(cfg);
    ProjectionManager mgr(cfg.endpoint, provider);

    auto descs = mgr.refreshDescriptors();
    ASSERT_TRUE(descs);
    ASSERT_EQ(descs->size(), 1u);
    EXPECT_EQ((*descs)[0].mode, DesktopProjectionMode::DedicatedVirtualOutput);
    EXPECT_FALSE((*descs)[0].changesPhysicalConsole);

    PublishRequest pub{"test / build", (*descs)[0].id};
    pub.canonicalSize = {1280, 720};
    auto id = mgr.publish(pub);
    ASSERT_TRUE(id) << id.error().message;
    auto started = mgr.start(*id);
    ASSERT_TRUE(started) << started.error().message;
    const DesktopProjection* p = mgr.find(*id);
    ASSERT_TRUE(p->handle);
    const ProjectionHandle h = *p->handle;
    EXPECT_EQ(h.negotiatedMode, DesktopProjectionMode::DedicatedVirtualOutput);
    EXPECT_EQ(h.transport.kind, ProjectionTransportKind::Rfb);
    EXPECT_EQ(h.transport.host, "127.0.0.1");
    EXPECT_TRUE(h.transport.loopbackOnly);
    EXPECT_TRUE(h.transport.requiresAuthenticatedTunnel);
    EXPECT_EQ(h.actualSize, (PixelSize{1280, 720}));
    EXPECT_EQ(h.transport.oneTimePassword.size(), 8u);
    ASSERT_FALSE(h.display.empty());

    // Listens on loopback only (IPv4 127.0.0.1), nothing on a wildcard address.
    const auto ls = listeners(h.transport.port);
    ASSERT_FALSE(ls.empty());
    for (const auto& addr : ls)
        EXPECT_EQ(addr, "0100007F") << "non-loopback listener " << addr;
    // No X11-over-TCP listener for this display.
    EXPECT_TRUE(listeners(static_cast<std::uint16_t>(6000 + std::atoi(h.display.c_str() + 1))).empty());
    // It really speaks RFB.
    EXPECT_EQ(rfbBanner(h.transport.port).substr(0, 4), "RFB ");

    // Password file: 0600, 8 obfuscated bytes, does not contain the plain password.
    struct stat sb{};
    ASSERT_EQ(::stat(h.transport.passwordFile.c_str(), &sb), 0);
    EXPECT_EQ(sb.st_mode & 0777, 0600u);
    const std::string obf1 = slurp(h.transport.passwordFile);
    EXPECT_EQ(obf1.size(), 8u);
    EXPECT_NE(obf1, h.transport.oneTimePassword);

    mgr.onFirstFrame(*id);
    EXPECT_EQ(mgr.find(*id)->state, ProjectionState::Live);

    auto st = provider.status();
    ASSERT_EQ(st.size(), 1u);
    const int xvncPid = st[0].xvncPid, sessionPid = st[0].sessionPid;
    ASSERT_GT(xvncPid, 0);
    ASSERT_GT(sessionPid, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(::kill(sessionPid, 0), 0) << "session command (xterm) should be running on the virtual output";

    // §5.15 step 10: default stop closes only the projection; output and apps keep running.
    ASSERT_TRUE(mgr.stop(*id));
    EXPECT_EQ(mgr.find(*id)->state, ProjectionState::Stopped);
    EXPECT_EQ(::kill(xvncPid, 0), 0);
    EXPECT_EQ(::kill(sessionPid, 0), 0);
    EXPECT_FALSE(provider.status()[0].attached);
    EXPECT_NE(slurp(h.transport.passwordFile), obf1) << "issued one-time password must be invalidated";

    // Re-attach reuses the same output with a new one-time password.
    ASSERT_TRUE(mgr.start(*id));
    const ProjectionHandle h2 = *mgr.find(*id)->handle;
    EXPECT_EQ(h2.transport.port, h.transport.port);
    EXPECT_EQ(h2.display, h.display);
    EXPECT_NE(h2.transport.oneTimePassword, h.transport.oneTimePassword);
    EXPECT_EQ(provider.status()[0].xvncPid, xvncPid);

    // Explicit destruction terminates Xvnc and the session, removes secrets, closes the port.
    ASSERT_TRUE(mgr.stop(*id, {.destroyVirtualOutput = true}));
    EXPECT_TRUE(waitGone(xvncPid));
    EXPECT_TRUE(waitGone(sessionPid));
    EXPECT_TRUE(listeners(h.transport.port).empty());
    EXPECT_NE(::access(h.transport.passwordFile.c_str(), F_OK), 0);
    EXPECT_FALSE(provider.status()[0].running);
}

TEST(XvncProviderIntegration, MissingBinaryAndWrongModeFailHonestly) {
    XvncProviderConfig cfg;
    cfg.endpoint = EndpointId::generate();
    cfg.xvncPath = "/nonexistent/Xvnc";
    cfg.outputs = {{"x", {}}};
    XvncVirtualOutputProvider provider(cfg);
    auto d = provider.enumerate();
    ASSERT_TRUE(d);
    ProjectionRequest req{ProjectionId::generate(), (*d)[0].id, {800, 600}, DesktopProjectionMode::Independent, {}};
    EXPECT_EQ(provider.startProjection(req).error().code, ErrorCode::Unsupported);
    EXPECT_EQ(provider.activateForActiveOnly((*d)[0].id).error().code, ErrorCode::Unsupported);
    if (!haveXvnc())
        GTEST_SKIP() << "vncpasswd not installed";
    req.requestedMode = DesktopProjectionMode::DedicatedVirtualOutput;
    auto r = provider.startProjection(req);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::Unavailable);
    EXPECT_FALSE(provider.status()[0].running);
}
