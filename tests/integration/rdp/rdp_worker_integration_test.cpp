// Plays the role of remotewm-core for remotewm-rdp-worker (docs/protocol/worker-launch.md) against the
// freerdp-shadow server started by run_rdp_integration.sh.
// Covers both frame transports (sealed memfd passed with the announcement / legacy named shm) and
// both credential deliveries (one-shot descriptor / inline) of docs/protocol/fd-transport-migration.md.
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QDir>
#include <QProcess>
#include <QProcessEnvironment>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>

#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"  // before Qt headers (`slots` member)
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/paths.h"
#include "remotewm/ipc/server.h"
#include "remotewm/vault/credential_delivery.h"
#include "worker_control.pb.h"

using namespace remotewm;
namespace pb = remotewm::v1;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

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
bool pump(F&& pred, std::chrono::milliseconds timeout = 15s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (pred())
            return true;
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

// The descriptor table of a process (same uid): link targets of /proc/<pid>/fd.
std::vector<std::string> fdLinks(qint64 pid) {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/proc/" + std::to_string(pid) + "/fd", ec)) {
        std::error_code lec;
        const auto target = fs::read_symlink(e.path(), lec);
        out.push_back(lec ? std::string("?") : target.string());
    }
    return out;
}
int ringMemfds(qint64 pid) {  // sealed frame-ring memfds the process holds (writer fd, or stray duplicates)
    int n = 0;
    for (const auto& l : fdLinks(pid))
        n += l.find("memfd:remotewm-frame-ring") != std::string::npos;
    return n;
}
std::string joined(const std::vector<std::string>& v) {
    std::string o;
    for (const auto& x : v)
        o += x + "\n";
    return o;
}
ino_t inodeOf(int fd) {
    struct stat st{};
    return fstat(fd, &st) == 0 ? st.st_ino : 0;
}

struct FakeCore {
    SessionId session = SessionId::generate();
    std::string token = *ipc::generateToken();
    ipc::Server server;
    ipc::Connection* conn = nullptr;
    QProcess proc;
    std::vector<pb::WorkerToCore> events;
    std::string password = env("REMOTEWM_RDP_TEST_PASSWORD");
    // What a ProvideCredential carries. OneShot is the production contract.
    enum class Delivery { OneShot, Inline, FdFlagWithoutDescriptor };
    Delivery delivery = Delivery::OneShot;
    QStringList extraArgs;   // e.g. --fd-rings, --legacy-shm, --forbid-inline-credentials
    std::string envFdRings;  // REMOTEWM_FD_RINGS for the worker ("" = inherit the test's environment)
    std::map<std::uint64_t, vault::UniqueFd> ringFds;  // generation -> sealed memfd received with the announcement
    std::map<std::uint64_t, ino_t> ringInodes;         // generation -> identity of that memfd
    std::vector<pb::CredentialKind> credentialKinds;   // every AuthenticationRequested, in order
    pb::WorkerHello hello;
    QByteArray workerLog;  // the worker's stderr (also forwarded)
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
            QObject::connect(c, &ipc::Connection::messageReceived, c, [this, c](const QByteArray& p) {
                ipc::ReceivedFds fds = c->takeReceivedFds();  // direct slot: the only place they can be claimed
                onPayload(p, fds);
            });
            QObject::connect(c, &ipc::Connection::disconnected, c, [this] { conn = nullptr; });
        });
        QObject::connect(&proc, &QProcess::readyReadStandardError, &proc, [this] {
            const QByteArray chunk = proc.readAllStandardError();
            workerLog += chunk;
            std::fwrite(chunk.constData(), 1, static_cast<std::size_t>(chunk.size()), stderr);
        });
        if (!envFdRings.empty()) {
            QProcessEnvironment penv = QProcessEnvironment::systemEnvironment();
            penv.insert("REMOTEWM_FD_RINGS", QString::fromStdString(envFdRings));
            proc.setProcessEnvironment(penv);
        }
        QStringList args = {"--session-id", QString::fromStdString(session.toString()), "--ipc", path, "--token-stdin"};
        args += extraArgs;
        proc.start(QString::fromStdString(env("REMOTEWM_RDP_WORKER_BIN")), args);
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
    void provideCredential(const pb::AuthenticationRequested& req) {
        credentialKinds.push_back(req.kind());
        pb::CoreToWorker r;
        auto* c = r.mutable_provide_credential();
        c->set_request_id(req.request_id());
        c->set_kind(req.kind());
        c->set_username(req.kind() == pb::CREDENTIAL_KIND_GATEWAY_PASSWORD ? "gwuser" : env("REMOTEWM_RDP_TEST_USER"));
        ASSERT_NE(conn, nullptr);
        r.set_sequence(++coreSeq);
        auto secret = vault::SecureBuffer::copyFromText(password);
        ASSERT_TRUE(secret.has_value());
        switch (delivery) {
            case Delivery::OneShot: {  // what remotewm-core does: the secret never touches the control channel
                const auto sent = vault::sendCredentialOneShot(*conn, r, std::move(*secret));
                ASSERT_TRUE(sent.has_value()) << sent.error().message;
                break;
            }
            case Delivery::Inline: {
                const auto sent = vault::sendCredentialInlineForTests(*conn, r, std::move(*secret));
                ASSERT_TRUE(sent.has_value()) << sent.error().message;
                break;
            }
            case Delivery::FdFlagWithoutDescriptor:
                c->set_credential_fd_passed(true);  // protocol violation: the flag without its descriptor
                ASSERT_TRUE(conn->send(r).has_value());
                break;
        }
    }
    void onPayload(const QByteArray& payload, ipc::ReceivedFds& fds) {
        auto parsed = ipc::parseMessage<pb::WorkerToCore>(payload);
        ASSERT_TRUE(parsed.has_value());
        const pb::WorkerToCore& m = *parsed;
        if (m.sequence() <= lastSeq)
            seqMonotonic = false;
        lastSeq = m.sequence();
        events.push_back(m);
        if (m.has_frame_surface_created() && m.frame_surface_created().ring_fd_attached()) {
            // What core does: exactly one descriptor, a sealed memfd of the announced size, no name.
            const auto& f = m.frame_surface_created();
            EXPECT_TRUE(f.shm_name().empty());
            ASSERT_EQ(fds.size(), 1u);
            const auto ok = frame::checkRingFd(fds.peek(0), f.shm_size_bytes());
            EXPECT_TRUE(ok.has_value()) << ok.error().message;
            ringInodes[f.generation()] = inodeOf(fds.peek(0));
            ringFds[f.generation()] = vault::UniqueFd(fds.take(0));
        } else {
            EXPECT_TRUE(fds.empty()) << "descriptor on a message that must not carry one: " << m.event_case();
        }
        if (m.has_hello()) {
            hello = m.hello();
            auto v = ipc::verifyWorkerHello(m.hello(), token, session);
            pb::CoreToWorker r;
            r.mutable_hello_reply()->set_accepted(v.has_value());
            r.mutable_hello_reply()->set_schema_version(v ? *v : 0);
            send(r);
            helloOk = v.has_value();
        } else if (m.has_authentication_requested()) {
            provideCredential(m.authentication_requested());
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
    std::uint32_t gatewayPort = 0;  // != 0: connect through an RDP Gateway at 127.0.0.1:<port> as "gwuser"
    void connect(const std::string& pin = {}) {
        pb::CoreToWorker m;
        auto* c = m.mutable_connect();
        c->set_host(env("REMOTEWM_RDP_TEST_HOST"));
        c->set_port(static_cast<std::uint32_t>(std::atoi(env("REMOTEWM_RDP_TEST_PORT").c_str())));
        c->set_username(env("REMOTEWM_RDP_TEST_USER"));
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
        if (gatewayPort) {
            c->set_gateway_host("127.0.0.1");
            c->set_gateway_port(gatewayPort);
            c->set_gateway_username("gwuser");
        }
        send(m);
    }
    template <typename P>
    const pb::WorkerToCore* find(P&& pred) const {
        for (const auto& e : events)
            if (pred(e))
                return &e;
        return nullptr;
    }
    bool sawState(pb::WorkerConnectionState s) const {
        return find([s](const pb::WorkerToCore& e) {
            return e.has_connection_state_changed() && e.connection_state_changed().state() == s;
        });
    }
    const pb::FrameSurfaceCreated* surface() const {
        const pb::FrameSurfaceCreated* last = nullptr;
        for (const auto& e : events)
            if (e.has_frame_surface_created())
                last = &e.frame_surface_created();
        return last;
    }
    // Opens the announced ring the way the shell would: from the received descriptor (consumed) or by name.
    Result<frame::FrameRingReader> openRing(const pb::FrameSurfaceCreated& sf) {
        if (!sf.ring_fd_attached())
            return frame::FrameRingReader::open(sf.shm_name());
        const auto it = ringFds.find(sf.generation());
        if (it == ringFds.end() || !it->second.valid())
            return fail(ErrorCode::NotFound, "no descriptor received for this generation");
        return frame::FrameRingReader::openFd(it->second.release());
    }
    bool shmEntryExists() const {  // any named ring of this session left in /dev/shm
        const std::string prefix = frame::makeRingName(session, 1).substr(1, 4 + 32);
        std::error_code ec;
        for (const auto& e : fs::directory_iterator("/dev/shm", ec))
            if (e.path().filename().string().rfind(prefix, 0) == 0)
                return true;
        return false;
    }
    bool destroyed(std::uint64_t generation) const {
        return find([generation](const pb::WorkerToCore& e) {
                   return e.has_frame_surface_destroyed() && e.frame_surface_destroyed().generation() == generation;
               }) != nullptr;
    }
    const pb::ConnectionStateChanged* state(pb::WorkerConnectionState s) const {
        const auto* e = find([s](const pb::WorkerToCore& x) {
            return x.has_connection_state_changed() && x.connection_state_changed().state() == s;
        });
        return e ? &e->connection_state_changed() : nullptr;
    }
    std::string dump() const {
        std::string out;
        for (const auto& e : events) {
            if (e.has_frame_ready()) {
                out += "F";
                continue;
            }
            out += "\n[" + std::to_string(e.event_case()) + "] ";
            if (e.has_metrics_updated() || e.has_connection_state_changed() || e.has_frame_surface_created() ||
                e.has_frame_surface_destroyed())
                out += e.ShortDebugString();
        }
        return out;
    }
    ~FakeCore() {
        if (proc.state() != QProcess::NotRunning) {
            proc.kill();
            proc.waitForFinished(3000);
        }
    }
};

bool ringPixelIs(frame::FrameRingReader& reader, std::uint32_t x, std::uint32_t y, int r, int g, int b) {
    auto view = reader.acquireLatest(frame::AcquireMode::AllowRepeat);
    if (!view) {
        if (getenv("REMOTEWM_DBG"))
            std::fprintf(stderr, "no view published=%llu\n", (unsigned long long)reader.publishedFrame());
        return false;
    }
    bool ok = false;
    if (getenv("REMOTEWM_DBG"))
        std::fprintf(stderr, "view %ux%u stride=%u bytes=%zu\n", view->width, view->height, view->stride,
                     view->pixels.size());
    if (x < view->width && y < view->height) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(view->pixels.data()) +
                        static_cast<std::size_t>(y) * view->stride + x * 4;
        if (getenv("REMOTEWM_DBG"))
            std::fprintf(stderr, "px %d %d %d seq=%llu\n", p[2], p[1], p[0], (unsigned long long)view->sequence);
        ok = std::abs(p[2] - r) <= 12 && std::abs(p[1] - g) <= 12 && std::abs(p[0] - b) <= 12;
    }
    reader.release();
    return ok;
}

class RdpWorker : public ::testing::Test {
protected:
    void SetUp() override {
        if (env("REMOTEWM_RDP_TEST_PORT").empty() || env("REMOTEWM_RDP_WORKER_BIN").empty())
            GTEST_SKIP() << "run via run_rdp_integration.sh";
        sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
    }
};

enum class RingMode { Fd, LegacyShm, WorkerDefault };

void fullSessionAsCore(RingMode mode) {
    FakeCore core;
    if (mode == RingMode::Fd)
        core.extraArgs = {"--fd-rings"};
    if (mode == RingMode::LegacyShm)
        core.extraArgs = {"--legacy-shm"};
    core.launch();
    EXPECT_TRUE(core.hello.accepts_fd_credentials());
    if (mode != RingMode::WorkerDefault) {
        EXPECT_EQ(core.hello.publishes_fd_rings(), mode == RingMode::Fd);
    }
    const bool fd = core.hello.publishes_fd_rings();  // the worker announces what it is going to do
    ASSERT_TRUE(pump([&] { return core.find([](const auto& e) { return e.has_worker_ready(); }) != nullptr; }));
    core.connect();
    ASSERT_TRUE(pump(
        [&] {
            return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                   core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
        },
        20s));
    ASSERT_TRUE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED));

    // identity + auth went through core
    const auto* id = core.find([](const auto& e) { return e.has_peer_identity_observed(); });
    ASSERT_NE(id, nullptr);
    EXPECT_NE(id->peer_identity_observed().request_id(), 0u);
    EXPECT_EQ(id->peer_identity_observed().identity().fingerprint_sha256().size(), 64u);
    EXPECT_TRUE(id->peer_identity_observed().identity().encrypted_transport());
    ASSERT_NE(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);
    ASSERT_EQ(core.credentialKinds.size(), 1u);  // delivered through the one-shot descriptor (FakeCore's default)
    EXPECT_EQ(core.credentialKinds[0], pb::CREDENTIAL_KIND_PASSWORD);
    EXPECT_FALSE(core.workerLog.contains("worker.credential_inline_deprecated"));

    // surface announced and ring readable with the expected colour
    ASSERT_TRUE(pump([&] { return core.surface() != nullptr; }));
    pump([] { return false; }, 500ms);  // let a possible early server-side resize settle
    const pb::FrameSurfaceCreated sf = *core.surface();
    EXPECT_EQ(sf.width(), 1024u);
    EXPECT_EQ(sf.height(), 768u);
    EXPECT_EQ(sf.pixel_format(), pb::PIXEL_FORMAT_BGRX8888);
    EXPECT_GE(sf.stride(), 1024u * 4);
    EXPECT_GE(sf.generation(), 1u);
    EXPECT_EQ(sf.ring_fd_attached(), fd);
    if (fd) {
        EXPECT_TRUE(sf.shm_name().empty());
        ASSERT_TRUE(core.ringFds.contains(sf.generation()));
        EXPECT_FALSE(core.shmEntryExists()) << "fd mode must not create a named ring";
    } else {
        EXPECT_EQ(sf.shm_name(), frame::makeRingName(core.session, sf.generation()));
        EXPECT_TRUE(core.ringFds.empty());
    }
    auto reader = core.openRing(sf);
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    ASSERT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x33, 0x66, 0xcc); }, 10s)) << core.dump();
    // exactly one ring descriptor in the worker: the writer's (the cross-thread duplicate is gone)
    if (fd) {
        EXPECT_TRUE(pump([&] { return ringMemfds(core.proc.processId()) == 1; }, 3s))
            << joined(fdLinks(core.proc.processId()));
    } else {
        EXPECT_EQ(ringMemfds(core.proc.processId()), 0);
    }
    ASSERT_TRUE(pump([&] { return core.find([](const auto& e) { return e.has_frame_ready(); }) != nullptr; }));
    const auto* fr = core.find([](const auto& e) { return e.has_frame_ready(); });
    EXPECT_GE(fr->frame_ready().generation(), 1u);
    EXPECT_GE(fr->frame_ready().frame_sequence(), 1u);

    // damage reaches the ring
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " cc3300");
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0xcc, 0x33, 0x00); }, 10s));

    // capabilities: only what was negotiated; audio honestly false
    const pb::WorkerToCore* capsEv = nullptr;
    ASSERT_TRUE(pump(
        [&] { return (capsEv = core.find([](const auto& e) { return e.has_capabilities_changed(); })) != nullptr; }));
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
        p->set_x(x);
        p->set_y(y);
        p->set_buttons(buttons);
        core.send(m);
    };
    auto key = [&](std::uint32_t usage, bool down) {
        pb::CoreToWorker m;
        auto* k = m.mutable_input()->mutable_keyboard();
        k->set_physical_usage(usage);
        k->set_pressed(down);
        core.send(m);
    };
    pointer(222, 111, 0);
    EXPECT_TRUE(pump([&] { return sh("xdotool getmouselocation").find("x:222 y:111") != std::string::npos; }, 5s))
        << sh("xdotool getmouselocation");
    const std::string xevLog = env("REMOTEWM_RDP_TEST_XEV_LOG");
    const auto logBase = slurp(xevLog).size();
    pointer(150, 120, 0);
    pump([] { return false; }, 300ms);
    pointer(150, 120, pb::POINTER_BUTTON_MASK_LEFT);
    pointer(150, 120, 0);
    key(0x04, true);
    key(0x04, false);
    EXPECT_TRUE(pump(
        [&] {
            const std::string l = slurp(xevLog).substr(logBase);
            return l.find("ButtonPress") != std::string::npos && l.find("keysym 0x61, a") != std::string::npos;
        },
        5s))
        << sh("tail -20 " + xevLog);
    // held modifier released by ReleaseAllInput
    key(0xE1, true);  // left shift
    EXPECT_TRUE(pump([&] { return slurp(xevLog).substr(logBase).find("Shift_L") != std::string::npos; }, 5s));
    {
        pb::CoreToWorker m;
        m.mutable_release_all_input();
        core.send(m);
    }
    EXPECT_TRUE(pump(
        [&] {
            const std::string l = slurp(xevLog);
            const auto pos = l.rfind("KeyRelease");
            return pos != std::string::npos && l.find("Shift_L", pos) != std::string::npos;
        },
        5s));

    // visibility round trip keeps the session alive and frames flowing after return to visible
    {
        pb::CoreToWorker m;
        m.mutable_set_visibility()->set_tier(pb::VISIBILITY_TIER_HIDDEN_PERSISTENT);
        core.send(m);
        pb::CoreToWorker v;
        v.mutable_set_visibility()->set_tier(pb::VISIBILITY_TIER_FOCUSED);
        core.send(v);
    }
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x33, 0x66, 0xcc); }, 10s));

    // metrics ~1 Hz
    EXPECT_TRUE(pump(
        [&] {
            int n = 0;
            for (const auto& e : core.events)
                if (e.has_metrics_updated() && e.metrics_updated().frames_published() > 0)
                    ++n;
            return n >= 2;
        },
        5s));
    EXPECT_TRUE(core.seqMonotonic);
    for (const auto& e : core.events) {
        EXPECT_EQ(e.session_id(), core.session.value.toBytes());
        EXPECT_EQ(e.schema_version(), ipc::kSchemaVersion);
    }

    // worker exits when the socket closes
    ASSERT_NE(core.conn, nullptr);
    core.conn->close();
    ASSERT_TRUE(pump([&] { return core.proc.state() == QProcess::NotRunning; }, 8s))
        << "worker did not exit after IPC close";
    EXPECT_EQ(core.proc.exitStatus(), QProcess::NormalExit);
    if (fd) {  // the received descriptor outlives the worker: still mapped, still the last frame, nothing to unlink
        EXPECT_TRUE(ringPixelIs(*reader, 800, 600, 0x33, 0x66, 0xcc));
        EXPECT_FALSE(core.shmEntryExists());
    } else {
        EXPECT_FALSE(frame::FrameRingReader::open(sf.shm_name()).has_value()) << "ring not unlinked on exit";
    }
    EXPECT_FALSE(core.workerLog.contains(core.password.c_str())) << "secret in the worker log";
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
}
}  // namespace

TEST_F(RdpWorker, A_FullSessionAsCore) {
    fullSessionAsCore(RingMode::WorkerDefault);
}
TEST_F(RdpWorker, A_FullSessionAsCoreFdRings) {
    fullSessionAsCore(RingMode::Fd);
}
TEST_F(RdpWorker, A_FullSessionAsCoreLegacyShm) {
    fullSessionAsCore(RingMode::LegacyShm);
}

TEST_F(RdpWorker, B_WrongPinBlockedBeforeCredentials) {
    FakeCore core;
    core.launch();
    core.connect(std::string(64, '0'));
    ASSERT_TRUE(pump(
        [&] {
            return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                   core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
        },
        20s));
    EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED));
    const auto* failed = core.find([](const auto& e) {
        return e.has_connection_state_changed() &&
               e.connection_state_changed().state() == pb::WORKER_CONNECTION_STATE_FAILED;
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
        return e.has_connection_state_changed() &&
               e.connection_state_changed().state() == pb::WORKER_CONNECTION_STATE_FAILED;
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
    const pb::FrameSurfaceCreated sfA = *a.surface(), sfB = *b.surface();
    const bool fd = sfA.ring_fd_attached();
    const std::string nameA = sfA.shm_name(), nameB = sfB.shm_name();
    if (fd) {
        ASSERT_NE(a.ringInodes.at(sfA.generation()), b.ringInodes.at(sfB.generation()));
    } else {
        ASSERT_NE(nameA, nameB);
    }
    auto readerA = fd ? a.openRing(sfA) : Result<frame::FrameRingReader>(fail(ErrorCode::Unavailable, "unused"));
    auto readerB = b.openRing(sfB);
    ASSERT_TRUE(readerB.has_value());
    ASSERT_TRUE(pump([&] { return ringPixelIs(*readerB, 800, 600, 0x33, 0x66, 0xcc); }, 10s));

    ASSERT_EQ(::kill(static_cast<pid_t>(a.proc.processId()), SIGKILL), 0);
    ASSERT_TRUE(pump([&] { return a.proc.state() == QProcess::NotRunning && a.conn == nullptr; }, 8s));

    // session B: still connected, ring intact and still updating
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " 00aa44");
    EXPECT_TRUE(pump([&] { return ringPixelIs(*readerB, 800, 600, 0x00, 0xaa, 0x44); }, 10s));
    EXPECT_EQ(b.proc.state(), QProcess::Running);
    EXPECT_FALSE(b.sawState(pb::WORKER_CONNECTION_STATE_FAILED));
    if (fd) {
        // Nothing is orphaned by SIGKILL: no name exists, and A's ring stays readable (no SIGBUS) for as
        // long as the receiver keeps its descriptor/mapping.
        ASSERT_TRUE(readerA.has_value()) << readerA.error().message;
        EXPECT_TRUE(readerA->acquireLatest(frame::AcquireMode::AllowRepeat).has_value());
        readerA->release();
        EXPECT_FALSE(a.shmEntryExists());
        EXPECT_FALSE(b.shmEntryExists());
    } else {
        EXPECT_TRUE(frame::FrameRingReader::open(nameB).has_value());
        // A's ring is orphaned by SIGKILL (expected): core is responsible for unlinking by name.
        EXPECT_TRUE(frame::FrameRingReader::open(nameA).has_value());
        EXPECT_TRUE(frame::unlinkRing(nameA).has_value());
        EXPECT_FALSE(frame::FrameRingReader::open(nameA).has_value());
    }
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
}

// Replays remotewm-core's real message order (apps/core/src/sessions.cpp): first Connect without pin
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
        ASSERT_TRUE(pump(
            [&] {
                return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                       core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
            },
            20s));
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
        auto reader = core.openRing(*core.surface());
        ASSERT_TRUE(reader.has_value()) << reader.error().message;
        EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x33, 0x66, 0xcc); }, 10s)) << core.dump();
        EXPECT_TRUE(pump(
            [&] {
                for (const auto& e : core.events)
                    if (e.has_metrics_updated() && e.metrics_updated().frames_published() > 0)
                        return true;
                return false;
            },
            5s))
            << core.dump();
        const auto* fr = core.find([](const auto& e) { return e.has_frame_ready(); });
        ASSERT_NE(fr, nullptr);
        EXPECT_TRUE(fr->frame_ready().full()) << "first FrameReady of a surface must be full";
        EXPECT_EQ(core.surface()->width(), 1024u);            // server-dictated size, not the requested default
        if (tier == pb::VISIBILITY_TIER_HIDDEN_PERSISTENT) {  // hidden got its initial frame; now becomes visible again
            pump([] { return false; }, 500ms);
            sh(env("REMOTEWM_X11_SOLID_ROOT") + " 884400");
            pump([] { return false; }, 500ms);
            pb::CoreToWorker v;
            v.mutable_set_visibility()->set_tier(pb::VISIBILITY_TIER_VISIBLE);
            core.send(v);
            EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x88, 0x44, 0x00); }, 10s)) << core.dump();
            sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
            pump([] { return false; }, 300ms);
        }
    }
}

// ------------------------------------------------------------------------------------------
// fd transport (docs/protocol/fd-transport-migration.md)

// The transition switch: --fd-rings / --legacy-shm on the command line, REMOTEWM_FD_RINGS in the environment
// (the command line wins). The worker says in its hello what it is going to do.
TEST_F(RdpWorker, F_RingModeSwitches) {
    struct Case {
        const char* envValue;
        QStringList args;
        bool expectFd;
    };
    const Case cases[] = {
        {"1", {}, true},
        {"0", {}, false},
        {"1", {"--legacy-shm"}, false},
        {"0", {"--fd-rings"}, true},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(testing::Message() << "REMOTEWM_FD_RINGS=" << c.envValue
                                        << " args=" << c.args.join(' ').toStdString());
        FakeCore core;
        core.envFdRings = c.envValue;
        core.extraArgs = c.args;
        core.launch();
        EXPECT_EQ(core.hello.publishes_fd_rings(), c.expectFd);
        EXPECT_TRUE(core.hello.accepts_fd_credentials());
    }
}

// Production transport (fd rings + one-shot credential only) across disconnect / reconnect cycles on
// one worker: every connection gets a NEW sealed memfd, the previous surface is announced destroyed,
// readers of old rings stay valid, and neither the worker nor the receiving side accumulates descriptors.
TEST_F(RdpWorker, G_FdRingsReconnectLeavesNoDescriptorsBehind) {
    const auto ownFds = [] { return fdLinks(getpid()).size(); };
    const std::size_t ownBaseline = ownFds();
    {
        FakeCore core;
        core.extraArgs = {"--fd-rings", "--forbid-inline-credentials"};
        core.launch();
        ASSERT_TRUE(core.hello.publishes_fd_rings());
        const qint64 pid = core.proc.processId();
        const auto workerFds = [&] { return fdLinks(pid).size(); };
        EXPECT_EQ(ringMemfds(pid), 0);

        std::vector<frame::FrameRingReader> oldReaders;
        std::vector<std::size_t> connectedCounts, idleCounts;
        std::uint64_t lastGeneration = 0;
        ino_t lastInode = 0;
        const int kCycles = 4;
        for (int cycle = 0; cycle < kCycles; ++cycle) {
            SCOPED_TRACE(testing::Message() << "cycle " << cycle);
            core.events.clear();
            core.connect();
            ASSERT_TRUE(pump(
                [&] {
                    return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                           core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
                },
                20s));
            ASSERT_TRUE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED)) << core.dump();
            ASSERT_TRUE(pump([&] { return core.surface() != nullptr; })) << core.dump();
            pump([] { return false; }, 500ms);
            const pb::FrameSurfaceCreated sf = *core.surface();
            EXPECT_TRUE(sf.ring_fd_attached());
            EXPECT_GT(sf.generation(), lastGeneration);
            ASSERT_TRUE(core.ringInodes.contains(sf.generation()));
            EXPECT_NE(core.ringInodes.at(sf.generation()), lastInode) << "a reconnect must publish a new memfd";
            lastGeneration = sf.generation();
            lastInode = core.ringInodes.at(sf.generation());
            auto reader = core.openRing(sf);
            ASSERT_TRUE(reader.has_value()) << reader.error().message;
            ASSERT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x33, 0x66, 0xcc); }, 10s)) << core.dump();
            EXPECT_TRUE(pump([&] { return ringMemfds(pid) == 1; }, 3s)) << joined(fdLinks(pid));
            pump([] { return false; }, 300ms);
            connectedCounts.push_back(workerFds());

            pb::CoreToWorker d;
            d.mutable_disconnect()->set_reason(pb::DISCONNECT_REASON_USER);
            core.send(d);
            ASSERT_TRUE(pump([&] { return core.sawState(pb::WORKER_CONNECTION_STATE_DISCONNECTED); }, 10s))
                << core.dump();
            EXPECT_TRUE(core.destroyed(sf.generation())) << core.dump();
            EXPECT_TRUE(pump([&] { return ringMemfds(pid) == 0; }, 3s)) << joined(fdLinks(pid));
            // the reader opened before the teardown keeps its last frame (no SIGBUS, nothing truncated)
            EXPECT_TRUE(ringPixelIs(*reader, 800, 600, 0x33, 0x66, 0xcc));
            oldReaders.push_back(std::move(*reader));
            pump([] { return false; }, 300ms);
            idleCounts.push_back(workerFds());
        }
        for (int i = 1; i < kCycles; ++i) {
            EXPECT_EQ(connectedCounts[static_cast<std::size_t>(i)], connectedCounts[0])
                << "worker leaks descriptors per connection: " << joined(fdLinks(pid));
            EXPECT_EQ(idleCounts[static_cast<std::size_t>(i)], idleCounts[0])
                << "worker leaks descriptors per connection: " << joined(fdLinks(pid));
        }
        std::printf("[rdp-worker/fd] worker descriptors connected/idle per cycle:");
        for (int i = 0; i < kCycles; ++i)
            std::printf(" %zu/%zu", connectedCounts[static_cast<std::size_t>(i)],
                        idleCounts[static_cast<std::size_t>(i)]);
        std::printf("\n");
        EXPECT_EQ(core.credentialKinds.size(), static_cast<std::size_t>(kCycles));

        // Shutdown: the worker announces its exit and goes away; every old reader is still usable.
        pb::CoreToWorker m;
        m.mutable_shutdown();
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.proc.state() == QProcess::NotRunning; }, 8s));
        EXPECT_EQ(core.proc.exitCode(), 0);
        for (auto& r : oldReaders) {
            EXPECT_TRUE(r.acquireLatest(frame::AcquireMode::AllowRepeat).has_value());
            r.release();
        }
        EXPECT_FALSE(core.shmEntryExists());
        EXPECT_FALSE(core.workerLog.contains(core.password.c_str())) << "secret in the worker log";
    }
    // The receiving side (this process plays core): one-shot channels, ring descriptors and mappings are all released.
    QCoreApplication::processEvents();
    EXPECT_EQ(ownFds(), ownBaseline) << joined(fdLinks(getpid()));
}

// One-shot delivery is covered by every authenticated test above (FakeCore's default). Here: the inline
// variant under each policy, and a ProvideCredential that claims a descriptor it does not carry.
TEST_F(RdpWorker, H_InlineCredentialPolicy) {
    const auto failedWith = [](FakeCore& core) {
        const auto* f = core.state(pb::WORKER_CONNECTION_STATE_FAILED);
        return f ? f->error().code() : pb::ERROR_CODE_OK;
    };
    for (const char* flag : {"--forbid-inline-credentials", "--no-inline-credentials"}) {
        SCOPED_TRACE(flag);
        FakeCore core;  // inline refused: authentication fails promptly, the secret is never used
        core.extraArgs = {flag};
        core.delivery = FakeCore::Delivery::Inline;
        core.launch();
        const auto t0 = std::chrono::steady_clock::now();
        core.connect();
        ASSERT_TRUE(pump(
            [&] {
                return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                       core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
            },
            20s));
        EXPECT_LT(std::chrono::steady_clock::now() - t0, 10s)
            << "a refused credential must fail the attempt right away, not after the credential timeout";
        EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED));
        EXPECT_EQ(failedWith(core), pb::ERROR_CODE_CANCELLED) << core.dump();
        EXPECT_EQ(core.credentialKinds.size(), 1u);
        EXPECT_EQ(core.surface(), nullptr);
        EXPECT_TRUE(pump([&] { return core.workerLog.contains("worker.credential_rejected"); }, 3s));
        EXPECT_FALSE(core.workerLog.contains(core.password.c_str())) << "secret in the worker log";
        // the worker is still usable: the same session connects once the credential arrives the right way
        core.delivery = FakeCore::Delivery::OneShot;
        core.events.clear();
        core.connect();
        ASSERT_TRUE(pump(
            [&] {
                return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                       core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
            },
            20s));
        EXPECT_TRUE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED)) << core.dump();
    }
    {
        FakeCore core;  // inline allowed (transition / tests): works, with a deprecation line in the log
        core.extraArgs = {"--allow-inline-credentials"};
        core.delivery = FakeCore::Delivery::Inline;
        core.launch();
        core.connect();
        ASSERT_TRUE(pump(
            [&] {
                return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                       core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
            },
            20s));
        EXPECT_TRUE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED)) << core.dump();
        EXPECT_TRUE(pump([&] { return core.workerLog.contains("worker.credential_inline_deprecated"); }, 3s));
        EXPECT_FALSE(core.workerLog.contains(core.password.c_str())) << "secret in the worker log";
    }
    {
        FakeCore core;  // worker default (kInlineCredentialsByDefault): accepted-with-warning XOR refused, never silent
        core.delivery = FakeCore::Delivery::Inline;
        core.launch();
        core.connect();
        ASSERT_TRUE(pump(
            [&] {
                return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                       core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
            },
            20s));
        if (core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED)) {
            EXPECT_TRUE(pump([&] { return core.workerLog.contains("worker.credential_inline_deprecated"); }, 3s));
        } else {
            EXPECT_EQ(failedWith(core), pb::ERROR_CODE_CANCELLED) << core.dump();
            EXPECT_TRUE(pump([&] { return core.workerLog.contains("worker.credential_rejected"); }, 3s));
        }
    }
    {
        FakeCore core;  // credential_fd_passed without a descriptor: protocol error on the credential, attempt fails
        core.delivery = FakeCore::Delivery::FdFlagWithoutDescriptor;
        core.launch();
        core.connect();
        ASSERT_TRUE(pump(
            [&] {
                return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                       core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
            },
            20s));
        EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED));
        EXPECT_EQ(failedWith(core), pb::ERROR_CODE_CANCELLED) << core.dump();
        EXPECT_EQ(core.proc.state(), QProcess::Running);
    }
}

// The gateway credential (CREDENTIAL_KIND_GATEWAY_PASSWORD) takes the same delivery path as the session
// credential. No RDP Gateway is available, so the "gateway" is a bare TLS endpoint (openssl s_server):
// enough for FreeRDP to verify the gateway certificate and ask for the gateway credential before it
// speaks HTTP; the connection then fails at the gateway protocol, never falling back to a direct one.
TEST_F(RdpWorker, I_GatewayCredentialUsesTheSameDelivery) {
    if (sh("command -v openssl").empty())
        GTEST_SKIP() << "openssl not available";
    const fs::path dir = fs::temp_directory_path() / ("remotewm-rdp-gw-" + std::to_string(getpid()));
    fs::create_directories(dir);
    struct Cleanup {
        fs::path d;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(d, ec);
        }
    } cleanup{dir};
    ASSERT_EQ(
        std::system(("openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=remotewm-test-gateway -keyout " +
                     (dir / "key.pem").string() + " -out " + (dir / "cert.pem").string() + " >/dev/null 2>&1")
                        .c_str()),
        0);
    int serial = 0;
    const auto startGateway = [&](QProcess& gw) -> std::uint32_t {
        for (int attempt = 0; attempt < 5; ++attempt) {
            const std::uint32_t candidate = 41000 + static_cast<std::uint32_t>((getpid() * 7 + ++serial * 131) % 20000);
            gw.start("openssl",
                     {"s_server", "-accept", QString::fromStdString("127.0.0.1:" + std::to_string(candidate)), "-cert",
                      QString::fromStdString((dir / "cert.pem").string()), "-key",
                      QString::fromStdString((dir / "key.pem").string()), "-quiet"});
            if (!gw.waitForStarted(5000))
                return 0;
            if (pump(
                    [&] {
                        return gw.state() != QProcess::Running ||
                               !sh("ss -ltn 2>/dev/null | grep ':" + std::to_string(candidate) + " '").empty();
                    },
                    5s) &&
                gw.state() == QProcess::Running)
                return candidate;
            gw.kill();
            gw.waitForFinished(2000);
        }
        return 0;
    };
    struct GwStop {
        QProcess& p;
        ~GwStop() {
            if (p.state() != QProcess::NotRunning) {
                p.kill();
                p.waitForFinished(2000);
            }
        }
    };

    const auto run = [&](const QStringList& args, FakeCore::Delivery delivery, bool expectAccepted) {
        SCOPED_TRACE(testing::Message() << "args=" << args.join(' ').toStdString()
                                        << " delivery=" << static_cast<int>(delivery));
        QProcess gw;
        GwStop gwStop{gw};
        const std::uint32_t port = startGateway(gw);
        ASSERT_NE(port, 0u) << "could not start the TLS endpoint";
        FakeCore core;
        core.extraArgs = args;
        core.delivery = delivery;
        core.password = "gw-secret-5Yq2";
        core.gatewayPort = port;
        core.launch();
        const auto t0 = std::chrono::steady_clock::now();
        core.connect();
        ASSERT_TRUE(pump(
            [&] { return !core.credentialKinds.empty() || core.sawState(pb::WORKER_CONNECTION_STATE_FAILED); }, 20s))
            << core.dump();
        if (expectAccepted) {
            // The endpoint never answers the gateway handshake. Give the worker time to (wrongly) reject the
            // credential, then drop the endpoint so that the attempt ends with the gateway's failure.
            pump([&] { return core.sawState(pb::WORKER_CONNECTION_STATE_FAILED); }, 1500ms);
            EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_FAILED)) << core.dump();
            gw.kill();
            gw.waitForFinished(2000);
        }
        ASSERT_TRUE(pump(
            [&] {
                return core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) ||
                       core.sawState(pb::WORKER_CONNECTION_STATE_FAILED);
            },
            30s))
            << core.dump();
        EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED)) << "there is no gateway behind that port";
        // the gateway's certificate went through core, flagged as the gateway's
        const auto* id = core.find([](const auto& e) { return e.has_peer_identity_observed(); });
        ASSERT_NE(id, nullptr) << core.dump();
        EXPECT_TRUE(id->peer_identity_observed().gateway());
        EXPECT_EQ(core.find([](const auto& e) {
            return e.has_peer_identity_observed() && !e.peer_identity_observed().gateway();
        }),
                  nullptr)
            << "the target must not be contacted directly";
        // the gateway credential was asked for, with its own kind and account
        ASSERT_FALSE(core.credentialKinds.empty()) << core.dump();
        for (const auto k : core.credentialKinds)
            EXPECT_EQ(k, pb::CREDENTIAL_KIND_GATEWAY_PASSWORD);
        const auto* req = core.find([](const auto& e) { return e.has_authentication_requested(); });
        EXPECT_EQ(req->authentication_requested().username_hint(), "gwuser");
        const auto* failed = core.state(pb::WORKER_CONNECTION_STATE_FAILED);
        ASSERT_NE(failed, nullptr);
        if (expectAccepted) {  // taken from the descriptor and handed to FreeRDP: the failure is the gateway's, not
                               // ours
            EXPECT_NE(failed->error().code(), pb::ERROR_CODE_CANCELLED) << core.dump();
            EXPECT_FALSE(core.workerLog.contains("worker.credential_rejected"));
        } else {
            EXPECT_EQ(failed->error().code(), pb::ERROR_CODE_CANCELLED) << core.dump();
            EXPECT_TRUE(core.workerLog.contains("worker.credential_rejected"));
            EXPECT_LT(std::chrono::steady_clock::now() - t0, 10s);
        }
        EXPECT_EQ(core.surface(), nullptr);
        EXPECT_FALSE(core.workerLog.contains(core.password.c_str())) << "gateway secret in the worker log";
        EXPECT_EQ(core.proc.state(), QProcess::Running);
    };
    run({"--forbid-inline-credentials"}, FakeCore::Delivery::OneShot, true);
    run({"--forbid-inline-credentials"}, FakeCore::Delivery::Inline, false);
    run({"--allow-inline-credentials"}, FakeCore::Delivery::Inline, true);
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    log::setLevel(log::Level::Warn);
    return RUN_ALL_TESTS();
}
