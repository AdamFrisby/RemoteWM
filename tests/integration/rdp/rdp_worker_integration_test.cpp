// Plays the role of rws-core for rws-rdp-worker (docs/protocol/worker-launch.md) against the
// freerdp-shadow server started by run_rdp_integration.sh.
#include "rws/frame/frame_ring.h"  // before Qt headers (`slots` member)

#include <gtest/gtest.h>

#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

#include <QCoreApplication>
#include <QDir>
#include <QProcess>

#include "worker_control.pb.h"

#include "rws/base/log.h"
#include "rws/ipc/auth.h"
#include "rws/ipc/paths.h"
#include "rws/ipc/server.h"

using namespace rws;
namespace pb = rws::v1;
using namespace std::chrono_literals;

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
std::string slurp(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
template <typename F>
bool pump(F&& pred, std::chrono::milliseconds timeout = 15s) {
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
    std::string password = env("RWS_RDP_TEST_PASSWORD");
    bool acceptCert = true;
    bool helloOk = false;
    std::uint64_t lastSeq = 0;
    bool seqMonotonic = true;
    std::uint64_t coreSeq = 0;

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
        proc.start(QString::fromStdString(env("RWS_RDP_WORKER_BIN")),
                   {"--session-id", QString::fromStdString(session.toString()), "--ipc", path, "--token-stdin"});
        ASSERT_TRUE(proc.waitForStarted(5000));
        QByteArray hex = QByteArray::fromStdString(token).toHex() + "\n";
        proc.write(hex);
        proc.closeWriteChannel();
        ASSERT_TRUE(pump([&] { return helloOk; }, 10s)) << "no valid hello";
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
            c->set_kind(pb::CREDENTIAL_KIND_PASSWORD);
            c->set_username(env("RWS_RDP_TEST_USER"));
            c->set_inline_secret(password);
            send(r);
        } else if (m.has_peer_identity_observed() && m.peer_identity_observed().request_id() != 0) {
            pb::CoreToWorker r;
            auto* d = r.mutable_certificate_decision();
            d->set_request_id(m.peer_identity_observed().request_id());
            d->set_accept(acceptCert);
            d->set_fingerprint_sha256(m.peer_identity_observed().identity().fingerprint_sha256());
            send(r);
        }
    }
    pb::SecurityLevel level = pb::SECURITY_LEVEL_TRUST_ON_FIRST_USE;
    pb::VisibilityTier tier = pb::VISIBILITY_TIER_FOCUSED;
    bool zeroDisplay = false;
    void connect(const std::string& pin = {}) {
        pb::CoreToWorker m;
        auto* c = m.mutable_connect();
        c->set_host(env("RWS_RDP_TEST_HOST"));
        c->set_port(static_cast<std::uint32_t>(std::atoi(env("RWS_RDP_TEST_PORT").c_str())));
        c->set_username(env("RWS_RDP_TEST_USER"));
        c->mutable_security()->set_level(level);
        c->mutable_security()->set_require_nla(true);
        c->mutable_security()->set_pinned_fingerprint_sha256(pin);
        if (!zeroDisplay) {
            c->mutable_display()->set_width(1024);
            c->mutable_display()->set_height(768);
        }
        c->mutable_clipboard_policy()->set_direction(pb::CLIPBOARD_DIRECTION_BIDIRECTIONAL);
        c->mutable_clipboard_policy()->set_allow_text(true);
        c->set_initial_visibility(tier);
        c->set_connect_timeout_ms(5000);
        send(m);
    }
    template <typename P>
    const pb::WorkerToCore* find(P&& pred) const {
        for (const auto& e : events) if (pred(e)) return &e;
        return nullptr;
    }
    bool sawState(pb::WorkerConnectionState s) const {
        return find([s](const pb::WorkerToCore& e) { return e.has_connection_state_changed() && e.connection_state_changed().state() == s; });
    }
    const pb::FrameSurfaceCreated* surface() const {
        const pb::FrameSurfaceCreated* last = nullptr;
        for (const auto& e : events) if (e.has_frame_surface_created()) last = &e.frame_surface_created();
        return last;
    }
    std::string dump() const {
        std::string out;
        for (const auto& e : events) {
            if (e.has_frame_ready()) { out += "F"; continue; }
            out += "\n[" + std::to_string(e.event_case()) + "] ";
            if (e.has_metrics_updated() || e.has_connection_state_changed() || e.has_frame_surface_created() || e.has_frame_surface_destroyed())
                out += e.ShortDebugString();
        }
        return out;
    }
    ~FakeCore() {
        if (proc.state() != QProcess::NotRunning) { proc.kill(); proc.waitForFinished(3000); }
    }
};

bool ringPixelIs(frame::FrameRingReader& reader, std::uint32_t x, std::uint32_t y, int r, int g, int b) {
    auto view = reader.acquireLatest(frame::AcquireMode::AllowRepeat);
    if (!view) { if (getenv("RWS_DBG")) std::fprintf(stderr, "no view published=%llu\n", (unsigned long long)reader.publishedFrame()); return false; }
    bool ok = false;
    if (getenv("RWS_DBG")) std::fprintf(stderr, "view %ux%u stride=%u bytes=%zu\n", view->width, view->height, view->stride, view->pixels.size());
    if (x < view->width && y < view->height) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(view->pixels.data()) + static_cast<std::size_t>(y) * view->stride + x * 4;
        if (getenv("RWS_DBG")) std::fprintf(stderr, "px %d %d %d seq=%llu\n", p[2], p[1], p[0], (unsigned long long)view->sequence);
        ok = std::abs(p[2] - r) <= 12 && std::abs(p[1] - g) <= 12 && std::abs(p[0] - b) <= 12;
    }
    reader.release();
    return ok;
}

class RdpWorker : public ::testing::Test {
protected:
    void SetUp() override {
        if (env("RWS_RDP_TEST_PORT").empty() || env("RWS_RDP_WORKER_BIN").empty()) GTEST_SKIP() << "run via run_rdp_integration.sh";
        sh(env("RWS_X11_SOLID_ROOT") + " 3366cc");
    }
};
}  // namespace

TEST_F(RdpWorker, A_FullSessionAsCore) {
    FakeCore core;
    core.launch();
    ASSERT_TRUE(pump([&] { return core.find([](const auto& e) { return e.has_worker_ready(); }) != nullptr; }));
    core.connect();
    ASSERT_TRUE(pump([&] { return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) || core.sawState(pb::WORKER_CONNECTION_STATE_FAILED); }, 20s));
    ASSERT_TRUE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED));

    // identity + auth went through core
    const auto* id = core.find([](const auto& e) { return e.has_peer_identity_observed(); });
    ASSERT_NE(id, nullptr);
    EXPECT_NE(id->peer_identity_observed().request_id(), 0u);
    EXPECT_EQ(id->peer_identity_observed().identity().fingerprint_sha256().size(), 64u);
    EXPECT_TRUE(id->peer_identity_observed().identity().encrypted_transport());
    ASSERT_NE(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);

    // surface announced and ring readable with the expected colour
    ASSERT_TRUE(pump([&] { return core.surface() != nullptr; }));
    pump([] { return false; }, 500ms);  // let a possible early server-side resize settle
    const pb::FrameSurfaceCreated sf = *core.surface();
    EXPECT_EQ(sf.width(), 1024u);
    EXPECT_EQ(sf.height(), 768u);
    EXPECT_EQ(sf.pixel_format(), pb::PIXEL_FORMAT_BGRX8888);
    EXPECT_GE(sf.stride(), 1024u * 4);
    EXPECT_GE(sf.generation(), 1u);
    EXPECT_EQ(sf.shm_name(), frame::makeRingName(core.session, sf.generation()));
    auto reader = frame::FrameRingReader::open(sf.shm_name());
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    ASSERT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x33, 0x66, 0xcc); }, 10s)) << core.dump();
    ASSERT_TRUE(pump([&] { return core.find([](const auto& e) { return e.has_frame_ready(); }) != nullptr; }));
    const auto* fr = core.find([](const auto& e) { return e.has_frame_ready(); });
    EXPECT_GE(fr->frame_ready().generation(), 1u);
    EXPECT_GE(fr->frame_ready().frame_sequence(), 1u);

    // damage reaches the ring
    sh(env("RWS_X11_SOLID_ROOT") + " cc3300");
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0xcc, 0x33, 0x00); }, 10s));

    // capabilities: only what was negotiated; audio honestly false
    const pb::WorkerToCore* capsEv = nullptr;
    ASSERT_TRUE(pump([&] { return (capsEv = core.find([](const auto& e) { return e.has_capabilities_changed(); })) != nullptr; }));
    const auto& caps = capsEv->capabilities_changed().capabilities();
    EXPECT_EQ(caps.protocol(), pb::PROTOCOL_RDP);
    EXPECT_FALSE(caps.audio().playback());
    EXPECT_FALSE(caps.video().multi_monitor());
    EXPECT_TRUE(caps.input().physical_scancodes());
    EXPECT_TRUE(caps.identity().encrypted_transport());

    // input: pointer (absolute + button) and keyboard (HID usage 0x04 = 'a') via CoreToWorker.input
    auto pointer = [&](int x, int y, std::uint32_t buttons) {
        pb::CoreToWorker m;
        auto* p = m.mutable_input()->mutable_pointer();
        p->set_x(x); p->set_y(y); p->set_buttons(buttons);
        core.send(m);
    };
    auto key = [&](std::uint32_t usage, bool down) {
        pb::CoreToWorker m;
        auto* k = m.mutable_input()->mutable_keyboard();
        k->set_physical_usage(usage); k->set_pressed(down);
        core.send(m);
    };
    pointer(222, 111, 0);
    EXPECT_TRUE(pump([&] { return sh("xdotool getmouselocation").find("x:222 y:111") != std::string::npos; }, 5s)) << sh("xdotool getmouselocation");
    const std::string xevLog = env("RWS_RDP_TEST_XEV_LOG");
    const auto logBase = slurp(xevLog).size();
    pointer(150, 120, 0);
    pump([] { return false; }, 300ms);
    pointer(150, 120, pb::POINTER_BUTTON_MASK_LEFT);
    pointer(150, 120, 0);
    key(0x04, true);
    key(0x04, false);
    EXPECT_TRUE(pump([&] {
        const std::string l = slurp(xevLog).substr(logBase);
        return l.find("ButtonPress") != std::string::npos && l.find("keysym 0x61, a") != std::string::npos;
    }, 5s)) << sh("tail -20 " + xevLog);
    // held modifier released by ReleaseAllInput
    key(0xE1, true);  // left shift
    EXPECT_TRUE(pump([&] { return slurp(xevLog).substr(logBase).find("Shift_L") != std::string::npos; }, 5s));
    {
        pb::CoreToWorker m;
        m.mutable_release_all_input();
        core.send(m);
    }
    EXPECT_TRUE(pump([&] {
        const std::string l = slurp(xevLog);
        const auto pos = l.rfind("KeyRelease");
        return pos != std::string::npos && l.find("Shift_L", pos) != std::string::npos;
    }, 5s));

    // visibility round trip keeps the session alive and frames flowing after return to visible
    {
        pb::CoreToWorker m;
        m.mutable_set_visibility()->set_tier(pb::VISIBILITY_TIER_HIDDEN_PERSISTENT);
        core.send(m);
        pb::CoreToWorker v;
        v.mutable_set_visibility()->set_tier(pb::VISIBILITY_TIER_FOCUSED);
        core.send(v);
    }
    sh(env("RWS_X11_SOLID_ROOT") + " 3366cc");
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x33, 0x66, 0xcc); }, 10s));

    // metrics ~1 Hz
    EXPECT_TRUE(pump([&] {
        int n = 0;
        for (const auto& e : core.events) if (e.has_metrics_updated() && e.metrics_updated().frames_published() > 0) ++n;
        return n >= 2;
    }, 5s));
    EXPECT_TRUE(core.seqMonotonic);
    for (const auto& e : core.events) {
        EXPECT_EQ(e.session_id(), core.session.value.toBytes());
        EXPECT_EQ(e.schema_version(), ipc::kSchemaVersion);
    }

    // worker exits when the socket closes, and removes its shm object
    ASSERT_NE(core.conn, nullptr);
    core.conn->close();
    ASSERT_TRUE(pump([&] { return core.proc.state() == QProcess::NotRunning; }, 8s)) << "worker did not exit after IPC close";
    EXPECT_EQ(core.proc.exitStatus(), QProcess::NormalExit);
    EXPECT_FALSE(frame::FrameRingReader::open(sf.shm_name()).has_value()) << "ring not unlinked on exit";
    sh(env("RWS_X11_SOLID_ROOT") + " 3366cc");
}

TEST_F(RdpWorker, B_WrongPinBlockedBeforeCredentials) {
    FakeCore core;
    core.launch();
    core.connect(std::string(64, '0'));
    ASSERT_TRUE(pump([&] { return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) || core.sawState(pb::WORKER_CONNECTION_STATE_FAILED); }, 20s));
    EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED));
    const auto* failed = core.find([](const auto& e) {
        return e.has_connection_state_changed() && e.connection_state_changed().state() == pb::WORKER_CONNECTION_STATE_FAILED;
    });
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->connection_state_changed().error().code(), pb::ERROR_CODE_IDENTITY_MISMATCH);
    EXPECT_FALSE(failed->connection_state_changed().retryable());
    const auto* id = core.find([](const auto& e) { return e.has_peer_identity_observed(); });
    ASSERT_NE(id, nullptr);
    EXPECT_TRUE(id->peer_identity_observed().changed_from_pinned());
    EXPECT_FALSE(id->peer_identity_observed().matches_pinned());
    EXPECT_EQ(id->peer_identity_observed().request_id(), 0u);
    EXPECT_EQ(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);
    EXPECT_EQ(core.surface(), nullptr);
    // worker stays alive awaiting a new Connect; Shutdown makes it announce and exit
    EXPECT_EQ(core.proc.state(), QProcess::Running);
    pb::CoreToWorker m;
    m.mutable_shutdown();
    core.send(m);
    ASSERT_TRUE(pump([&] { return core.proc.state() == QProcess::NotRunning; }, 8s));
    EXPECT_NE(core.find([](const auto& e) { return e.has_worker_exiting(); }), nullptr);
    EXPECT_EQ(core.proc.exitCode(), 0);
}

TEST_F(RdpWorker, C_TofuRejectedByCore) {
    FakeCore core;
    core.acceptCert = false;
    core.launch();
    core.connect();
    ASSERT_TRUE(pump([&] { return core.sawState(pb::WORKER_CONNECTION_STATE_FAILED); }, 20s));
    EXPECT_EQ(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);
    const auto* id = core.find([](const auto& e) { return e.has_peer_identity_observed(); });
    ASSERT_NE(id, nullptr);
    EXPECT_FALSE(id->peer_identity_observed().changed_from_pinned());  // nothing was pinned
    EXPECT_NE(id->peer_identity_observed().request_id(), 0u);
    const auto* failed = core.find([](const auto& e) {
        return e.has_connection_state_changed() && e.connection_state_changed().state() == pb::WORKER_CONNECTION_STATE_FAILED;
    });
    EXPECT_EQ(failed->connection_state_changed().error().code(), pb::ERROR_CODE_PERMISSION_DENIED);
    EXPECT_NE(failed->connection_state_changed().error().message().find("unverified"), std::string::npos);
}

TEST_F(RdpWorker, D_Kill9AffectsOnlyOneSession) {
    FakeCore a, b;
    a.launch();
    b.launch();
    a.connect();
    b.connect();
    ASSERT_TRUE(pump([&] { return a.surface() && b.surface(); }, 20s));
    pump([] { return false; }, 500ms);
    const std::string nameA = a.surface()->shm_name(), nameB = b.surface()->shm_name();
    ASSERT_NE(nameA, nameB);
    auto readerB = frame::FrameRingReader::open(nameB);
    ASSERT_TRUE(readerB.has_value());
    ASSERT_TRUE(pump([&] { return ringPixelIs(*readerB, 800, 600, 0x33, 0x66, 0xcc); }, 10s));

    ASSERT_EQ(::kill(static_cast<pid_t>(a.proc.processId()), SIGKILL), 0);
    ASSERT_TRUE(pump([&] { return a.proc.state() == QProcess::NotRunning && a.conn == nullptr; }, 8s));

    // session B: still connected, ring intact and still updating
    sh(env("RWS_X11_SOLID_ROOT") + " 00aa44");
    EXPECT_TRUE(pump([&] { return ringPixelIs(*readerB, 800, 600, 0x00, 0xaa, 0x44); }, 10s));
    EXPECT_EQ(b.proc.state(), QProcess::Running);
    EXPECT_FALSE(b.sawState(pb::WORKER_CONNECTION_STATE_FAILED));
    EXPECT_TRUE(frame::FrameRingReader::open(nameB).has_value());
    // A's ring is orphaned by SIGKILL (expected): core is responsible for unlinking by name.
    EXPECT_TRUE(frame::FrameRingReader::open(nameA).has_value());
    EXPECT_TRUE(frame::unlinkRing(nameA).has_value());
    EXPECT_FALSE(frame::FrameRingReader::open(nameA).has_value());
    sh(env("RWS_X11_SOLID_ROOT") + " 3366cc");
}

// Replays rws-core's real message order (apps/core/src/sessions.cpp): first Connect without pin
// and without a TOFU level fails closed with the observed fingerprint; after the user trusts it
// core sends a second Connect with the pin, and after CONNECTED: SetVisibility + RequestFullRefresh.
TEST_F(RdpWorker, E_CoreOrderReconnectWithPinPublishesFrames) {
    for (const auto tier : {pb::VISIBILITY_TIER_UNSPECIFIED, pb::VISIBILITY_TIER_VISIBLE, pb::VISIBILITY_TIER_THUMBNAIL,
                            pb::VISIBILITY_TIER_HIDDEN_PERSISTENT, pb::VISIBILITY_TIER_DISCONNECTED}) {
        SCOPED_TRACE(testing::Message() << "tier " << tier);
        FakeCore core;
        core.level = pb::SECURITY_LEVEL_UNSPECIFIED;
        core.tier = tier;
        core.acceptCert = false;  // first use: user has not answered yet => unverified failure, no mismatch
        core.zeroDisplay = true;  // core sends 0x0: worker default (1920x1080) != server size (1024x768)
        core.launch();
        core.connect();
        ASSERT_TRUE(pump([&] { return core.sawState(pb::WORKER_CONNECTION_STATE_FAILED); }, 20s));
        const auto* id = core.find([](const auto& e) { return e.has_peer_identity_observed(); });
        ASSERT_NE(id, nullptr);
        EXPECT_FALSE(id->peer_identity_observed().changed_from_pinned());
        EXPECT_NE(id->peer_identity_observed().request_id(), 0u);  // level unspecified + no pin => core is asked
        const std::string fp = id->peer_identity_observed().identity().fingerprint_sha256();
        core.events.clear();
        core.connect(fp);
        ASSERT_TRUE(pump([&] { return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) || core.sawState(pb::WORKER_CONNECTION_STATE_FAILED); }, 20s));
        ASSERT_TRUE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED)) << core.dump();
        {
            pb::CoreToWorker v;
            v.mutable_set_visibility()->set_tier(tier);
            core.send(v);
            pb::CoreToWorker r;
            r.mutable_request_full_refresh();
            core.send(r);
        }
        ASSERT_TRUE(pump([&] { return core.surface() != nullptr; })) << core.dump();
        pump([] { return false; }, 300ms);
        auto reader = frame::FrameRingReader::open(core.surface()->shm_name());
        ASSERT_TRUE(reader.has_value());
        EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x33, 0x66, 0xcc); }, 10s)) << core.dump();
        EXPECT_TRUE(pump([&] {
            for (const auto& e : core.events) if (e.has_metrics_updated() && e.metrics_updated().frames_published() > 0) return true;
            return false;
        }, 5s)) << core.dump();
        const auto* fr = core.find([](const auto& e) { return e.has_frame_ready(); });
        ASSERT_NE(fr, nullptr);
        EXPECT_TRUE(fr->frame_ready().full()) << "first FrameReady of a surface must be full";
        EXPECT_EQ(core.surface()->width(), 1024u);  // server-dictated size, not the requested default
        if (tier == pb::VISIBILITY_TIER_HIDDEN_PERSISTENT) {  // hidden got its initial frame; now becomes visible again
            pump([] { return false; }, 500ms);
            sh(env("RWS_X11_SOLID_ROOT") + " 884400");
            pump([] { return false; }, 500ms);
            pb::CoreToWorker v;
            v.mutable_set_visibility()->set_tier(pb::VISIBILITY_TIER_VISIBLE);
            core.send(v);
            EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x88, 0x44, 0x00); }, 10s)) << core.dump();
            sh(env("RWS_X11_SOLID_ROOT") + " 3366cc");
            pump([] { return false; }, 300ms);
        }
    }
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    log::setLevel(log::Level::Warn);
    return RUN_ALL_TESTS();
}
