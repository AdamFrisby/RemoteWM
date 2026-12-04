// Plays the role of rws-core for rws-vnc-worker (docs/protocol/worker-launch.md) against the
// in-tree synthetic RFB server and a real TigerVNC Xvnc (separate GPL process, tests only).
#include "rws/frame/frame_ring.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#include <QCoreApplication>
#include <QProcess>

#include "worker_control.pb.h"

#include "rws/base/log.h"
#include "rws/ipc/auth.h"
#include "rws/ipc/paths.h"
#include "rws/ipc/server.h"
#include "rws/rfb/des.h"
#include "rws/rfb_testing/synthetic_server.h"

using namespace rws;
namespace pb = rws::v1;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using rfb::testing::InputEvent;

namespace {
std::string env(const char* k) { const char* v = std::getenv(k); return v ? v : ""; }
std::string sh(const std::string& cmd) {
    std::string out;
    if (FILE* f = popen(cmd.c_str(), "r")) {
        char buf[512];
        while (std::fgets(buf, sizeof buf, f)) out += buf;
        pclose(f);
    }
    return out;
}
template <typename F>
bool pump(F&& pred, std::chrono::milliseconds timeout = 10s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (pred()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

struct FakeCore {
    SessionId session = SessionId::generate();
    std::string token = *ipc::generateToken();
    ipc::Server server;
    ipc::Connection* conn = nullptr;
    QProcess proc;
    std::vector<pb::WorkerToCore> events;
    std::string password;
    bool acceptCert = true, helloOk = false, seqMonotonic = true;
    std::string clipboardText = "to-remote";
    std::uint64_t lastSeq = 0, coreSeq = 0;

    void launch() {
        const QString path = ipc::workerSocketPath(session);
        auto st = server.listen(path);
        ASSERT_TRUE(st.has_value()) << st.error().message;
        QObject::connect(&server, &ipc::Server::newConnection, &server, [this](ipc::Connection* c) {
            conn = c;
            QObject::connect(c, &ipc::Connection::messageReceived, c, [this](const QByteArray& p) { onPayload(p); });
            QObject::connect(c, &ipc::Connection::disconnected, c, [this] { conn = nullptr; });
        });
        proc.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        proc.start(QString::fromStdString(env("RWS_VNC_WORKER_BIN")),
                   {"--session-id", QString::fromStdString(session.toString()), "--ipc", path, "--token-stdin"});
        ASSERT_TRUE(proc.waitForStarted(5000));
        proc.write(QByteArray::fromStdString(token).toHex() + "\n");
        proc.closeWriteChannel();
        ASSERT_TRUE(pump([&] { return helloOk; }, 10s)) << "no valid hello";
        ASSERT_TRUE(pump([&] { return find([](const auto& e) { return e.has_worker_ready(); }) != nullptr; }));
    }
    void send(pb::CoreToWorker& m) {
        m.set_sequence(++coreSeq);
        ASSERT_NE(conn, nullptr);
        ASSERT_TRUE(conn->send(m).has_value());
    }
    void onPayload(const QByteArray& payload) {
        auto parsed = ipc::parseMessage<pb::WorkerToCore>(payload);
        ASSERT_TRUE(parsed.has_value());
        const pb::WorkerToCore& m = *parsed;
        if (m.sequence() <= lastSeq) seqMonotonic = false;
        lastSeq = m.sequence();
        events.push_back(m);
        if (m.has_hello()) {
            auto v = ipc::verifyWorkerHello(m.hello(), token, session);
            pb::CoreToWorker r;
            r.mutable_hello_reply()->set_accepted(v.has_value());
            r.mutable_hello_reply()->set_schema_version(v ? *v : 0);
            send(r);
            helloOk = v.has_value();
        } else if (m.has_authentication_requested()) {
            pb::CoreToWorker r;
            auto* c = r.mutable_provide_credential();
            c->set_request_id(m.authentication_requested().request_id());
            c->set_kind(m.authentication_requested().kind());
            c->set_inline_secret(password);
            send(r);
        } else if (m.has_peer_identity_observed() && m.peer_identity_observed().request_id() != 0) {
            pb::CoreToWorker r;
            auto* d = r.mutable_certificate_decision();
            d->set_request_id(m.peer_identity_observed().request_id());
            d->set_accept(acceptCert);
            d->set_fingerprint_sha256(m.peer_identity_observed().identity().fingerprint_sha256());
            send(r);
        } else if (m.has_clipboard_request()) {
            pb::CoreToWorker r;
            auto* d = r.mutable_clipboard_data();
            d->set_offer_id(m.clipboard_request().offer_id());
            d->set_format(pb::CLIPBOARD_FORMAT_TEXT_UTF8);
            d->set_data(clipboardText);
            send(r);
        }
    }
    pb::CoreToWorker makeConnect(std::uint16_t port, pb::SecurityLevel level = pb::SECURITY_LEVEL_TRUST_ON_FIRST_USE) {
        pb::CoreToWorker m;
        auto* c = m.mutable_connect();
        c->set_host("127.0.0.1");
        c->set_port(port);
        c->mutable_security()->set_level(level);
        c->mutable_clipboard_policy()->set_direction(pb::CLIPBOARD_DIRECTION_BIDIRECTIONAL);
        c->mutable_clipboard_policy()->set_allow_text(true);
        c->set_initial_visibility(pb::VISIBILITY_TIER_FOCUSED);
        c->set_connect_timeout_ms(5000);
        return m;
    }
    template <typename P>
    const pb::WorkerToCore* find(P&& pred) const {
        for (const auto& e : events) if (pred(e)) return &e;
        return nullptr;
    }
    const pb::ConnectionStateChanged* state(pb::WorkerConnectionState s) const {
        const auto* e = find([s](const pb::WorkerToCore& m) { return m.has_connection_state_changed() && m.connection_state_changed().state() == s; });
        return e ? &e->connection_state_changed() : nullptr;
    }
    bool settled() const { return state(pb::WORKER_CONNECTION_STATE_CONNECTED) || state(pb::WORKER_CONNECTION_STATE_FAILED); }
    const pb::FrameSurfaceCreated* surface() const {
        const pb::FrameSurfaceCreated* last = nullptr;
        for (const auto& e : events) if (e.has_frame_surface_created()) last = &e.frame_surface_created();
        return last;
    }
    const pb::Capabilities* caps() const {
        const pb::Capabilities* last = nullptr;
        for (const auto& e : events) if (e.has_capabilities_changed()) last = &e.capabilities_changed().capabilities();
        return last;
    }
    void key(std::uint32_t usage, std::uint32_t unicode, bool pressed, std::uint32_t keysym = 0) {
        pb::CoreToWorker m;
        auto* k = m.mutable_input()->mutable_keyboard();
        k->set_physical_usage(usage);
        k->set_unicode_scalar(unicode);
        k->set_keysym(keysym);
        k->set_pressed(pressed);
        send(m);
    }
    void pointer(int x, int y, std::uint32_t buttons, int wheelY = 0) {
        pb::CoreToWorker m;
        auto* p = m.mutable_input()->mutable_pointer();
        p->set_x(x);
        p->set_y(y);
        p->set_buttons(buttons);
        p->set_wheel_delta_y(wheelY);
        send(m);
    }
    ~FakeCore() {
        if (proc.state() != QProcess::NotRunning) { proc.kill(); proc.waitForFinished(3000); }
    }
};

std::optional<std::uint32_t> ringPixel(frame::FrameRingReader& reader, std::uint32_t x, std::uint32_t y) {
    auto view = reader.acquireLatest(frame::AcquireMode::AllowRepeat);
    if (!view) return std::nullopt;
    std::optional<std::uint32_t> out;
    if (x < view->width && y < view->height) {
        std::uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const std::uint8_t*>(view->pixels.data()) + static_cast<std::size_t>(y) * view->stride + x * 4, 4);
        out = v;
    }
    reader.release();
    return out;
}
std::size_t ringCount(frame::FrameRingReader& reader, std::uint32_t colour) {
    auto view = reader.acquireLatest(frame::AcquireMode::AllowRepeat);
    if (!view) return 0;
    std::size_t n = 0;
    for (std::uint32_t y = 0; y < view->height; ++y)
        for (std::uint32_t x = 0; x < view->width; ++x) {
            std::uint32_t v = 0;
            std::memcpy(&v, reinterpret_cast<const std::uint8_t*>(view->pixels.data()) + static_cast<std::size_t>(y) * view->stride + x * 4, 4);
            n += (v | 0xFF000000u) == colour;
        }
    reader.release();
    return n;
}

class VncWorker : public ::testing::Test {
protected:
    void SetUp() override {
        if (env("RWS_VNC_WORKER_BIN").empty()) GTEST_SKIP() << "RWS_VNC_WORKER_BIN not set (run via ctest)";
    }
};
}  // namespace

TEST_F(VncWorker, SyntheticServerFullSessionAsCore) {
    rfb::testing::SyntheticServerOptions opt;
    rfb::testing::SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    FakeCore core;
    core.launch();
    auto connect = core.makeConnect(server.port());
    (*connect.mutable_connect()->mutable_protocol_options())["vnc.allow_none"] = "true";  // explicit test mode, loopback
    core.send(connect);
    ASSERT_TRUE(pump([&] { return core.settled(); }));
    ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr) << core.events.back().ShortDebugString();
    EXPECT_EQ(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);  // no secret needed

    // surface announced, ring readable, pixels match the deterministic pattern
    ASSERT_TRUE(pump([&] { return core.surface() != nullptr && core.find([](const auto& e) { return e.has_frame_ready(); }); }));
    const pb::FrameSurfaceCreated sf = *core.surface();
    EXPECT_EQ(sf.width(), 320u);
    EXPECT_EQ(sf.height(), 240u);
    EXPECT_EQ(sf.pixel_format(), pb::PIXEL_FORMAT_BGRX8888);
    EXPECT_EQ(sf.generation(), 1u);
    EXPECT_EQ(sf.shm_name(), frame::makeRingName(core.session, 1));
    auto reader = frame::FrameRingReader::open(sf.shm_name());
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    for (auto [x, y] : {std::pair{3u, 3u}, {40u, 40u}, {200u, 50u}, {10u, 200u}, {250u, 150u}}) {
        const auto px = ringPixel(*reader, x, y);
        ASSERT_TRUE(px.has_value());
        EXPECT_EQ(*px | 0xFF000000u, rfb::testing::patternPixel(x, y, 320, 240, 0)) << x << "," << y;
    }

    // capabilities are honest
    ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->video().dynamic_resolution() && core.caps()->video().remote_cursor(); }));
    EXPECT_EQ(core.caps()->protocol(), pb::PROTOCOL_VNC);
    EXPECT_EQ(core.caps()->mode(), pb::SESSION_MODE_CONSOLE_MIRROR);
    EXPECT_FALSE(core.caps()->audio().playback());
    EXPECT_FALSE(core.caps()->clipboard().files());
    EXPECT_TRUE(core.caps()->clipboard().text());
    EXPECT_FALSE(core.caps()->identity().encrypted_transport());
    ASSERT_NE(core.find([](const auto& e) { return e.has_cursor_changed() && e.cursor_changed().has_shape(); }), nullptr);

    // input: bare HID usage, page-qualified usage, explicit keysym, pointer + wheel, special key, release-all
    core.key(0x04, 'a', true);
    core.key(0x04, 'a', false);
    core.key(0x00070028, 0, true);   // Enter (page-qualified)
    core.key(0x00070028, 0, false);
    core.key(0, 0, true, 0xFFE1);    // Shift_L by keysym, left pressed
    core.pointer(30, 40, pb::POINTER_BUTTON_MASK_LEFT | pb::POINTER_BUTTON_MASK_RIGHT);
    core.pointer(31, 41, pb::POINTER_BUTTON_MASK_LEFT, -120);
    { pb::CoreToWorker m; m.mutable_release_all_input(); core.send(m); }
    { pb::CoreToWorker m; m.mutable_send_special_key()->set_key(pb::SPECIAL_KEY_ALT_F4); core.send(m); }
    std::vector<InputEvent> keys, ptrs;
    ASSERT_TRUE(pump([&] {
        keys.clear(); ptrs.clear();
        for (const auto& e : server.events()) {
            if (e.kind == InputEvent::Kind::Key) keys.push_back(e);
            if (e.kind == InputEvent::Kind::Pointer) ptrs.push_back(e);
        }
        return keys.size() >= 10 && ptrs.size() >= 5;
    })) << keys.size() << " keys, " << ptrs.size() << " pointer events";
    EXPECT_EQ(keys[0].keysym, 0x61u); EXPECT_TRUE(keys[0].down);
    EXPECT_EQ(keys[1].keysym, 0x61u); EXPECT_FALSE(keys[1].down);
    EXPECT_EQ(keys[2].keysym, 0xFF0Du); EXPECT_TRUE(keys[2].down);
    EXPECT_EQ(keys[4].keysym, 0xFFE1u); EXPECT_TRUE(keys[4].down);
    EXPECT_EQ(keys[5].keysym, 0xFFE1u); EXPECT_FALSE(keys[5].down);  // ReleaseAllInput
    EXPECT_EQ(keys[6].keysym, 0xFFE9u); EXPECT_EQ(keys[7].keysym, 0xFFC1u);  // Alt+F4
    EXPECT_EQ(ptrs[0].x, 30); EXPECT_EQ(ptrs[0].y, 40); EXPECT_EQ(ptrs[0].buttons, 1 | 4);
    EXPECT_EQ(ptrs[1].buttons, 1);
    EXPECT_EQ(ptrs[2].buttons, 1 | 16);  // wheel down pulse
    EXPECT_EQ(ptrs[3].buttons, 1);
    EXPECT_EQ(ptrs[4].buttons, 0);       // ReleaseAllInput

    // clipboard: controller -> remote (offer, lazy request, data), and remote -> controller (server echoes)
    {
        pb::CoreToWorker m;
        auto* o = m.mutable_offer_clipboard();
        o->set_offer_id("0123456789abcdef");
        o->add_formats()->set_format(pb::CLIPBOARD_FORMAT_TEXT_UTF8);
        core.send(m);
    }
    ASSERT_TRUE(pump([&] {
        for (const auto& e : server.events()) if (e.kind == InputEvent::Kind::CutText && e.text == "to-remote") return true;
        return false;
    }));
    ASSERT_TRUE(pump([&] { return core.find([](const auto& e) { return e.has_clipboard_offer(); }) != nullptr; }));
    {
        const auto& offer = core.find([](const auto& e) { return e.has_clipboard_offer(); })->clipboard_offer();
        EXPECT_EQ(offer.origin_session_id(), core.session.value.toBytes());
        pb::CoreToWorker m;
        m.mutable_clipboard_request()->set_offer_id(offer.offer_id());
        m.mutable_clipboard_request()->set_format(pb::CLIPBOARD_FORMAT_TEXT_UTF8);
        core.send(m);
    }
    ASSERT_TRUE(pump([&] { return core.find([](const auto& e) { return e.has_clipboard_data(); }) != nullptr; }));
    EXPECT_EQ(core.find([](const auto& e) { return e.has_clipboard_data(); })->clipboard_data().data(), "echo:to-remote");

    // resize: NEW ring announced, then the old one destroyed
    {
        pb::CoreToWorker m;
        m.mutable_request_resolution()->mutable_display()->set_width(400);
        m.mutable_request_resolution()->mutable_display()->set_height(300);
        core.send(m);
    }
    ASSERT_TRUE(pump([&] { return core.surface()->generation() == 2 && core.find([](const auto& e) { return e.has_frame_surface_destroyed(); }); }));
    EXPECT_EQ(core.surface()->width(), 400u);
    EXPECT_EQ(core.find([](const auto& e) { return e.has_frame_surface_destroyed(); })->frame_surface_destroyed().generation(), 1u);
    auto reader2 = frame::FrameRingReader::open(core.surface()->shm_name());
    ASSERT_TRUE(reader2.has_value());
    ASSERT_TRUE(pump([&] { const auto px = ringPixel(*reader2, 300, 40); return px && (*px | 0xFF000000u) == rfb::testing::patternPixel(300, 40, 400, 300, 0); }));
    EXPECT_FALSE(frame::FrameRingReader::open(sf.shm_name()).has_value());  // old ring unlinked

    ASSERT_TRUE(pump([&] { return core.find([](const auto& e) { return e.has_metrics_updated() && e.metrics_updated().frames_published() > 0; }) != nullptr; }, 5s));
    EXPECT_TRUE(core.seqMonotonic);

    // worker exits when the socket closes and removes its shm object
    const std::string ring2 = core.surface()->shm_name();
    core.conn->close();
    ASSERT_TRUE(pump([&] { return core.proc.state() == QProcess::NotRunning; }, 8s)) << "worker did not exit after IPC close";
    EXPECT_EQ(core.proc.exitCode(), 0);
    EXPECT_FALSE(frame::FrameRingReader::open(ring2).has_value());
}

TEST_F(VncWorker, WrongPasswordAndPolicyRefusalAreDistinctFailures) {
    rfb::testing::SyntheticServerOptions opt;
    opt.vncAuth = true;
    opt.password = "rightpw1";
    rfb::testing::SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    {
        FakeCore core;
        core.password = "wrongpw1";
        core.launch();
        auto m = core.makeConnect(server.port());
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        const auto* failed = core.state(pb::WORKER_CONNECTION_STATE_FAILED);
        ASSERT_NE(failed, nullptr);
        EXPECT_EQ(failed->error().code(), pb::ERROR_CODE_UNAUTHENTICATED);
        EXPECT_EQ(failed->detail(), "authentication_failed");
        const auto* auth = core.find([](const auto& e) { return e.has_authentication_requested(); });
        ASSERT_NE(auth, nullptr);
        EXPECT_EQ(auth->authentication_requested().kind(), pb::CREDENTIAL_KIND_VNC_PASSWORD);
        EXPECT_EQ(core.surface(), nullptr);
        // the worker stays alive and accepts a new Connect with the right password
        core.events.clear();
        core.password = "rightpw1";
        auto again = core.makeConnect(server.port());
        core.send(again);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        EXPECT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
        pb::CoreToWorker bye;
        bye.mutable_shutdown();
        core.send(bye);
        ASSERT_TRUE(pump([&] { return core.proc.state() == QProcess::NotRunning; }, 8s));
        EXPECT_NE(core.find([](const auto& e) { return e.has_worker_exiting(); }), nullptr);
    }
    {
        FakeCore core;  // profile demands encryption: legacy VNC auth is refused before any secret is requested
        core.password = "rightpw1";
        core.launch();
        auto m = core.makeConnect(server.port(), pb::SECURITY_LEVEL_REQUIRE_VERIFIED);
        m.mutable_connect()->mutable_security()->set_require_encryption(true);
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        const auto* failed = core.state(pb::WORKER_CONNECTION_STATE_FAILED);
        ASSERT_NE(failed, nullptr);
        EXPECT_EQ(failed->error().code(), pb::ERROR_CODE_PERMISSION_DENIED);
        EXPECT_EQ(failed->detail(), "insecure_transport_refused");
        EXPECT_EQ(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);
    }
}

// ---------------------------------------------------------------- real Xvnc
namespace {
struct Xvnc {
    fs::path dir;
    std::vector<pid_t> pids;
    int display = 0;
    std::uint16_t port = 0;
    Xvnc() {
        static int counter = 0;
        display = 400 + (static_cast<int>(getpid()) % 200) + counter++;
        port = static_cast<std::uint16_t>(16900 + display);
        dir = fs::temp_directory_path() / ("rws-vncworker-" + std::to_string(getpid()) + "-" + std::to_string(display));
        fs::create_directories(dir);
    }
    ~Xvnc() {
        for (pid_t p : pids) kill(p, SIGTERM);
        for (pid_t p : pids) { int st = 0; waitpid(p, &st, 0); }
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    void spawn(std::vector<std::string> args) {
        const pid_t pid = fork();
        if (pid == 0) {
            (void)!std::freopen("/dev/null", "w", stderr);
            (void)!std::freopen("/dev/null", "w", stdout);
            setenv("DISPLAY", (":" + std::to_string(display)).c_str(), 1);
            std::vector<char*> argv;
            for (auto& a : args) argv.push_back(a.data());
            argv.push_back(nullptr);
            execvp(argv[0], argv.data());
            _exit(127);
        }
        pids.push_back(pid);
    }
    bool portOpen() const {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(port);
        const bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
        close(fd);
        return ok;
    }
    std::string passwordFile(const std::string& password) {
        const std::uint8_t fixedKey[8] = {23, 82, 107, 6, 35, 78, 88, 7};
        std::uint8_t plain[16] = {0}, out[16];
        std::memcpy(plain, password.data(), std::min<std::size_t>(password.size(), 8));
        rfb::vncAuthResponse(fixedKey, plain, out);
        const std::string path = (dir / "passwd").string();
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(out), 8);
        f.close();
        chmod(path.c_str(), 0600);
        return path;
    }
    bool start(const std::vector<std::string>& extra) {
        std::vector<std::string> args = {"Xvnc", ":" + std::to_string(display), "-rfbport", std::to_string(port), "-localhost",
                                         "-geometry", "640x480", "-depth", "24", "-AcceptSetDesktopSize=1"};
        args.insert(args.end(), extra.begin(), extra.end());
        spawn(args);
        return pump([&] { return portOpen(); }, 10s);
    }
};
}  // namespace

TEST_F(VncWorker, RealXvncVncAuthFramesAndInput) {
    if (access("/usr/bin/Xvnc", X_OK) != 0) GTEST_SKIP() << "Xvnc not installed";
    Xvnc x;
    ASSERT_TRUE(x.start({"-SecurityTypes", "VncAuth", "-PasswordFile", x.passwordFile("tiger42x")}));
    const std::string typed = (x.dir / "typed.txt").string();
    x.spawn({"xterm", "-bg", "#336699", "-fg", "#f0f0f0", "-geometry", "90x30+0+0", "-e", "sh", "-c",
             "read line; printf '%s' \"$line\" > '" + typed + "'; sleep 60"});
    FakeCore core;
    core.password = "tiger42x";
    core.launch();
    auto m = core.makeConnect(x.port);
    core.send(m);
    ASSERT_TRUE(pump([&] { return core.settled(); }));
    ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
    ASSERT_NE(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);
    ASSERT_TRUE(pump([&] { return core.surface() != nullptr; }));
    EXPECT_EQ(core.surface()->width(), 640u);
    auto reader = frame::FrameRingReader::open(core.surface()->shm_name());
    ASSERT_TRUE(reader.has_value());
    ASSERT_TRUE(pump([&] { return ringCount(*reader, 0xFF336699u) > 50000; }, 15s)) << ringCount(*reader, 0xFF336699u);
    std::printf("[vnc-worker/xvnc] ring %ux%u pixels of #336699 = %zu\n", core.surface()->width(), core.surface()->height(),
                ringCount(*reader, 0xFF336699u));
    const std::string disp = "DISPLAY=:" + std::to_string(x.display) + " ";
    core.pointer(123, 77, 0);
    ASSERT_TRUE(pump([&] { return sh(disp + "xdotool getmouselocation 2>/dev/null").find("x:123 y:77") != std::string::npos; }));
    const std::pair<std::uint32_t, char> keys[] = {{0x15, 'r'}, {0x1A, 'w'}, {0x16, 's'}, {0x1E, '1'}};  // HID usages
    for (auto [usage, ch] : keys) {
        core.key(usage, static_cast<std::uint32_t>(ch), true);
        core.key(usage, static_cast<std::uint32_t>(ch), false);
    }
    core.key(0x28, 0, true);
    core.key(0x28, 0, false);
    ASSERT_TRUE(pump([&] {
        std::ifstream f(typed);
        std::string line;
        std::getline(f, line);
        return line == "rws1";
    })) << sh("cat '" + typed + "' 2>&1");
    // resize through the real server
    ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->video().dynamic_resolution(); }));
    pb::CoreToWorker r;
    r.mutable_request_resolution()->mutable_display()->set_width(800);
    r.mutable_request_resolution()->mutable_display()->set_height(600);
    core.send(r);
    ASSERT_TRUE(pump([&] { return core.surface()->width() == 800 && core.surface()->height() == 600; }));
    EXPECT_NE(sh(disp + "xdpyinfo 2>/dev/null | grep dimensions").find("800x600"), std::string::npos);
    core.conn->close();
    ASSERT_TRUE(pump([&] { return core.proc.state() == QProcess::NotRunning; }, 8s));
}

TEST_F(VncWorker, RealXvncX509TofuThenPinMismatchFailsClosed) {
    if (access("/usr/bin/Xvnc", X_OK) != 0) GTEST_SKIP() << "Xvnc not installed";
    Xvnc x;
    const std::string cert = (x.dir / "cert.pem").string(), key = (x.dir / "key.pem").string();
    sh("openssl req -x509 -newkey rsa:2048 -nodes -keyout '" + key + "' -out '" + cert + "' -subj /CN=localhost -days 2 2>&1");
    ASSERT_TRUE(fs::exists(cert));
    if (!x.start({"-SecurityTypes", "X509Vnc", "-X509Cert", cert, "-X509Key", key, "-PasswordFile", x.passwordFile("tiger42x")}))
        GTEST_SKIP() << "Xvnc without X509Vnc support";
    std::string fingerprint;
    {
        FakeCore core;  // trust on first use: worker asks, core accepts
        core.password = "tiger42x";
        core.launch();
        auto m = core.makeConnect(x.port);
        m.mutable_connect()->mutable_security()->set_require_encryption(true);
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
        const auto* id = core.find([](const auto& e) { return e.has_peer_identity_observed(); });
        ASSERT_NE(id, nullptr);
        EXPECT_NE(id->peer_identity_observed().request_id(), 0u);
        EXPECT_TRUE(id->peer_identity_observed().identity().encrypted_transport());
        fingerprint = id->peer_identity_observed().identity().fingerprint_sha256();
        EXPECT_EQ(fingerprint.size(), 64u);
        ASSERT_TRUE(pump([&] { return core.caps() != nullptr && core.find([](const auto& e) { return e.has_frame_ready(); }); }));
        EXPECT_TRUE(core.caps()->identity().encrypted_transport());
        EXPECT_TRUE(core.caps()->identity().peer_verified());
        std::printf("[vnc-worker/xvnc-tls] fingerprint=%s\n", fingerprint.c_str());
    }
    {
        FakeCore core;  // matching pin: no question asked
        core.password = "tiger42x";
        core.launch();
        auto m = core.makeConnect(x.port, pb::SECURITY_LEVEL_REQUIRE_VERIFIED);
        m.mutable_connect()->mutable_security()->set_pinned_fingerprint_sha256(fingerprint);
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
        const auto* id = core.find([](const auto& e) { return e.has_peer_identity_observed(); });
        ASSERT_NE(id, nullptr);
        EXPECT_EQ(id->peer_identity_observed().request_id(), 0u);
        EXPECT_TRUE(id->peer_identity_observed().matches_pinned());
    }
    {
        FakeCore core;  // changed identity: reported and refused, credentials never requested
        core.password = "tiger42x";
        core.launch();
        auto m = core.makeConnect(x.port);
        m.mutable_connect()->mutable_security()->set_pinned_fingerprint_sha256(std::string(64, '0'));
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        const auto* failed = core.state(pb::WORKER_CONNECTION_STATE_FAILED);
        ASSERT_NE(failed, nullptr);
        EXPECT_EQ(failed->error().code(), pb::ERROR_CODE_IDENTITY_MISMATCH);
        const auto* id = core.find([](const auto& e) { return e.has_peer_identity_observed(); });
        ASSERT_NE(id, nullptr);
        EXPECT_TRUE(id->peer_identity_observed().changed_from_pinned());
        EXPECT_EQ(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);
    }
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    log::setLevel(log::Level::Warn);
    return RUN_ALL_TESTS();
}
