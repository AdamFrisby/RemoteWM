// Rich-feature integration tests of remotewm-rdp-worker: this test plays remotewm-core and talks to the
// private xrdp stack started by run_xrdp_stack.sh (xrdp 0.10 + Xvnc + xrdp-chansrv, optionally a
// PipeWire pulse server with a null sink). Covers: rdpsnd audio (real PCM from chansrv to a real
// audio server), Display Control resize with the new-ring announcement / debounce / recovery,
// multi-monitor layouts, lazy text + image clipboard both ways with policy, drive redirection
// negotiation.
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"  // before Qt headers (`slots` member)
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/paths.h"
#include "remotewm/ipc/server.h"
#include "remotewm/rdp/logic.h"
#include "remotewm/vault/credential_delivery.h"
#include "worker_control.pb.h"

using namespace remotewm;
namespace pb = remotewm::v1;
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
void settle(std::chrono::milliseconds t) {
    pump([] { return false; }, t);
}
std::string hex(const std::string& s) {
    static const char* d = "0123456789abcdef";
    std::string o;
    for (unsigned char c : s) {
        o.push_back(d[c >> 4]);
        o.push_back(d[c & 15]);
    }
    return o;
}

int ringMemfds(qint64 pid) {  // sealed frame-ring memfds a process (same uid) holds
    int n = 0;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/proc/" + std::to_string(pid) + "/fd", ec)) {
        std::error_code lec;
        const auto target = std::filesystem::read_symlink(e.path(), lec);
        if (!lec && target.string().find("memfd:remotewm-frame-ring") != std::string::npos)
            ++n;
    }
    return n;
}

// Both frame transports are supported: the worker says in its hello which one it uses (its default, or
// REMOTEWM_FD_RINGS from the environment: ctest runs this suite once per transport). Credentials always go
// through the one-shot descriptor, as remotewm-core delivers them.
struct FakeCore {
    SessionId session = SessionId::generate();
    pb::WorkerHello hello;
    std::map<std::uint64_t, vault::UniqueFd> ringFds;  // generation -> sealed memfd received with the announcement
    std::map<std::uint64_t, ino_t> ringInodes;
    std::string token = *ipc::generateToken();
    ipc::Server server;
    ipc::Connection* conn = nullptr;
    QProcess proc;
    std::vector<pb::WorkerToCore> events;
    bool helloOk = false;
    std::uint64_t coreSeq = 0;
    std::vector<pb::CredentialKind> credentialKinds;
    // answers to the worker's ClipboardRequest (remote paste), keyed by format
    std::map<pb::ClipboardFormat, std::string> clipboardAnswers;
    QProcessEnvironment procEnv = QProcessEnvironment::systemEnvironment();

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
        proc.setProcessEnvironment(procEnv);
        proc.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        proc.start(QString::fromStdString(env("REMOTEWM_RDP_WORKER_BIN")),
                   {"--session-id", QString::fromStdString(session.toString()), "--ipc", path, "--token-stdin"});
        ASSERT_TRUE(proc.waitForStarted(5000));
        proc.write(QByteArray::fromStdString(token).toHex() + "\n");
        proc.closeWriteChannel();
        ASSERT_TRUE(pump([&] { return helloOk; }, 10s)) << "no valid hello";
    }
    void send(pb::CoreToWorker& m) {
        m.set_sequence(++coreSeq);
        ASSERT_NE(conn, nullptr);
        ASSERT_TRUE(conn->send(m).has_value());
    }
    bool fdRings() const { return hello.publishes_fd_rings(); }
    // Opens the announced ring the way the shell would: from the received descriptor (consumed) or by name.
    Result<frame::FrameRingReader> openRing(const pb::FrameSurfaceCreated& sf) {
        if (!sf.ring_fd_attached())
            return frame::FrameRingReader::open(sf.shm_name());
        const auto it = ringFds.find(sf.generation());
        if (it == ringFds.end() || !it->second.valid())
            return fail(ErrorCode::NotFound, "no descriptor received for this generation");
        return frame::FrameRingReader::openFd(it->second.release());
    }
    // Two announcements name different rings (different memfd objects / different shm names).
    bool distinctRings(const pb::FrameSurfaceCreated& a, const pb::FrameSurfaceCreated& b) const {
        if (a.ring_fd_attached() != b.ring_fd_attached())
            return true;
        if (!a.ring_fd_attached())
            return a.shm_name() != b.shm_name();
        const auto ia = ringInodes.find(a.generation()), ib = ringInodes.find(b.generation());
        return ia != ringInodes.end() && ib != ringInodes.end() && ia->second != ib->second;
    }
    // After the worker announced `old` destroyed: a named ring is unlinked; a memfd ring has no name, the
    // reader that was opened before stays valid, and the worker holds exactly the new ring's descriptor.
    void expectOldRingGone(const pb::FrameSurfaceCreated& old, frame::FrameRingReader& oldReader) {
        if (old.ring_fd_attached()) {
            EXPECT_TRUE(oldReader.acquireLatest(frame::AcquireMode::AllowRepeat).has_value())
                << "a reader of the old memfd ring must stay valid";
            oldReader.release();
            EXPECT_TRUE(pump([&] { return ringMemfds(proc.processId()) == 1; }, 3s))
                << "worker keeps " << ringMemfds(proc.processId()) << " ring descriptors after the resize";
        } else {
            EXPECT_FALSE(frame::FrameRingReader::open(old.shm_name()).has_value())
                << "old ring must be unlinked after the resize";
        }
    }
    void onPayload(const QByteArray& payload, ipc::ReceivedFds& fds) {
        auto parsed = ipc::parseMessage<pb::WorkerToCore>(payload);
        ASSERT_TRUE(parsed.has_value());
        const pb::WorkerToCore& m = *parsed;
        events.push_back(m);
        if (m.has_frame_surface_created() && m.frame_surface_created().ring_fd_attached()) {
            const auto& f = m.frame_surface_created();
            EXPECT_TRUE(f.shm_name().empty());
            ASSERT_EQ(fds.size(), 1u);
            const auto ok = frame::checkRingFd(fds.peek(0), f.shm_size_bytes());
            EXPECT_TRUE(ok.has_value()) << ok.error().message;
            struct stat st{};
            if (fstat(fds.peek(0), &st) == 0)
                ringInodes[f.generation()] = st.st_ino;
            ringFds[f.generation()] = vault::UniqueFd(fds.take(0));
        } else {
            EXPECT_TRUE(fds.empty()) << "descriptor on a message that must not carry one: " << m.event_case();
            if (m.has_frame_surface_created()) {
                EXPECT_FALSE(fdRings()) << "named ring announced by a worker that promised fd rings";
            }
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
            credentialKinds.push_back(m.authentication_requested().kind());
            pb::CoreToWorker r;
            auto* c = r.mutable_provide_credential();
            c->set_request_id(m.authentication_requested().request_id());
            c->set_kind(m.authentication_requested().kind());
            c->set_username(env("REMOTEWM_XRDP_USER"));
            auto secret = vault::SecureBuffer::copyFromText(env("REMOTEWM_XRDP_PASSWORD"));
            ASSERT_TRUE(secret.has_value());
            ASSERT_NE(conn, nullptr);
            r.set_sequence(++coreSeq);
            const auto sent = vault::sendCredentialOneShot(*conn, r, std::move(*secret));
            ASSERT_TRUE(sent.has_value()) << sent.error().message;
        } else if (m.has_peer_identity_observed() && m.peer_identity_observed().request_id() != 0) {
            pb::CoreToWorker r;
            auto* d = r.mutable_certificate_decision();
            d->set_request_id(m.peer_identity_observed().request_id());
            d->set_accept(true);
            d->set_fingerprint_sha256(m.peer_identity_observed().identity().fingerprint_sha256());
            send(r);
        } else if (m.has_clipboard_request()) {
            // The remote is pasting: only now does core hand out the bytes (lazy).
            pb::CoreToWorker r;
            auto* d = r.mutable_clipboard_data();
            d->set_offer_id(m.clipboard_request().offer_id());
            d->set_format(m.clipboard_request().format());
            auto it = clipboardAnswers.find(m.clipboard_request().format());
            if (it == clipboardAnswers.end())
                d->mutable_error()->set_code(pb::ERROR_CODE_NOT_FOUND);
            else
                d->set_data(it->second);
            send(r);
        }
    }
    // Connect to the xrdp stack: TLS only (xrdp has no NLA), trust-on-first-use.
    pb::CoreToWorker makeConnect(std::uint32_t w = 1024, std::uint32_t h = 768) {
        pb::CoreToWorker m;
        auto* c = m.mutable_connect();
        c->set_host(env("REMOTEWM_XRDP_HOST"));
        c->set_port(static_cast<std::uint32_t>(std::atoi(env("REMOTEWM_XRDP_PORT").c_str())));
        c->set_username(env("REMOTEWM_XRDP_USER"));
        c->mutable_security()->set_level(pb::SECURITY_LEVEL_TRUST_ON_FIRST_USE);
        c->mutable_security()->set_require_nla(false);
        (*c->mutable_protocol_options())["rdp.security"] = "tls";
        c->mutable_display()->set_width(w);
        c->mutable_display()->set_height(h);
        c->mutable_clipboard_policy()->set_direction(pb::CLIPBOARD_DIRECTION_BIDIRECTIONAL);
        c->mutable_clipboard_policy()->set_allow_text(true);
        c->mutable_clipboard_policy()->set_allow_html(true);
        c->mutable_clipboard_policy()->set_allow_images(true);
        c->set_initial_visibility(pb::VISIBILITY_TIER_FOCUSED);
        c->set_connect_timeout_ms(8000);
        return m;
    }
    void connectAndWait(pb::CoreToWorker m) {
        send(m);
        ASSERT_TRUE(pump(
            [&] {
                return sawState(pb::WORKER_CONNECTION_STATE_CONNECTED) || sawState(pb::WORKER_CONNECTION_STATE_FAILED);
            },
            25s));
        ASSERT_TRUE(sawState(pb::WORKER_CONNECTION_STATE_CONNECTED)) << dump();
    }
    template <typename P>
    const pb::WorkerToCore* findLast(P&& pred, std::size_t from = 0) const {
        const pb::WorkerToCore* last = nullptr;
        for (std::size_t i = from; i < events.size(); ++i)
            if (pred(events[i]))
                last = &events[i];
        return last;
    }
    template <typename P>
    int indexOf(P&& pred, std::size_t from = 0) const {
        for (std::size_t i = from; i < events.size(); ++i)
            if (pred(events[i]))
                return static_cast<int>(i);
        return -1;
    }
    bool sawState(pb::WorkerConnectionState s) const {
        return indexOf([s](const pb::WorkerToCore& e) {
                   return e.has_connection_state_changed() && e.connection_state_changed().state() == s;
               }) >= 0;
    }
    const pb::Capabilities* caps() const {
        const auto* e = findLast([](const auto& x) { return x.has_capabilities_changed(); });
        return e ? &e->capabilities_changed().capabilities() : nullptr;
    }
    const pb::FrameSurfaceCreated* surface() const {
        const auto* e = findLast([](const auto& x) { return x.has_frame_surface_created(); });
        return e ? &e->frame_surface_created() : nullptr;
    }
    const pb::RemoteMonitorLayoutChanged* layout() const {
        const auto* e = findLast([](const auto& x) { return x.has_remote_monitor_layout_changed(); });
        return e ? &e->remote_monitor_layout_changed() : nullptr;
    }
    const pb::AudioFormatChanged* audio(std::size_t from = 0) const {
        const auto* e = findLast([](const auto& x) { return x.has_audio_format_changed(); }, from);
        return e ? &e->audio_format_changed() : nullptr;
    }
    const pb::DisplayRequestResult* displayResult(std::size_t from) const {
        const auto* e = findLast([](const auto& x) { return x.has_display_request_result(); }, from);
        return e ? &e->display_request_result() : nullptr;
    }
    std::string dump() const {
        std::string out;
        for (const auto& e : events) {
            if (e.has_frame_ready()) {
                out += "F";
                continue;
            }
            if (e.has_metrics_updated() || e.has_cursor_changed())
                continue;
            if (e.has_clipboard_data()) {
                out += "\n[clipboard_data]";
                continue;
            }
            out += "\n" + e.ShortDebugString().substr(0, 300);
        }
        return out;
    }
    void requestResolution(std::uint32_t w, std::uint32_t h, bool automatic = false) {
        pb::CoreToWorker m;
        m.mutable_request_resolution()->mutable_display()->set_width(w);
        m.mutable_request_resolution()->mutable_display()->set_height(h);
        m.mutable_request_resolution()->set_automatic(automatic);
        send(m);
    }
    ~FakeCore() {
        if (proc.state() != QProcess::NotRunning) {
            if (conn)
                conn->close();
            if (!proc.waitForFinished(3000)) {
                proc.kill();
                proc.waitForFinished(3000);
            }
        }
    }
};

bool ringPixelIs(frame::FrameRingReader& reader, std::uint32_t x, std::uint32_t y, int r, int g, int b) {
    auto view = reader.acquireLatest(frame::AcquireMode::AllowRepeat);
    if (!view)
        return false;
    bool ok = false;
    if (x < view->width && y < view->height) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(view->pixels.data()) +
                        static_cast<std::size_t>(y) * view->stride + x * 4;
        ok = std::abs(p[2] - r) <= 12 && std::abs(p[1] - g) <= 12 && std::abs(p[0] - b) <= 12;
    }
    reader.release();
    return ok;
}

// Feeds PCM into xrdp-chansrv the way pulseaudio-module-xrdp-sink does: {u32 code, u32 size+8}
// + 44.1 kHz S16LE stereo. chansrv turns it into rdpsnd Wave PDUs for our client.
class AudioInjector {
public:
    explicit AudioInjector(std::string socketPath) : path_(std::move(socketPath)) {
        thread_ = std::thread([this] { run(); });
    }
    ~AudioInjector() {
        stop_ = true;
        thread_.join();
    }
    std::atomic<std::uint64_t> bytesSent{0};
    std::atomic<bool> connected{false};

private:
    void run() {
        int fd = -1;
        for (int i = 0; i < 100 && !stop_ && fd < 0; ++i) {
            fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            sockaddr_un a{};
            a.sun_family = AF_UNIX;
            std::strncpy(a.sun_path, path_.c_str(), sizeof(a.sun_path) - 1);
            if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
                ::close(fd);
                fd = -1;
                std::this_thread::sleep_for(100ms);
            }
        }
        if (fd < 0)
            return;
        connected = true;
        constexpr int kFrames = 2048;  // ~46 ms
        std::vector<std::uint8_t> msg(8 + kFrames * 4);
        std::uint64_t n = 0;
        auto next = std::chrono::steady_clock::now();
        while (!stop_) {
            const std::uint32_t code = 0, size = static_cast<std::uint32_t>(msg.size());
            std::memcpy(msg.data(), &code, 4);
            std::memcpy(msg.data() + 4, &size, 4);
            for (int i = 0; i < kFrames; ++i, ++n) {
                const auto v = static_cast<std::int16_t>(
                    12000.0 * std::sin(static_cast<double>(n) * 2.0 * M_PI * 440.0 / 44100.0));
                std::memcpy(msg.data() + 8 + i * 4, &v, 2);
                std::memcpy(msg.data() + 8 + i * 4 + 2, &v, 2);
            }
            if (::send(fd, msg.data(), msg.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(msg.size()))
                break;
            bytesSent += msg.size() - 8;
            next += std::chrono::microseconds(1000000LL * kFrames / 44100);
            std::this_thread::sleep_until(next);
        }
        const std::uint32_t closeMsg[2] = {1, 8};
        (void)::send(fd, closeMsg, sizeof closeMsg, MSG_NOSIGNAL);
        std::this_thread::sleep_for(100ms);
        ::close(fd);
    }
    std::string path_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// Records `seconds` from the null sink's monitor and returns the peak absolute sample.
int recordPeak(int seconds) {
    const std::string file = env("REMOTEWM_XRDP_TMP") + "/rec.raw";
    std::remove(file.c_str());
    sh("timeout " + std::to_string(seconds) +
       " pw-record --target remotewm-null-sink -P stream.capture.sink=true --format s16 --rate 44100 "
       "--channels 2 " +
       file + " >/dev/null 2>&1; true");
    std::ifstream f(file, std::ios::binary);
    std::string d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    int peak = 0;
    // skip the first 100 ms (stream start transients)
    for (std::size_t i = 17640; i + 1 < d.size(); i += 2) {
        std::int16_t v;
        std::memcpy(&v, d.data() + i, 2);
        peak = std::max(peak, std::abs(static_cast<int>(v)));
    }
    return peak;
}

// X11 clipboard of the remote desktop (through the Qt helper).
struct RemoteClipboard {
    QProcess owner;
    void stopOwner() {
        if (owner.state() != QProcess::NotRunning) {
            owner.kill();
            owner.waitForFinished(3000);
        }
    }
    void own(const QStringList& args) {
        stopOwner();
        QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
        e.insert("QT_QPA_PLATFORM", "xcb");
        e.insert("DISPLAY", QString::fromStdString(env("REMOTEWM_XRDP_DISPLAY")));
        owner.setProcessEnvironment(e);
        owner.setProcessChannelMode(QProcess::MergedChannels);
        owner.start(QString::fromStdString(env("REMOTEWM_X11_CLIP")), args);
        ASSERT_TRUE(owner.waitForStarted(5000));
        QByteArray out;
        ASSERT_TRUE(pump(
            [&] {
                out += owner.readAll();
                return out.contains("READY") || owner.state() == QProcess::NotRunning;
            },
            10s));
        ASSERT_TRUE(out.contains("READY")) << out.toStdString();
    }
    // Asynchronous `get`: the test must keep pumping its event loop (it plays core) meanwhile.
    std::string paste(int timeoutMs = 6000) {
        QProcess p;
        QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
        e.insert("QT_QPA_PLATFORM", "xcb");
        e.insert("DISPLAY", QString::fromStdString(env("REMOTEWM_XRDP_DISPLAY")));
        p.setProcessEnvironment(e);
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start(QString::fromStdString(env("REMOTEWM_X11_CLIP")), {"get", QString::number(timeoutMs)});
        pump([&] { return p.state() == QProcess::NotRunning; }, std::chrono::milliseconds(timeoutMs + 12000));
        if (p.state() != QProcess::NotRunning) {
            p.kill();
            p.waitForFinished(2000);
        }
        return p.readAll().toStdString();
    }
    ~RemoteClipboard() { stopOwner(); }
};

class RdpRich : public ::testing::Test {
protected:
    void SetUp() override {
        if (env("REMOTEWM_XRDP_PORT").empty() || env("REMOTEWM_RDP_WORKER_BIN").empty())
            GTEST_SKIP() << "run via run_xrdp_stack.sh";
        const bool endpointTest =
            std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()).starts_with("Z_");
        if (endpointTest != (env("REMOTEWM_RDP_SHARED_ENDPOINT") == "1"))
            GTEST_SKIP() << "not for this server";
        if (!endpointTest)
            sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
    }
    void TearDown() override {
        settle(300ms);  // let xrdp finish tearing the previous connection down (chansrv serves one client)
    }
    static void start(FakeCore& core) {
        core.launch();
        ASSERT_TRUE(pump([&] { return core.indexOf([](const auto& e) { return e.has_worker_ready(); }) >= 0; }));
    }
};
}  // namespace

// ------------------------------------------------------------------------------------------
// Dynamic resolution (§25.4): Display Control resize end to end.
TEST_F(RdpRich, A_DynamicResolutionNewRingDebounceAndGuards) {
    FakeCore core;
    start(core);
    core.connectAndWait(core.makeConnect());
    ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->video().dynamic_resolution(); }, 10s)) << core.dump();
    ASSERT_TRUE(pump([&] { return core.surface() != nullptr; }));
    const pb::FrameSurfaceCreated first = *core.surface();
    EXPECT_EQ(first.width(), 1024u);
    EXPECT_EQ(first.height(), 768u);
    auto reader1 = core.openRing(first);
    ASSERT_TRUE(reader1.has_value()) << reader1.error().message;
    ASSERT_TRUE(pump([&] { return ringPixelIs(*reader1, 800, 600, 0x33, 0x66, 0xcc); }, 10s)) << core.dump();
    // initial layout: one monitor of the desktop size, server allows several
    ASSERT_TRUE(pump([&] { return core.layout() && core.layout()->max_monitors() > 0; }, 5s));
    EXPECT_EQ(core.layout()->monitors_size(), 1);
    EXPECT_EQ(core.layout()->desktop_width(), 1024u);

    // 1) invalid and no-op requests are answered immediately and never reach the server
    std::size_t mark = core.events.size();
    core.requestResolution(100, 100);
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 5s));
    EXPECT_FALSE(core.displayResult(mark)->applied());
    EXPECT_EQ(core.displayResult(mark)->error().code(), pb::ERROR_CODE_INVALID_ARGUMENT);
    mark = core.events.size();
    core.requestResolution(1024, 768);
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 5s));
    EXPECT_EQ(core.displayResult(mark)->error().code(), pb::ERROR_CODE_ALREADY_EXISTS);
    // automatic request below the 15 % area threshold: refused by the guard
    mark = core.events.size();
    core.requestResolution(1040, 768, true);
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 5s));
    EXPECT_FALSE(core.displayResult(mark)->applied());
    EXPECT_EQ(core.displayResult(mark)->error().code(), pb::ERROR_CODE_ALREADY_EXISTS);
    EXPECT_EQ(core.surface()->generation(), first.generation()) << "no surface change without a server resize";

    // 2) a real resize: new ring is announced BEFORE the old one is destroyed, then frames flow
    mark = core.events.size();
    core.requestResolution(1280, 800);
    // 2a) a second request while the first is outstanding is refused (one outstanding change)
    core.requestResolution(1400, 900);
    ASSERT_TRUE(pump([&] { return core.surface()->generation() != first.generation(); }, 15s)) << core.dump();
    const pb::FrameSurfaceCreated second = *core.surface();
    EXPECT_EQ(second.width(), 1280u);
    EXPECT_EQ(second.height(), 800u);
    EXPECT_GT(second.generation(), first.generation());
    EXPECT_TRUE(core.distinctRings(first, second));
    EXPECT_EQ(second.ring_fd_attached(), core.fdRings());
    if (!core.fdRings()) {
        EXPECT_EQ(second.shm_name(), frame::makeRingName(core.session, second.generation()));
    }
    ASSERT_TRUE(pump(
        [&] {
            return core.indexOf(
                       [&](const auto& e) {
                           return e.has_frame_surface_destroyed() &&
                                  e.frame_surface_destroyed().generation() == first.generation();
                       },
                       mark) >= 0;
        },
        5s));
    const int created = core.indexOf(
        [&](const auto& e) {
            return e.has_frame_surface_created() && e.frame_surface_created().generation() == second.generation();
        },
        mark);
    const int destroyed = core.indexOf(
        [&](const auto& e) {
            return e.has_frame_surface_destroyed() && e.frame_surface_destroyed().generation() == first.generation();
        },
        mark);
    EXPECT_LT(created, destroyed) << "new surface must be announced before the old one is destroyed";
    // both results arrived: one "outstanding" refusal, one applied
    ASSERT_TRUE(pump(
        [&] {
            int n = 0;
            for (std::size_t i = mark; i < core.events.size(); ++i)
                n += core.events[i].has_display_request_result();
            return n >= 2;
        },
        10s))
        << core.dump();
    int applied = 0, refused = 0;
    for (std::size_t i = mark; i < core.events.size(); ++i) {
        if (!core.events[i].has_display_request_result())
            continue;
        const auto& r = core.events[i].display_request_result();
        if (r.applied()) {
            ++applied;
            EXPECT_EQ(r.width(), 1280u);
            EXPECT_EQ(r.height(), 800u);
        } else {
            ++refused;
            EXPECT_EQ(r.error().code(), pb::ERROR_CODE_UNAVAILABLE) << r.error().message();
        }
    }
    EXPECT_EQ(applied, 1);
    EXPECT_EQ(refused, 1);
    const auto* resized = core.findLast([](const auto& e) { return e.has_remote_desktop_resized(); }, mark);
    ASSERT_NE(resized, nullptr);
    EXPECT_EQ(resized->remote_desktop_resized().width(), 1280u);
    EXPECT_EQ(resized->remote_desktop_resized().height(), 800u);
    ASSERT_TRUE(pump([&] { return core.layout()->desktop_width() == 1280u; }, 5s));
    EXPECT_TRUE(core.layout()->matches_request());
    ASSERT_EQ(core.layout()->monitors_size(), 1);
    EXPECT_EQ(core.layout()->monitors(0).rect().width(), 1280u);
    // the X server really has the new size
    EXPECT_NE(sh("xdpyinfo -display " + env("REMOTEWM_XRDP_DISPLAY") + " 2>&1 | grep dimensions").find("1280x800"),
              std::string::npos)
        << sh("xdpyinfo -display " + env("REMOTEWM_XRDP_DISPLAY") + " 2>&1 | grep dimensions");
    // pixels arrive on the NEW ring, in the area that did not exist before; first frame is full
    auto reader2 = core.openRing(second);
    ASSERT_TRUE(reader2.has_value()) << reader2.error().message;
    ASSERT_TRUE(pump([&] { return ringPixelIs(*reader2, 1200, 780, 0x33, 0x66, 0xcc); }, 10s)) << core.dump();
    const int frIdx = core.indexOf(
        [&](const auto& e) { return e.has_frame_ready() && e.frame_ready().generation() == second.generation(); },
        mark);
    ASSERT_GE(frIdx, 0);
    EXPECT_TRUE(core.events[static_cast<std::size_t>(frIdx)].frame_ready().full())
        << "first FrameReady of a new surface must be full";
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " cc3300");
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader2, 1200, 780, 0xcc, 0x33, 0x00); }, 10s));
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
    core.expectOldRingGone(first, *reader1);

    // 3) debounce (§25.4): an automatic request right after a resize is rate limited (>= 5 s)
    mark = core.events.size();
    core.requestResolution(1024, 768, true);
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 5s));
    EXPECT_FALSE(core.displayResult(mark)->applied());
    EXPECT_EQ(core.displayResult(mark)->error().code(), pb::ERROR_CODE_UNAVAILABLE);
    EXPECT_NE(core.displayResult(mark)->error().message().find("rate"), std::string::npos)
        << core.displayResult(mark)->error().message();
    EXPECT_EQ(core.surface()->generation(), second.generation());
    // ... and is admitted once the interval has passed
    settle(5200ms);
    mark = core.events.size();
    core.requestResolution(1024, 768, true);
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 15s)) << core.dump();
    EXPECT_TRUE(core.displayResult(mark)->applied()) << core.displayResult(mark)->error().message();
    ASSERT_TRUE(pump([&] { return core.surface()->width() == 1024u; }, 5s));
    EXPECT_GT(core.surface()->generation(), second.generation());
    auto reader3 = core.openRing(*core.surface());
    ASSERT_TRUE(reader3.has_value());
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader3, 1000, 700, 0x33, 0x66, 0xcc); }, 10s));
    EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_FAILED));
}

// ------------------------------------------------------------------------------------------
// Multi-monitor (§25.5): layout at connect and at runtime, reported back as rect metadata.
TEST_F(RdpRich, B_MultiMonitorAtConnectAndRuntime) {
    FakeCore core;
    start(core);
    auto m = core.makeConnect();
    auto* d = m.mutable_connect()->mutable_display();
    auto add = [](pb::DisplayRequest* dr, int x, int y, unsigned w, unsigned h) {
        auto* r = dr->add_monitors();
        r->set_x(x);
        r->set_y(y);
        r->set_width(w);
        r->set_height(h);
    };
    // secondary LEFT of the primary (negative RDP coordinates), given in an arbitrary origin
    add(d, 500, 100, 800, 600);
    add(d, 1300, 100, 1024, 768);
    d->set_primary_monitor_index(1);
    core.connectAndWait(m);
    ASSERT_TRUE(pump([&] { return core.surface() != nullptr; }));
    EXPECT_EQ(core.surface()->width(), 1824u) << core.dump();
    EXPECT_EQ(core.surface()->height(), 768u);
    ASSERT_TRUE(pump(
        [&] { return core.layout() && core.layout()->monitors_size() == 2 && core.layout()->max_monitors() > 0; }, 10s))
        << core.dump();
    {
        const auto& l = *core.layout();
        EXPECT_TRUE(l.matches_request());
        EXPECT_EQ(l.desktop_width(), 1824u);
        EXPECT_EQ(l.desktop_height(), 768u);
        EXPECT_GE(l.max_monitors(), 2u);
        // surface coordinates: bounding box at 0,0
        EXPECT_EQ(l.monitors(0).rect().x(), 0);
        EXPECT_EQ(l.monitors(0).rect().width(), 800u);
        EXPECT_EQ(l.monitors(0).rect().height(), 600u);
        EXPECT_FALSE(l.monitors(0).primary());
        EXPECT_EQ(l.monitors(1).rect().x(), 800);
        EXPECT_EQ(l.monitors(1).rect().width(), 1024u);
        EXPECT_TRUE(l.monitors(1).primary());
    }
    ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->video().multi_monitor(); }, 5s));
    // the server side really got two screens
    EXPECT_TRUE(pump(
        [&] {
            return sh("grep 'Layout from ClientLayout' " + env("REMOTEWM_XRDP_TMP") + "/xrdp.log | tail -1")
                       .find("#screens=2") != std::string::npos;
        },
        5s))
        << sh("grep 'Layout from' " + env("REMOTEWM_XRDP_TMP") + "/xrdp.log | tail -3");
    EXPECT_TRUE(pump(
        [&] {
            return sh("xdpyinfo -display " + env("REMOTEWM_XRDP_DISPLAY") + " 2>&1 | grep dimensions")
                       .find("1824x768") != std::string::npos;
        },
        5s))
        << sh("xdpyinfo -display " + env("REMOTEWM_XRDP_DISPLAY") + " 2>&1 | grep dimensions");
    auto reader = core.openRing(*core.surface());
    ASSERT_TRUE(reader.has_value());
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 1700, 700, 0x33, 0x66, 0xcc); }, 10s)) << core.dump();

    // runtime: a different two-monitor layout through Display Control
    std::size_t mark = core.events.size();
    {
        pb::CoreToWorker rq;
        auto* rd = rq.mutable_request_resolution()->mutable_display();
        add(rd, 0, 0, 1280, 720);
        add(rd, 1280, 0, 640, 720);
        rd->set_primary_monitor_index(0);
        core.send(rq);
    }
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 15s)) << core.dump();
    EXPECT_TRUE(core.displayResult(mark)->applied()) << core.displayResult(mark)->error().message();
    ASSERT_TRUE(pump([&] { return core.layout()->desktop_width() == 1920u; }, 5s));
    ASSERT_EQ(core.layout()->monitors_size(), 2);
    EXPECT_TRUE(core.layout()->matches_request());
    EXPECT_EQ(core.layout()->monitors(1).rect().x(), 1280);
    EXPECT_EQ(core.layout()->monitors(1).rect().width(), 640u);
    EXPECT_TRUE(core.layout()->monitors(0).primary());
    EXPECT_EQ(core.surface()->width(), 1920u);
    EXPECT_EQ(core.surface()->height(), 720u);
    const auto* resized = core.findLast([](const auto& e) { return e.has_remote_desktop_resized(); }, mark);
    ASSERT_NE(resized, nullptr);
    EXPECT_EQ(resized->remote_desktop_resized().width(), 1920u);

    // invalid layouts are refused locally
    mark = core.events.size();
    {
        pb::CoreToWorker rq;
        auto* rd = rq.mutable_request_resolution()->mutable_display();
        add(rd, 0, 0, 1280, 720);
        add(rd, 1000, 0, 640, 720);  // overlap
        core.send(rq);
    }
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 5s));
    EXPECT_EQ(core.displayResult(mark)->error().code(), pb::ERROR_CODE_INVALID_ARGUMENT);

    // one-command fallback to a single stable canvas
    mark = core.events.size();
    core.requestResolution(1024, 768);
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 15s)) << core.dump();
    EXPECT_TRUE(core.displayResult(mark)->applied()) << core.displayResult(mark)->ShortDebugString();
    ASSERT_TRUE(
        pump([&] { return core.layout()->monitors_size() == 1 && core.layout()->desktop_width() == 1024u; }, 5s))
        << core.dump();
    EXPECT_EQ(core.surface()->width(), 1024u);
}

// ------------------------------------------------------------------------------------------
// Audio (§17, §25.8): real rdpsnd PCM from chansrv, played into a real pulse-protocol server.
TEST_F(RdpRich, C_AudioPlaybackPolicyAndShield) {
    FakeCore core;
    start(core);
    core.connectAndWait(core.makeConnect());  // no audio policy in Connect: negotiated but muted
    ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->audio().playback(); }, 10s)) << "rdpsnd not negotiated\n"
                                                                                           << core.dump();
    EXPECT_FALSE(core.caps()->audio().capture());

    AudioInjector tone(env("REMOTEWM_XRDP_AUDIO_SOCKET"));
    ASSERT_TRUE(pump([&] { return tone.connected.load(); }, 10s))
        << "could not connect to " << env("REMOTEWM_XRDP_AUDIO_SOCKET");
    // remote plays while policy says muted: format is reported, nothing is played
    ASSERT_TRUE(pump([&] { return core.audio() && core.audio()->output_state() == pb::AUDIO_OUTPUT_STATE_MUTED; }, 10s))
        << core.dump();
    EXPECT_EQ(core.audio()->sample_rate(), 44100u);
    EXPECT_EQ(core.audio()->channels(), 2u);
    EXPECT_EQ(core.audio()->bits_per_sample(), 16u);
    EXPECT_EQ(core.audio()->codec(), "pcm_s16le");
    EXPECT_TRUE(core.audio()->muted());
    EXPECT_FALSE(core.audio()->playback_active());
    const bool pulse = env("REMOTEWM_XRDP_PULSE") == "1";
    std::printf("[audio] local audio server available: %s\n", pulse ? "yes (PipeWire pulse, null sink)" : "no");
    if (pulse) {
        EXPECT_LT(recordPeak(1), 50) << "muted session must be silent on the audio server";
    }

    auto policy = [&](pb::AudioMode mode, bool play, float volume) {
        pb::CoreToWorker m;
        auto* p = m.mutable_set_audio_policy()->mutable_policy();
        p->set_mode(mode);
        p->set_playback_enabled(play);
        p->set_volume(volume);
        core.send(m);
    };
    auto visibility = [&](pb::VisibilityTier t) {
        pb::CoreToWorker m;
        m.mutable_set_visibility()->set_tier(t);
        core.send(m);
    };
    // focus arrives: core's follow-focus policy un-mutes this session
    std::size_t mark = core.events.size();
    policy(pb::AUDIO_MODE_FOLLOW_FOCUS, true, 1.0f);
    if (pulse) {
        ASSERT_TRUE(
            pump([&] { return core.audio(mark) && core.audio(mark)->output_state() == pb::AUDIO_OUTPUT_STATE_PLAYING; },
                 10s))
            << core.dump();
        EXPECT_TRUE(core.audio(mark)->playback_active());
        EXPECT_FALSE(core.audio(mark)->muted());
        const int loud = recordPeak(2);
        EXPECT_GT(loud, 6000) << "the 440 Hz tone injected at the server must arrive at the audio server";
        EXPECT_LT(loud, 16000);
        // per-session gain
        policy(pb::AUDIO_MODE_FOLLOW_FOCUS, true, 0.25f);
        settle(700ms);
        const int quiet = recordPeak(2);
        EXPECT_GT(quiet, 1500);
        EXPECT_LT(quiet, loud / 2) << "volume 0.25 must attenuate (loud=" << loud << ")";
        std::printf(
            "[audio] peak recorded from the audio server: volume 1.0 -> %d, volume 0.25 -> %d (source tone 12000); "
            "frames played so far: %llu\n",
            loud, quiet, static_cast<unsigned long long>(core.audio() ? core.audio()->frames_played() : 0));
        policy(pb::AUDIO_MODE_FOLLOW_FOCUS, true, 1.0f);
    } else {
        // no audio server in this environment: a distinct, non-fatal state
        ASSERT_TRUE(pump(
            [&] {
                return core.audio(mark) && core.audio(mark)->output_state() == pb::AUDIO_OUTPUT_STATE_NO_AUDIO_SERVER;
            },
            10s))
            << core.dump();
        EXPECT_FALSE(core.audio(mark)->playback_active());
        EXPECT_FALSE(core.audio(mark)->detail().empty());
    }
    // Shielded visibility mutes regardless of the audio policy
    mark = core.events.size();
    visibility(pb::VISIBILITY_TIER_SHIELDED);
    ASSERT_TRUE(
        pump([&] { return core.audio(mark) && core.audio(mark)->output_state() == pb::AUDIO_OUTPUT_STATE_MUTED; }, 10s))
        << core.dump();
    if (pulse) {
        settle(600ms);
        EXPECT_LT(recordPeak(1), 50) << "shielded session must be silent";
    }
    mark = core.events.size();
    visibility(pb::VISIBILITY_TIER_FOCUSED);
    if (pulse) {
        ASSERT_TRUE(
            pump([&] { return core.audio(mark) && core.audio(mark)->output_state() == pb::AUDIO_OUTPUT_STATE_PLAYING; },
                 10s))
            << core.dump();
        EXPECT_GT(core.audio(mark)->frames_played(), 0u);
    }
    // focus leaves: core mutes the session
    mark = core.events.size();
    policy(pb::AUDIO_MODE_MUTED, false, 0.0f);
    ASSERT_TRUE(
        pump([&] { return core.audio(mark) && core.audio(mark)->output_state() == pb::AUDIO_OUTPUT_STATE_MUTED; }, 10s))
        << core.dump();
    EXPECT_GT(core.audio(mark)->frames_dropped(), 0u);
    EXPECT_GT(tone.bytesSent.load(), 100000u);
    EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_FAILED));
}

// No reachable audio server: reported as its own state, the session is unaffected; and audio can
// be switched off per profile so that the capability stays false.
TEST_F(RdpRich, D_AudioWithoutServerAndOptOut) {
    {
        FakeCore core;
        core.procEnv.insert("PULSE_SERVER", "unix:/nonexistent/remotewm-no-pulse");
        core.procEnv.insert("PULSE_RUNTIME_PATH", "/nonexistent/remotewm-no-pulse-dir");
        start(core);
        auto m = core.makeConnect();
        m.mutable_connect()->mutable_audio_policy()->set_mode(pb::AUDIO_MODE_FOLLOW_FOCUS);
        m.mutable_connect()->mutable_audio_policy()->set_playback_enabled(true);
        m.mutable_connect()->mutable_audio_policy()->set_volume(1.0f);
        core.connectAndWait(m);
        ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->audio().playback(); }, 10s)) << core.dump();
        AudioInjector tone(env("REMOTEWM_XRDP_AUDIO_SOCKET"));
        ASSERT_TRUE(
            pump([&] { return core.audio() && core.audio()->output_state() == pb::AUDIO_OUTPUT_STATE_NO_AUDIO_SERVER; },
                 15s))
            << core.dump();
        EXPECT_FALSE(core.audio()->playback_active());
        EXPECT_FALSE(core.audio()->muted());
        EXPECT_NE(core.audio()->detail().find("audio server"), std::string::npos) << core.audio()->detail();
        settle(500ms);
        EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_FAILED))
            << "a missing audio server must not fail the session";
        // frames still flow
        ASSERT_NE(core.surface(), nullptr);
        auto reader = core.openRing(*core.surface());
        ASSERT_TRUE(reader.has_value());
        sh(env("REMOTEWM_X11_SOLID_ROOT") + " 884400");
        EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x88, 0x44, 0x00); }, 10s));
        sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
    }
    settle(500ms);
    {
        FakeCore core;
        start(core);
        auto m = core.makeConnect();
        (*m.mutable_connect()->mutable_protocol_options())["rdp.audio"] = "off";
        core.connectAndWait(m);
        ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->clipboard().text(); }, 10s));
        settle(1000ms);
        EXPECT_FALSE(core.caps()->audio().playback()) << "audio opted out: capability must stay false";
        EXPECT_EQ(core.audio(), nullptr);
    }
}

// ------------------------------------------------------------------------------------------
// Clipboard (§16.5): text and images both ways, lazily, with the policy allow-list.
TEST_F(RdpRich, E_ClipboardTextAndImagesLazyBothWays) {
    if (env("REMOTEWM_X11_CLIP").empty())
        GTEST_SKIP() << "Qt6Gui clipboard helper not built";
    FakeCore core;
    start(core);
    core.connectAndWait(core.makeConnect());
    ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->clipboard().text(); }, 10s)) << core.dump();
    EXPECT_TRUE(core.caps()->clipboard().html());
    EXPECT_EQ(core.caps()->clipboard().images(), rdp::pngCodecBuilt());
    // xrdp streams clipboard files (CB_STREAM_FILECLIP_ENABLED): the worker offers drop by paste (ADR 0012).
    EXPECT_TRUE(core.caps()->clipboard().files());
    RemoteClipboard remote;
    auto isOffer = [](const pb::WorkerToCore& e) { return e.has_clipboard_offer(); };
    auto isData = [](const pb::WorkerToCore& e) { return e.has_clipboard_data(); };
    auto hasFormat = [](const pb::ClipboardOffer& o, pb::ClipboardFormat f) {
        for (const auto& x : o.formats())
            if (x.format() == f)
                return true;
        return false;
    };
    auto request = [&](const std::string& offerId, pb::ClipboardFormat f, std::uint64_t maxBytes = 0) {
        pb::CoreToWorker m;
        auto* r = m.mutable_clipboard_request();
        r->set_offer_id(offerId);
        r->set_format(f);
        r->set_max_bytes(maxBytes);
        core.send(m);
    };

    // ---- remote -> controller: text ----
    const std::string remoteText = "remotewm remote \xE2\x82\xAC text\nline two";
    std::size_t mark = core.events.size();
    remote.own({"set-text", QString::fromUtf8(remoteText.c_str())});
    ASSERT_TRUE(pump([&] { return core.indexOf(isOffer, mark) >= 0; }, 10s))
        << "no ClipboardOffer after a remote copy\n"
        << core.dump();
    pb::ClipboardOffer offer = core.findLast(isOffer, mark)->clipboard_offer();
    EXPECT_TRUE(hasFormat(offer, pb::CLIPBOARD_FORMAT_TEXT_UTF8));
    EXPECT_EQ(offer.offer_id().size(), 16u);
    EXPECT_EQ(offer.origin_session_id(), core.session.value.toBytes());
    settle(300ms);
    EXPECT_LT(core.indexOf(isData, mark), 0) << "data must not be sent before core asks for it";
    // size cap requested by core
    mark = core.events.size();
    request(offer.offer_id(), pb::CLIPBOARD_FORMAT_TEXT_UTF8, 3);
    ASSERT_TRUE(pump([&] { return core.indexOf(isData, mark) >= 0; }, 10s));
    EXPECT_EQ(core.findLast(isData, mark)->clipboard_data().error().code(), pb::ERROR_CODE_RESOURCE_EXHAUSTED);
    EXPECT_TRUE(core.findLast(isData, mark)->clipboard_data().data().empty());
    // the real fetch
    mark = core.events.size();
    request(offer.offer_id(), pb::CLIPBOARD_FORMAT_TEXT_UTF8);
    ASSERT_TRUE(pump([&] { return core.indexOf(isData, mark) >= 0; }, 10s));
    {
        const auto& d = core.findLast(isData, mark)->clipboard_data();
        EXPECT_FALSE(d.has_error()) << d.error().message();
        EXPECT_EQ(d.format(), pb::CLIPBOARD_FORMAT_TEXT_UTF8);
        EXPECT_EQ(d.data(), remoteText);
        EXPECT_EQ(d.offer_id(), offer.offer_id());
    }
    // unknown offer id / format not on offer
    mark = core.events.size();
    request("0123456789abcdef", pb::CLIPBOARD_FORMAT_TEXT_UTF8);
    ASSERT_TRUE(pump([&] { return core.indexOf(isData, mark) >= 0; }, 5s));
    EXPECT_EQ(core.findLast(isData, mark)->clipboard_data().error().code(), pb::ERROR_CODE_NOT_FOUND);

    // ---- remote -> controller: image ----
    if (rdp::pngCodecBuilt()) {
        mark = core.events.size();
        remote.own({"set-image", "48", "20", "1f7a3c"});
        ASSERT_TRUE(pump(
            [&] {
                const auto* e = core.findLast(isOffer, mark);
                return e && hasFormat(e->clipboard_offer(), pb::CLIPBOARD_FORMAT_IMAGE_PNG);
            },
            10s))
            << "no image offer after a remote image copy\n"
            << core.dump();
        offer = core.findLast(isOffer, mark)->clipboard_offer();
        mark = core.events.size();
        request(offer.offer_id(), pb::CLIPBOARD_FORMAT_IMAGE_PNG);
        ASSERT_TRUE(pump([&] { return core.indexOf(isData, mark) >= 0; }, 10s));
        const auto& d = core.findLast(isData, mark)->clipboard_data();
        ASSERT_FALSE(d.has_error()) << d.error().message();
        EXPECT_EQ(d.format(), pb::CLIPBOARD_FORMAT_IMAGE_PNG);
        auto img = rdp::pngToBgra({reinterpret_cast<const std::uint8_t*>(d.data().data()), d.data().size()});
        ASSERT_TRUE(img.has_value()) << img.error().message;
        EXPECT_EQ(img->width, 48u);
        EXPECT_EQ(img->height, 20u);
        const std::uint8_t* px = img->bgra.data() + (1 * 48 + 1) * 4;  // pixel (1,1)
        EXPECT_EQ(px[2], 0x1f);
        EXPECT_EQ(px[1], 0x7a);
        EXPECT_EQ(px[0], 0x3c);
        EXPECT_EQ(px[3], 255);
        const std::uint8_t* p0 = img->bgra.data();  // pixel (0,0) is the inverse colour: orientation is right
        EXPECT_EQ(p0[2], 255 - 0x1f);
        EXPECT_EQ(p0[1], 255 - 0x7a);
        EXPECT_EQ(p0[0], 255 - 0x3c);
    }
    remote.stopOwner();
    settle(300ms);

    // ---- controller -> remote: text, fetched from core only when the remote pastes ----
    const std::string localText = "remotewm controller \xC3\xA9\xE2\x9C\x93 text";
    core.clipboardAnswers[pb::CLIPBOARD_FORMAT_TEXT_UTF8] = localText;
    core.clipboardAnswers[pb::CLIPBOARD_FORMAT_HTML] = "<b>remotewm</b>";
    auto isRequest = [](const pb::WorkerToCore& e) { return e.has_clipboard_request(); };
    auto offerToRemote = [&](const std::string& id, std::initializer_list<pb::ClipboardFormat> formats) {
        pb::CoreToWorker m;
        auto* o = m.mutable_offer_clipboard();
        o->set_offer_id(id);
        for (auto f : formats)
            o->add_formats()->set_format(f);
        core.send(m);
    };
    mark = core.events.size();
    offerToRemote("offer-text-000001", {pb::CLIPBOARD_FORMAT_TEXT_UTF8, pb::CLIPBOARD_FORMAT_HTML});
    settle(800ms);
    EXPECT_LT(core.indexOf(isRequest, mark), 0) << "worker must not fetch clipboard data before the remote pastes";
    std::string pasted = remote.paste();
    EXPECT_NE(pasted.find("text:" + hex(localText)), std::string::npos) << pasted << core.dump();
    {
        const auto* rq = core.findLast(
            [](const auto& e) {
                return e.has_clipboard_request() && e.clipboard_request().format() == pb::CLIPBOARD_FORMAT_TEXT_UTF8;
            },
            mark);
        ASSERT_NE(rq, nullptr) << "paste must be served through a ClipboardRequest to core";
        EXPECT_EQ(rq->clipboard_request().offer_id(), "offer-text-000001");
        EXPECT_GT(rq->clipboard_request().max_bytes(), 0u);
    }

    // ---- controller -> remote: image ----
    if (rdp::pngCodecBuilt()) {
        rdp::BgraImage img;
        img.width = 40;
        img.height = 24;
        img.bgra.resize(40 * 24 * 4);
        for (std::size_t i = 0; i < img.bgra.size(); i += 4) {
            img.bgra[i] = 0x10;
            img.bgra[i + 1] = 0x90;
            img.bgra[i + 2] = 0xd0;
            img.bgra[i + 3] = 255;
        }
        img.bgra[0] = 0xff;
        img.bgra[1] = 0x00;
        img.bgra[2] = 0x00;  // pixel (0,0) blue
        auto png = rdp::bgraToPng(img);
        ASSERT_TRUE(png.has_value());
        core.clipboardAnswers[pb::CLIPBOARD_FORMAT_IMAGE_PNG] = std::string(png->begin(), png->end());
        mark = core.events.size();
        offerToRemote("offer-image-00001", {pb::CLIPBOARD_FORMAT_IMAGE_PNG});
        settle(800ms);
        EXPECT_LT(core.indexOf(isRequest, mark), 0)
            << core.events[static_cast<std::size_t>(core.indexOf(isRequest, mark))].ShortDebugString();
        pasted = remote.paste();
        EXPECT_NE(pasted.find("image:40x24:d09010:0000ff"), std::string::npos) << pasted << core.dump();
        EXPECT_GE(core.indexOf(
                      [](const auto& e) {
                          return e.has_clipboard_request() &&
                                 e.clipboard_request().format() == pb::CLIPBOARD_FORMAT_IMAGE_PNG;
                      },
                      mark),
                  0);
    }

    // ---- policy: images no longer allowed, direction from-remote only ----
    {
        pb::CoreToWorker m;
        auto* p = m.mutable_set_clipboard_policy()->mutable_policy();
        p->set_direction(pb::CLIPBOARD_DIRECTION_FROM_REMOTE);
        p->set_allow_text(true);
        core.send(m);
    }
    settle(500ms);
    mark = core.events.size();
    offerToRemote("offer-denied-0001", {pb::CLIPBOARD_FORMAT_TEXT_UTF8});
    settle(500ms);
    pasted = remote.paste(2500);
    EXPECT_EQ(pasted.find("text:" + hex(localText)), std::string::npos)
        << "to-remote clipboard must be withdrawn by policy: " << pasted;
    EXPECT_LT(core.indexOf(isRequest, mark), 0);
    if (rdp::pngCodecBuilt()) {
        mark = core.events.size();
        remote.own({"set-image", "30", "30", "aa5500"});
        settle(1500ms);
        const auto* e = core.findLast(isOffer, mark);
        if (e) {
            EXPECT_FALSE(hasFormat(e->clipboard_offer(), pb::CLIPBOARD_FORMAT_IMAGE_PNG))
                << "images are not on the allow-list";
        }
    }
    // text from the remote is still allowed in this direction
    mark = core.events.size();
    remote.own({"set-text", "still allowed"});
    ASSERT_TRUE(pump(
        [&] {
            const auto* e = core.findLast(isOffer, mark);
            return e && hasFormat(e->clipboard_offer(), pb::CLIPBOARD_FORMAT_TEXT_UTF8);
        },
        10s))
        << core.dump();
    offer = core.findLast(isOffer, mark)->clipboard_offer();
    // ... until the policy disables the clipboard: requests are denied
    {
        pb::CoreToWorker m;
        m.mutable_set_clipboard_policy()->mutable_policy()->set_direction(pb::CLIPBOARD_DIRECTION_DISABLED);
        core.send(m);
    }
    mark = core.events.size();
    request(offer.offer_id(), pb::CLIPBOARD_FORMAT_TEXT_UTF8);
    ASSERT_TRUE(pump([&] { return core.indexOf(isData, mark) >= 0; }, 5s));
    EXPECT_EQ(core.findLast(isData, mark)->clipboard_data().error().code(), pb::ERROR_CODE_PERMISSION_DENIED);
    EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_FAILED));
}

// ------------------------------------------------------------------------------------------
// File transfer (§16.6): drive redirection of one broker directory is negotiated only when asked.
TEST_F(RdpRich, F_DriveRedirectionCapabilityGated) {
    const auto dir = std::filesystem::path(env("REMOTEWM_XRDP_TMP")) / "broker";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "hello.txt") << "hello from the controller\n";
    {
        FakeCore core;
        start(core);
        auto m = core.makeConnect();
        auto* dr = m.mutable_connect()->mutable_drive_redirection();
        dr->set_enabled(true);
        dr->set_directory(dir.string());
        dr->set_name("Broker");
        dr->set_read_only(true);
        core.connectAndWait(m);
        ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->drive_redirection(); }, 10s))
            << "rdpdr not negotiated\n"
            << core.dump();
        EXPECT_TRUE(core.caps()->drive_redirection_read_only());
        // the server saw exactly our drive
        ASSERT_TRUE(pump(
            [&] {
                return sh("cat $(find " + env("REMOTEWM_XRDP_TMP") +
                          " -name 'xrdp-chansrv*.log') 2>/dev/null | grep -c \"Detected remote drive 'Broker'\"") !=
                       "0\n";
            },
            5s));
        EXPECT_EQ(sh("cat $(find " + env("REMOTEWM_XRDP_TMP") +
                     " -name 'xrdp-chansrv*.log') 2>/dev/null | grep 'Detected remote drive' | grep -vc \"'Broker'\""),
                  "0\n")
            << "only the explicit broker directory may be redirected";
    }
    settle(500ms);
    {
        FakeCore core;  // not enabled in the profile: no device channel, capability false
        start(core);
        core.connectAndWait(core.makeConnect());
        ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->clipboard().text(); }, 10s));
        settle(1000ms);
        EXPECT_FALSE(core.caps()->drive_redirection());
        EXPECT_FALSE(core.caps()->drive_redirection_read_only());
    }
    {
        FakeCore core;  // a directory that does not exist is refused before connecting
        start(core);
        auto m = core.makeConnect();
        auto* dr = m.mutable_connect()->mutable_drive_redirection();
        dr->set_enabled(true);
        dr->set_directory((dir / "missing").string());
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.sawState(pb::WORKER_CONNECTION_STATE_FAILED); }, 5s));
        const auto* f = core.findLast([](const auto& e) {
            return e.has_connection_state_changed() &&
                   e.connection_state_changed().state() == pb::WORKER_CONNECTION_STATE_FAILED;
        });
        EXPECT_EQ(f->connection_state_changed().error().code(), pb::ERROR_CODE_NOT_FOUND);
        EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTING));
    }
}

// ------------------------------------------------------------------------------------------
// RDP Gateway (UC-110): no gateway server exists here; what can be shown end to end is that the
// worker really goes to the gateway (never silently direct) and reports an honest failure.
TEST_F(RdpRich, G_GatewayIsNeverBypassed) {
    FakeCore core;
    start(core);
    auto m = core.makeConnect();
    m.mutable_connect()->set_gateway_host("127.0.0.1");
    m.mutable_connect()->set_gateway_port(1);  // nothing listens there
    m.mutable_connect()->set_gateway_username("gwuser");
    m.mutable_connect()->set_connect_timeout_ms(3000);
    core.send(m);
    ASSERT_TRUE(pump(
        [&] {
            return core.sawState(pb::WORKER_CONNECTION_STATE_FAILED) ||
                   core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED);
        },
        30s))
        << core.dump();
    EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_CONNECTED))
        << "must not fall back to a direct connection when the gateway is unreachable";
    EXPECT_EQ(core.surface(), nullptr);
    // the target's certificate was never even fetched: the connection attempt went to the gateway
    EXPECT_LT(core.indexOf([](const auto& e) {
        return e.has_peer_identity_observed() && !e.peer_identity_observed().gateway();
    }),
              0)
        << core.dump();
}

// ------------------------------------------------------------------------------------------
// §25.4 "timeout/recovery if the server does not apply it": the X server refuses resizes
// (run_xrdp_stack.sh with REMOTEWM_XRDP_FIXED_SIZE=1).
TEST_F(RdpRich, H_ResizeNotAppliedByServerRecovers) {
    if (env("REMOTEWM_XRDP_FIXED_SIZE") != "1")
        GTEST_SKIP() << "needs REMOTEWM_XRDP_FIXED_SIZE=1";
    FakeCore core;
    start(core);
    core.connectAndWait(core.makeConnect());
    ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->video().dynamic_resolution(); }, 10s)) << core.dump();
    ASSERT_TRUE(pump([&] { return core.surface() != nullptr; }));
    const pb::FrameSurfaceCreated first = *core.surface();
    std::size_t mark = core.events.size();
    core.requestResolution(1280, 800);
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 20s)) << core.dump();
    std::printf("[fixed-size] result: %s\n", core.displayResult(mark)->ShortDebugString().c_str());
    EXPECT_FALSE(core.displayResult(mark)->applied()) << "the server kept its size: success must not be reported";
    EXPECT_TRUE(core.displayResult(mark)->has_error());
    EXPECT_EQ(core.displayResult(mark)->width(), 1024u);
    EXPECT_EQ(core.displayResult(mark)->height(), 768u);
    // the worker stays up and consistent: same surface and layout, no failure reported
    EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_FAILED)) << core.dump();
    EXPECT_EQ(core.surface()->generation(), first.generation());
    EXPECT_EQ(core.surface()->width(), 1024u);
    EXPECT_EQ(core.layout()->desktop_width(), 1024u);
    // not stuck in "outstanding": the next request is evaluated again (and honestly fails again)
    mark = core.events.size();
    core.requestResolution(1152, 864);
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 20s)) << core.dump();
    EXPECT_FALSE(core.displayResult(mark)->applied());
    EXPECT_EQ(core.displayResult(mark)->error().code(), pb::ERROR_CODE_TIMEOUT)
        << core.displayResult(mark)->error().message();
    EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_FAILED));
    // xrdp 0.10 stops forwarding screen updates after its own failed resize ("VNC server resize
    // failed"), which no client request can undo. Core's recovery is a reconnect on the same worker:
    {
        pb::CoreToWorker m;
        m.mutable_disconnect()->set_reason(pb::DISCONNECT_REASON_USER);
        core.send(m);
    }
    ASSERT_TRUE(pump([&] { return core.sawState(pb::WORKER_CONNECTION_STATE_DISCONNECTED); }, 10s)) << core.dump();
    settle(500ms);
    mark = core.events.size();
    core.send(*std::make_unique<pb::CoreToWorker>(core.makeConnect()));
    ASSERT_TRUE(pump(
        [&] {
            return core.indexOf(
                       [](const auto& e) {
                           return e.has_connection_state_changed() &&
                                  e.connection_state_changed().state() == pb::WORKER_CONNECTION_STATE_CONNECTED;
                       },
                       mark) >= 0;
        },
        25s))
        << core.dump();
    ASSERT_TRUE(pump(
        [&] { return core.findLast([](const auto& e) { return e.has_frame_surface_created(); }, mark) != nullptr; },
        10s));
    EXPECT_GT(core.surface()->generation(), first.generation());
    auto reader = core.openRing(*core.surface());
    ASSERT_TRUE(reader.has_value());
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " 228844");
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader, 800, 600, 0x22, 0x88, 0x44); }, 10s))
        << "frames must flow again after the reconnect";
    sh(env("REMOTEWM_X11_SOLID_ROOT") + " 3366cc");
}

// ------------------------------------------------------------------------------------------
// The documented shared test endpoint (tests/integration/endpoints: rdp-xrdp, 127.0.0.1:13389,
// xrdp + sesman + Xvnc). Not part of ctest (it changes the size of a session other clients may be
// looking at); run by hand:
//   REMOTEWM_DOCKER_ARGS="--network host" scripts/dev.sh env REMOTEWM_RDP_SHARED_ENDPOINT=1
//   REMOTEWM_XRDP_HOST=127.0.0.1
//     REMOTEWM_XRDP_PORT=13389 REMOTEWM_XRDP_USER=rws REMOTEWM_XRDP_PASSWORD=rwstest1
//     REMOTEWM_RDP_WORKER_BIN=<build>/bin/remotewm-rdp-worker <build>/bin/remotewm_rdp_rich_integration_tests
//     --gtest_filter='RdpRich.Z_*'      (one command line)
TEST_F(RdpRich, Z_SharedEndpointDispResize) {
    FakeCore core;
    start(core);
    core.connectAndWait(core.makeConnect(1280, 720));
    ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->video().dynamic_resolution(); }, 20s)) << core.dump();
    ASSERT_TRUE(pump([&] { return core.surface() != nullptr && core.surface()->width() == 1280u; }, 20s))
        << core.dump();
    const pb::FrameSurfaceCreated first = *core.surface();
    EXPECT_EQ(first.height(), 720u);
    auto reader1 = core.openRing(first);
    ASSERT_TRUE(reader1.has_value());
    // endpoint root colour #8a3b12 between the fixture windows
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader1, 700, 330, 0x8a, 0x3b, 0x12); }, 15s));
    std::size_t mark = core.events.size();
    const auto t0 = std::chrono::steady_clock::now();
    core.requestResolution(1440, 900);
    ASSERT_TRUE(pump([&] { return core.surface()->generation() != first.generation(); }, 30s)) << core.dump();
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    const pb::FrameSurfaceCreated second = *core.surface();
    EXPECT_EQ(second.width(), 1440u);
    EXPECT_EQ(second.height(), 900u);
    EXPECT_TRUE(core.distinctRings(first, second));
    ASSERT_TRUE(pump(
        [&] {
            return core.indexOf(
                       [&](const auto& e) {
                           return e.has_frame_surface_destroyed() &&
                                  e.frame_surface_destroyed().generation() == first.generation();
                       },
                       mark) >= 0;
        },
        5s));
    EXPECT_LT(core.indexOf(
                  [&](const auto& e) {
                      return e.has_frame_surface_created() &&
                             e.frame_surface_created().generation() == second.generation();
                  },
                  mark),
              core.indexOf(
                  [&](const auto& e) {
                      return e.has_frame_surface_destroyed() &&
                             e.frame_surface_destroyed().generation() == first.generation();
                  },
                  mark));
    ASSERT_TRUE(pump([&] { return core.displayResult(mark) != nullptr; }, 10s));
    std::printf("[endpoint] resize 1280x720 -> 1440x900 took %lld ms; result: %s\n", static_cast<long long>(ms),
                core.displayResult(mark)->ShortDebugString().c_str());
    const auto* resized = core.findLast([](const auto& e) { return e.has_remote_desktop_resized(); }, mark);
    ASSERT_NE(resized, nullptr);
    EXPECT_EQ(resized->remote_desktop_resized().width(), 1440u);
    auto reader2 = core.openRing(second);
    ASSERT_TRUE(reader2.has_value());
    EXPECT_TRUE(pump([&] { return ringPixelIs(*reader2, 700, 330, 0x8a, 0x3b, 0x12); }, 15s))
        << "no pixels on the new ring";
    core.expectOldRingGone(first, *reader1);
    EXPECT_FALSE(core.sawState(pb::WORKER_CONNECTION_STATE_FAILED));
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    log::setLevel(log::Level::Warn);
    return RUN_ALL_TESTS();
}
