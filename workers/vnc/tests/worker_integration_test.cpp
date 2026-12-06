// Plays the role of remotewm-core for remotewm-vnc-worker (docs/protocol/worker-launch.md) against the
// in-tree synthetic RFB server and a real TigerVNC Xvnc (separate GPL process, tests only).
// Covers both frame transports (sealed memfd passed with the announcement / legacy named shm) and
// both credential deliveries (one-shot descriptor / inline) of docs/protocol/fd-transport-migration.md.
// Every test selects its mode explicitly, so flipping the worker's compiled defaults needs no edit here.
#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>

#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/paths.h"
#include "remotewm/ipc/server.h"
#include "remotewm/rfb/des.h"
#include "remotewm/rfb_testing/synthetic_server.h"
#include "remotewm/vault/credential_delivery.h"
#include "worker_control.pb.h"

using namespace remotewm;
namespace pb = remotewm::v1;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using rfb::testing::InputEvent;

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
bool pump(F&& pred, std::chrono::milliseconds timeout = 10s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (pred())
            return true;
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
    std::string username;  // ProvideCredential.username ("" = the worker falls back to Connect.username)
    bool acceptCert = true, helloOk = false, seqMonotonic = true;
    std::string clipboardText = "to-remote \xE2\x9C\x93 za\xC5\xBC\xC3\xB3\xC5\x82\xC4\x87";  // UTF-8 beyond Latin-1
    std::uint64_t lastSeq = 0, coreSeq = 0;
    // What a ProvideCredential carries. OneShot is the production contract.
    enum class Delivery { OneShot, Inline, FdFlagWithoutDescriptor };
    Delivery delivery = Delivery::OneShot;
    QStringList extraArgs;                             // e.g. --fd-rings, --legacy-shm, --forbid-inline-credentials
    std::string envFdRings;                            // REMOTEWM_FD_RINGS for the worker ("" = unset)
    std::map<std::uint64_t, vault::UniqueFd> ringFds;  // generation -> sealed memfd received with the announcement
    pb::WorkerHello hello;
    QByteArray workerLog;  // the worker's stderr (also forwarded)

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
        QProcessEnvironment penv = QProcessEnvironment::systemEnvironment();
        penv.remove("REMOTEWM_FD_RINGS");
        if (!envFdRings.empty())
            penv.insert("REMOTEWM_FD_RINGS", QString::fromStdString(envFdRings));
        proc.setProcessEnvironment(penv);
        QStringList args = {"--session-id", QString::fromStdString(session.toString()), "--ipc", path, "--token-stdin"};
        args += extraArgs;
        proc.start(QString::fromStdString(env("REMOTEWM_VNC_WORKER_BIN")), args);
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
    void provideCredential(const pb::AuthenticationRequested& req) {
        pb::CoreToWorker r;
        auto* c = r.mutable_provide_credential();
        c->set_request_id(req.request_id());
        c->set_kind(req.kind());
        c->set_username(username);
        ASSERT_NE(conn, nullptr);
        r.set_sequence(++coreSeq);
        auto secret = vault::SecureBuffer::copyFromText(password);
        ASSERT_TRUE(secret.has_value());
        switch (delivery) {
            case Delivery::OneShot: {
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
            EXPECT_TRUE(ok.has_value()) << (ok ? "" : ok.error().message);
            ringFds[f.generation()] = vault::UniqueFd(fds.take(0));
        } else {
            EXPECT_TRUE(fds.empty()) << "descriptor on a message that must not carry one: "
                                     << m.ShortDebugString().substr(0, 80);
        }
        if (m.has_hello()) {
            hello = m.hello();
            hello.clear_token();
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
        for (const auto& e : events)
            if (pred(e))
                return &e;
        return nullptr;
    }
    const pb::ConnectionStateChanged* state(pb::WorkerConnectionState s) const {
        const auto* e = find([s](const pb::WorkerToCore& m) {
            return m.has_connection_state_changed() && m.connection_state_changed().state() == s;
        });
        return e ? &e->connection_state_changed() : nullptr;
    }
    bool settled() const {
        return state(pb::WORKER_CONNECTION_STATE_CONNECTED) || state(pb::WORKER_CONNECTION_STATE_FAILED);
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
    std::vector<pb::DisplayRequestResult> displayResults() const {
        std::vector<pb::DisplayRequestResult> out;
        for (const auto& e : events)
            if (e.has_display_request_result())
                out.push_back(e.display_request_result());
        return out;
    }
    void requestResolution(std::uint32_t w, std::uint32_t h, bool automatic = false) {
        pb::CoreToWorker m;
        m.mutable_request_resolution()->mutable_display()->set_width(w);
        m.mutable_request_resolution()->mutable_display()->set_height(h);
        m.mutable_request_resolution()->set_automatic(automatic);
        send(m);
    }
    // Sends one RequestResolution and returns the single DisplayRequestResult it must produce.
    std::optional<pb::DisplayRequestResult> resolve(std::uint32_t w, std::uint32_t h,
                                                    std::chrono::milliseconds timeout = 10s, bool automatic = false) {
        const std::size_t before = displayResults().size();
        requestResolution(w, h, automatic);
        if (!pump([&] { return displayResults().size() > before; }, timeout))
            return std::nullopt;
        return displayResults()[before];
    }
    const pb::Capabilities* caps() const {
        const pb::Capabilities* last = nullptr;
        for (const auto& e : events)
            if (e.has_capabilities_changed())
                last = &e.capabilities_changed().capabilities();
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
        if (proc.state() != QProcess::NotRunning) {
            proc.kill();
            proc.waitForFinished(3000);
        }
    }
};

std::optional<std::uint32_t> ringPixel(frame::FrameRingReader& reader, std::uint32_t x, std::uint32_t y) {
    auto view = reader.acquireLatest(frame::AcquireMode::AllowRepeat);
    if (!view)
        return std::nullopt;
    std::optional<std::uint32_t> out;
    if (x < view->width && y < view->height) {
        std::uint32_t v = 0;
        std::memcpy(&v,
                    reinterpret_cast<const std::uint8_t*>(view->pixels.data()) +
                        static_cast<std::size_t>(y) * view->stride + x * 4,
                    4);
        out = v;
    }
    reader.release();
    return out;
}
std::size_t ringCount(frame::FrameRingReader& reader, std::uint32_t colour) {
    auto view = reader.acquireLatest(frame::AcquireMode::AllowRepeat);
    if (!view)
        return 0;
    std::size_t n = 0;
    for (std::uint32_t y = 0; y < view->height; ++y)
        for (std::uint32_t x = 0; x < view->width; ++x) {
            std::uint32_t v = 0;
            std::memcpy(&v,
                        reinterpret_cast<const std::uint8_t*>(view->pixels.data()) +
                            static_cast<std::size_t>(y) * view->stride + x * 4,
                        4);
            n += (v | 0xFF000000u) == colour;
        }
    reader.release();
    return n;
}

class VncWorker : public ::testing::Test {
protected:
    void SetUp() override {
        if (env("REMOTEWM_VNC_WORKER_BIN").empty())
            GTEST_SKIP() << "REMOTEWM_VNC_WORKER_BIN not set (run via ctest)";
    }
};
}  // namespace

namespace {
enum class RingMode { Fd, LegacyShm, WorkerDefault };

void fullSessionAsCore(RingMode mode) {
    rfb::testing::SyntheticServerOptions opt;
    rfb::testing::SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    FakeCore core;
    if (mode == RingMode::Fd)
        core.extraArgs = {"--fd-rings"};
    if (mode == RingMode::LegacyShm)
        core.extraArgs = {"--legacy-shm"};
    core.launch();
    if (::testing::Test::HasFatalFailure())
        return;
    EXPECT_TRUE(core.hello.accepts_fd_credentials());
    if (mode != RingMode::WorkerDefault) {
        EXPECT_EQ(core.hello.publishes_fd_rings(), mode == RingMode::Fd);
    }
    const bool fd = core.hello.publishes_fd_rings();  // the worker announces what it is going to do
    auto connect = core.makeConnect(server.port());
    (*connect.mutable_connect()->mutable_protocol_options())["vnc.allow_none"] =
        "true";  // explicit test mode, loopback
    core.send(connect);
    ASSERT_TRUE(pump([&] { return core.settled(); }));
    ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr) << core.events.back().ShortDebugString();
    EXPECT_EQ(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);  // no secret needed

    // surface announced, ring readable, pixels match the deterministic pattern
    ASSERT_TRUE(pump(
        [&] { return core.surface() != nullptr && core.find([](const auto& e) { return e.has_frame_ready(); }); }));
    const pb::FrameSurfaceCreated sf = *core.surface();
    EXPECT_EQ(sf.width(), 320u);
    EXPECT_EQ(sf.height(), 240u);
    EXPECT_EQ(sf.pixel_format(), pb::PIXEL_FORMAT_BGRX8888);
    EXPECT_EQ(sf.generation(), 1u);
    EXPECT_EQ(sf.ring_fd_attached(), fd);
    if (fd) {
        EXPECT_TRUE(sf.shm_name().empty());
        EXPECT_FALSE(core.shmEntryExists());  // nothing with a name anywhere
    } else {
        EXPECT_EQ(sf.shm_name(), frame::makeRingName(core.session, 1));
        EXPECT_TRUE(core.ringFds.empty());
    }
    auto reader = core.openRing(sf);
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    for (auto [x, y] : {std::pair{3u, 3u}, {40u, 40u}, {200u, 50u}, {10u, 200u}, {250u, 150u}}) {
        const auto px = ringPixel(*reader, x, y);
        ASSERT_TRUE(px.has_value());
        EXPECT_EQ(*px | 0xFF000000u, rfb::testing::patternPixel(x, y, 320, 240, 0)) << x << "," << y;
    }

    // capabilities are honest
    ASSERT_TRUE(pump([&] {
        return core.caps() && core.caps()->video().dynamic_resolution() && core.caps()->video().remote_cursor();
    }));
    EXPECT_EQ(core.caps()->protocol(), pb::PROTOCOL_VNC);
    EXPECT_EQ(core.caps()->mode(), pb::SESSION_MODE_CONSOLE_MIRROR);
    EXPECT_FALSE(core.caps()->audio().playback());
    EXPECT_FALSE(core.caps()->clipboard().files());
    EXPECT_TRUE(core.caps()->clipboard().text());
    EXPECT_FALSE(core.caps()->identity().encrypted_transport());
    ASSERT_NE(core.find([](const auto& e) { return e.has_cursor_changed() && e.cursor_changed().has_shape(); }),
              nullptr);

    // input: bare HID usage, page-qualified usage, explicit keysym, pointer + wheel, special key, release-all
    core.key(0x04, 'a', true);
    core.key(0x04, 'a', false);
    core.key(0x00070028, 0, true);  // Enter (page-qualified)
    core.key(0x00070028, 0, false);
    core.key(0, 0, true, 0xFFE1);  // Shift_L by keysym, left pressed
    core.pointer(30, 40, pb::POINTER_BUTTON_MASK_LEFT | pb::POINTER_BUTTON_MASK_RIGHT);
    core.pointer(31, 41, pb::POINTER_BUTTON_MASK_LEFT, -120);
    {
        pb::CoreToWorker m;
        m.mutable_release_all_input();
        core.send(m);
    }
    {
        pb::CoreToWorker m;
        m.mutable_send_special_key()->set_key(pb::SPECIAL_KEY_ALT_F4);
        core.send(m);
    }
    std::vector<InputEvent> keys, ptrs;
    ASSERT_TRUE(pump([&] {
        keys.clear();
        ptrs.clear();
        for (const auto& e : server.events()) {
            if (e.kind == InputEvent::Kind::Key)
                keys.push_back(e);
            if (e.kind == InputEvent::Kind::Pointer)
                ptrs.push_back(e);
        }
        return keys.size() >= 10 && ptrs.size() >= 5;
    })) << keys.size()
        << " keys, " << ptrs.size() << " pointer events";
    EXPECT_EQ(keys[0].keysym, 0x61u);
    EXPECT_TRUE(keys[0].down);
    EXPECT_EQ(keys[1].keysym, 0x61u);
    EXPECT_FALSE(keys[1].down);
    EXPECT_EQ(keys[2].keysym, 0xFF0Du);
    EXPECT_TRUE(keys[2].down);
    EXPECT_EQ(keys[4].keysym, 0xFFE1u);
    EXPECT_TRUE(keys[4].down);
    EXPECT_EQ(keys[5].keysym, 0xFFE1u);
    EXPECT_FALSE(keys[5].down);  // ReleaseAllInput
    EXPECT_EQ(keys[6].keysym, 0xFFE9u);
    EXPECT_EQ(keys[7].keysym, 0xFFC1u);  // Alt+F4
    EXPECT_EQ(ptrs[0].x, 30);
    EXPECT_EQ(ptrs[0].y, 40);
    EXPECT_EQ(ptrs[0].buttons, 1 | 4);
    EXPECT_EQ(ptrs[1].buttons, 1);
    EXPECT_EQ(ptrs[2].buttons, 1 | 16);  // wheel down pulse
    EXPECT_EQ(ptrs[3].buttons, 1);
    EXPECT_EQ(ptrs[4].buttons, 0);  // ReleaseAllInput

    // clipboard: controller -> remote (offer, lazy request, data), and remote -> controller (server echoes)
    {
        pb::CoreToWorker m;
        auto* o = m.mutable_offer_clipboard();
        o->set_offer_id("0123456789abcdef");
        o->add_formats()->set_format(pb::CLIPBOARD_FORMAT_TEXT_UTF8);
        core.send(m);
    }
    ASSERT_TRUE(pump([&] {
        for (const auto& e : server.events())
            if (e.kind == InputEvent::Kind::CutText && e.text == core.clipboardText)
                return true;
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
    EXPECT_EQ(core.find([](const auto& e) { return e.has_clipboard_data(); })->clipboard_data().data(),
              "echo:" + core.clipboardText);  // UTF-8 intact both ways

    // resize: NEW ring announced, then the old one destroyed
    {
        pb::CoreToWorker m;
        m.mutable_request_resolution()->mutable_display()->set_width(400);
        m.mutable_request_resolution()->mutable_display()->set_height(300);
        core.send(m);
    }
    ASSERT_TRUE(pump([&] {
        return core.surface()->generation() == 2 &&
               core.find([](const auto& e) { return e.has_frame_surface_destroyed(); });
    }));
    EXPECT_EQ(core.surface()->width(), 400u);
    ASSERT_TRUE(pump([&] { return !core.displayResults().empty(); }));  // and the request is answered
    EXPECT_TRUE(core.displayResults()[0].applied());
    EXPECT_FALSE(core.displayResults()[0].has_error());
    EXPECT_EQ(core.displayResults()[0].width(), 400u);
    EXPECT_EQ(core.displayResults()[0].height(), 300u);
    EXPECT_EQ(core.find([](const auto& e) { return e.has_frame_surface_destroyed(); })
                  ->frame_surface_destroyed()
                  .generation(),
              1u);
    EXPECT_EQ(core.surface()->ring_fd_attached(), fd);
    if (fd) {  // a NEW descriptor for the new generation, a different object from the first ring
        ASSERT_EQ(core.ringFds.size(), 2u);
        ASSERT_TRUE(core.ringFds.at(2).valid());
        EXPECT_GT(core.surface()->shm_size_bytes(), sf.shm_size_bytes());
    }
    auto reader2 = core.openRing(*core.surface());
    ASSERT_TRUE(reader2.has_value()) << reader2.error().message;
    ASSERT_TRUE(pump([&] {
        const auto px = ringPixel(*reader2, 300, 40);
        return px && (*px | 0xFF000000u) == rfb::testing::patternPixel(300, 40, 400, 300, 0);
    }));
    if (fd) {
        // The old ring cannot be unlinked or truncated under the reader: the mapping opened before the
        // resize stays readable (last 320x240 frame) although the worker destroyed its writer.
        const auto px = ringPixel(*reader, 40, 40);
        ASSERT_TRUE(px.has_value());
        EXPECT_EQ(*px | 0xFF000000u, rfb::testing::patternPixel(40, 40, 320, 240, 0));
    } else {
        EXPECT_FALSE(frame::FrameRingReader::open(sf.shm_name()).has_value());  // old ring unlinked
    }

    ASSERT_TRUE(pump(
        [&] {
            return core.find([](const auto& e) {
                return e.has_metrics_updated() && e.metrics_updated().frames_published() > 0;
            }) != nullptr;
        },
        5s));
    EXPECT_TRUE(core.seqMonotonic);
    EXPECT_EQ(core.displayResults().size(), 1u);  // one request, one result

    // worker exits when the socket closes; nothing is left in /dev/shm in either mode
    const std::string ring2 = core.surface()->shm_name();
    core.conn->close();
    ASSERT_TRUE(pump([&] { return core.proc.state() == QProcess::NotRunning; }, 8s))
        << "worker did not exit after IPC close";
    EXPECT_EQ(core.proc.exitCode(), 0);
    EXPECT_FALSE(core.shmEntryExists());
    if (fd) {  // the received descriptor outlives the worker: still mapped, still the last frame
        const auto px = ringPixel(*reader2, 300, 40);
        ASSERT_TRUE(px.has_value());
        EXPECT_EQ(*px | 0xFF000000u, rfb::testing::patternPixel(300, 40, 400, 300, 0));
        EXPECT_TRUE(reader2->acquireLatest(frame::AcquireMode::AllowRepeat).has_value());
    } else {
        EXPECT_FALSE(frame::FrameRingReader::open(ring2).has_value());
    }
}
}  // namespace

TEST_F(VncWorker, SyntheticServerFullSessionAsCoreFdRings) {
    fullSessionAsCore(RingMode::Fd);
}
TEST_F(VncWorker, SyntheticServerFullSessionAsCoreLegacyShm) {
    fullSessionAsCore(RingMode::LegacyShm);
}
TEST_F(VncWorker, SyntheticServerFullSessionAsCoreWorkerDefault) {
    fullSessionAsCore(RingMode::WorkerDefault);
}

TEST_F(VncWorker, RingModeSelectionEnvAndFlags) {
    {
        FakeCore core;  // REMOTEWM_FD_RINGS=1 selects fd rings
        core.envFdRings = "1";
        core.launch();
        if (HasFatalFailure())
            return;
        EXPECT_TRUE(core.hello.publishes_fd_rings());
    }
    {
        FakeCore core;  // REMOTEWM_FD_RINGS=0 selects named rings whatever the compiled default is
        core.envFdRings = "0";
        core.launch();
        if (HasFatalFailure())
            return;
        EXPECT_FALSE(core.hello.publishes_fd_rings());
    }
    {
        FakeCore core;  // an explicit flag beats the environment
        core.envFdRings = "1";
        core.extraArgs = {"--legacy-shm"};
        core.launch();
        if (HasFatalFailure())
            return;
        EXPECT_FALSE(core.hello.publishes_fd_rings());
    }
}

TEST_F(VncWorker, SetVisibilityTargetFpsPacesUpdateRequests) {
    rfb::testing::SyntheticServerOptions opt;
    opt.animate = true;  // new content every 100 ms: an unpaced focused session requests ~10 updates/s
    opt.forceEncoding = 16;
    rfb::testing::SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    FakeCore core;
    core.launch();
    if (HasFatalFailure())
        return;
    auto connect = core.makeConnect(server.port());
    (*connect.mutable_connect()->mutable_protocol_options())["vnc.allow_none"] = "true";
    core.send(connect);
    ASSERT_TRUE(pump([&] { return core.settled() && core.find([](const auto& e) { return e.has_frame_ready(); }); }));
    auto requests = [&] {
        std::size_t n = 0;
        for (const auto& e : server.events())
            n += e.kind == InputEvent::Kind::UpdateRequest;
        return n;
    };
    auto setVisibility = [&](pb::VisibilityTier tier, std::uint32_t fps) {
        pb::CoreToWorker m;
        m.mutable_set_visibility()->set_tier(tier);
        m.mutable_set_visibility()->set_target_fps(fps);
        core.send(m);
    };
    auto countFor = [&](std::chrono::milliseconds d) {
        const auto before = requests();
        pump([] { return false; }, d);
        return requests() - before;
    };
    setVisibility(pb::VISIBILITY_TIER_FOCUSED, 3);
    pump([] { return false; }, 500ms);
    const auto paced = countFor(2000ms);
    EXPECT_LE(paced, 8u);
    EXPECT_GE(paced, 3u);
    setVisibility(pb::VISIBILITY_TIER_FOCUSED, 0);  // 0 = the tier's own pacing
    pump([] { return false; }, 300ms);
    const auto unpaced = countFor(2000ms);
    EXPECT_GE(unpaced, 12u);
    std::printf("[vnc-worker/fps] update requests in 2 s: target_fps 3 -> %zu, 0 -> %zu\n", paced, unpaced);
}

// ---- RequestResolution -> exactly one DisplayRequestResult, whatever the server does ----
namespace {
// A worker connected (security None, loopback test mode) to a synthetic server with the given options.
struct ResizeSession {
    rfb::testing::SyntheticServer server;
    FakeCore core;
    explicit ResizeSession(const rfb::testing::SyntheticServerOptions& opt) : server(opt) {}
    void connect(bool expectResizeCapability) {
        ASSERT_TRUE(server.start());
        core.launch();
        if (::testing::Test::HasFatalFailure())
            return;
        auto c = core.makeConnect(server.port());
        (*c.mutable_connect()->mutable_protocol_options())["vnc.allow_none"] = "true";
        core.send(c);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
        ASSERT_TRUE(pump(
            [&] { return core.surface() != nullptr && core.find([](const auto& e) { return e.has_frame_ready(); }); }));
        if (expectResizeCapability) {
            ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->video().dynamic_resolution(); }));
        }
    }
    std::size_t setDesktopSizeSeen() const {
        std::size_t n = 0;
        for (const auto& e : server.events())
            n += e.kind == InputEvent::Kind::SetDesktopSize;
        return n;
    }
    // No further result shows up for a request that was already answered.
    void expectNoMoreResults(std::size_t count) {
        pump([] { return false; }, 300ms);
        EXPECT_EQ(core.displayResults().size(), count);
    }
};
}  // namespace

TEST_F(VncWorker, ResolutionRequestAppliedReportsNewSizeAndNewRing) {
    ResizeSession s({});
    s.connect(true);
    if (HasFatalFailure())
        return;
    const auto r = s.core.resolve(400, 300);
    ASSERT_TRUE(r.has_value()) << "no DisplayRequestResult";
    EXPECT_TRUE(r->applied());
    EXPECT_FALSE(r->has_error());
    EXPECT_EQ(r->width(), 400u);
    EXPECT_EQ(r->height(), 300u);
    // The new ring was announced before the result (the result is sent once the resize was applied).
    std::size_t surfaceAt = 0, resultAt = 0;
    for (std::size_t i = 0; i < s.core.events.size(); ++i) {
        if (s.core.events[i].has_frame_surface_created() && s.core.events[i].frame_surface_created().generation() == 2)
            surfaceAt = i;
        if (s.core.events[i].has_display_request_result())
            resultAt = i;
    }
    ASSERT_NE(surfaceAt, 0u);
    EXPECT_LT(surfaceAt, resultAt);
    EXPECT_EQ(s.core.surface()->width(), 400u);
    EXPECT_EQ(s.core.surface()->height(), 300u);
    // `automatic` requests are answered just the same; one already satisfied is confirmed by the server.
    const auto again = s.core.resolve(480, 360, 10s, true);
    ASSERT_TRUE(again.has_value());
    EXPECT_TRUE(again->applied());
    EXPECT_EQ(again->width(), 480u);
    const auto same = s.core.resolve(480, 360);
    ASSERT_TRUE(same.has_value());
    EXPECT_TRUE(same->applied());
    EXPECT_EQ(same->width(), 480u);
    EXPECT_EQ(same->height(), 360u);
    s.expectNoMoreResults(3);
    EXPECT_EQ(s.setDesktopSizeSeen(), 3u);
}

TEST_F(VncWorker, ResolutionRequestRefusedByServerReportsStatusAndCurrentSize) {
    const std::pair<std::uint16_t, pb::ErrorCode> cases[] = {{1, pb::ERROR_CODE_PERMISSION_DENIED},
                                                             {2, pb::ERROR_CODE_RESOURCE_EXHAUSTED},
                                                             {3, pb::ERROR_CODE_INVALID_ARGUMENT},
                                                             {7, pb::ERROR_CODE_UNKNOWN}};
    for (const auto& [status, code] : cases) {
        rfb::testing::SyntheticServerOptions opt;
        opt.allowResize = false;
        opt.resizeRefusalStatus = status;
        ResizeSession s(opt);
        s.connect(true);
        if (HasFatalFailure())
            return;
        const auto r = s.core.resolve(400, 300);
        ASSERT_TRUE(r.has_value()) << "silence after a refusal with status " << status;
        EXPECT_FALSE(r->applied());
        EXPECT_EQ(r->error().code(), code) << status;
        EXPECT_FALSE(r->error().message().empty());
        EXPECT_EQ(r->width(), 320u);
        EXPECT_EQ(r->height(), 240u);
        s.expectNoMoreResults(1);
        EXPECT_EQ(s.core.surface()->generation(), 1u);  // geometry and ring untouched
        EXPECT_EQ(s.core.state(pb::WORKER_CONNECTION_STATE_FAILED), nullptr);
        EXPECT_EQ(s.setDesktopSizeSeen(), 1u);
    }
}

TEST_F(VncWorker, ResolutionRequestUnsupportedInvalidAndNotConnectedAnswerImmediately) {
    {
        FakeCore core;  // no Connect yet
        core.launch();
        if (HasFatalFailure())
            return;
        const auto r = core.resolve(400, 300, 3s);
        ASSERT_TRUE(r.has_value()) << "silence while not connected";
        EXPECT_FALSE(r->applied());
        EXPECT_EQ(r->error().code(), pb::ERROR_CODE_UNAVAILABLE);
        EXPECT_EQ(r->width(), 0u);
        EXPECT_EQ(r->height(), 0u);
    }
    {
        rfb::testing::SyntheticServerOptions opt;  // a server without ExtendedDesktopSize
        opt.extendedDesktopSize = false;
        ResizeSession s(opt);
        s.connect(false);
        if (HasFatalFailure())
            return;
        EXPECT_FALSE(s.core.caps()->video().dynamic_resolution());
        const auto r = s.core.resolve(400, 300, 3s);
        ASSERT_TRUE(r.has_value()) << "silence from a server without resize support";
        EXPECT_FALSE(r->applied());
        EXPECT_EQ(r->error().code(), pb::ERROR_CODE_UNSUPPORTED);
        EXPECT_EQ(r->width(), 320u);
        EXPECT_EQ(r->height(), 240u);
        s.expectNoMoreResults(1);
        EXPECT_EQ(s.setDesktopSizeSeen(), 0u);  // nothing the server did not ask for
    }
    {
        ResizeSession s({});  // sizes that can never be requested
        s.connect(true);
        if (HasFatalFailure())
            return;
        std::size_t n = 0;
        for (auto [w, h] : {std::pair<std::uint32_t, std::uint32_t>{0, 300},
                            {400, 0},
                            {16385, 300},
                            {400, 70000},
                            {0xFFFFFFFFu, 0xFFFFFFFFu},
                            {65536 + 400, 300} /* must not be truncated to 400 */,
                            {16384, 16384} /* beyond the pixel budget */}) {
            const auto r = s.core.resolve(w, h, 3s);
            ASSERT_TRUE(r.has_value()) << w << "x" << h;
            EXPECT_FALSE(r->applied());
            EXPECT_EQ(r->error().code(), pb::ERROR_CODE_INVALID_ARGUMENT) << w << "x" << h;
            EXPECT_EQ(r->width(), 320u);
            EXPECT_EQ(r->height(), 240u);
            ++n;
        }
        s.expectNoMoreResults(n);
        EXPECT_EQ(s.setDesktopSizeSeen(), 0u);
        EXPECT_EQ(s.core.surface()->generation(), 1u);
        // after a disconnect the answer is "not connected", with no desktop
        pb::CoreToWorker bye;
        bye.mutable_disconnect();
        s.core.send(bye);
        ASSERT_TRUE(pump([&] { return s.core.state(pb::WORKER_CONNECTION_STATE_DISCONNECTED) != nullptr; }));
        const auto r = s.core.resolve(400, 300, 3s);
        ASSERT_TRUE(r.has_value());
        EXPECT_FALSE(r->applied());
        EXPECT_EQ(r->error().code(), pb::ERROR_CODE_UNAVAILABLE);
    }
}

TEST_F(VncWorker, ResolutionRequestNeverAnsweredTimesOutAndSecondRequestIsNotSilent) {
    rfb::testing::SyntheticServerOptions opt;
    opt.ignoreSetDesktopSize = true;
    ResizeSession s(opt);
    s.connect(true);
    if (HasFatalFailure())
        return;
    const auto t0 = std::chrono::steady_clock::now();
    s.core.requestResolution(400, 300);
    ASSERT_TRUE(pump([&] { return s.setDesktopSizeSeen() == 1; }));
    // A second request while the first is outstanding: refused at once (one outstanding request), not queued silently.
    const auto second = s.core.resolve(500, 400, 2s);
    ASSERT_TRUE(second.has_value()) << "silence for a request made while another is outstanding";
    EXPECT_FALSE(second->applied());
    EXPECT_EQ(second->error().code(), pb::ERROR_CODE_UNAVAILABLE);
    EXPECT_EQ(second->width(), 320u);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 3s);
    // The first one: bounded timeout.
    ASSERT_TRUE(pump([&] { return s.core.displayResults().size() == 2; }, 12s))
        << "an unanswered request never produced a result";
    const auto first = s.core.displayResults()[1];
    const auto took = std::chrono::steady_clock::now() - t0;
    EXPECT_FALSE(first.applied());
    EXPECT_EQ(first.error().code(), pb::ERROR_CODE_TIMEOUT);
    EXPECT_EQ(first.width(), 320u);
    EXPECT_EQ(first.height(), 240u);
    EXPECT_GE(took, 4s);
    EXPECT_LT(took, 9s);
    EXPECT_EQ(s.setDesktopSizeSeen(), 1u);
    // The session is alive and the next request is admitted (and times out again, since this server never answers).
    EXPECT_EQ(s.core.state(pb::WORKER_CONNECTION_STATE_FAILED), nullptr);
    s.core.requestResolution(400, 300);
    ASSERT_TRUE(pump([&] { return s.setDesktopSizeSeen() == 2; }));
    // ... and a request still unanswered when the session is torn down gets its result before DISCONNECTED.
    pb::CoreToWorker bye;
    bye.mutable_disconnect();
    s.core.send(bye);
    ASSERT_TRUE(pump([&] { return s.core.state(pb::WORKER_CONNECTION_STATE_DISCONNECTED) != nullptr; }));
    ASSERT_EQ(s.core.displayResults().size(), 3u);
    EXPECT_FALSE(s.core.displayResults()[2].applied());
    EXPECT_EQ(s.core.displayResults()[2].error().code(), pb::ERROR_CODE_UNAVAILABLE);
    s.expectNoMoreResults(3);
}

TEST_F(VncWorker, ResolutionRequestGrantedAtAnotherSizeIsReportedHonestly) {
    rfb::testing::SyntheticServerOptions opt;
    opt.resizeGrantWidth = 384;
    opt.resizeGrantHeight = 288;
    ResizeSession s(opt);
    s.connect(true);
    if (HasFatalFailure())
        return;
    const auto r = s.core.resolve(400, 300);
    ASSERT_TRUE(r.has_value());
    EXPECT_FALSE(r->applied());  // not the requested size
    EXPECT_EQ(r->error().code(), pb::ERROR_CODE_UNAVAILABLE);
    EXPECT_EQ(r->width(), 384u);  // what the desktop is now
    EXPECT_EQ(r->height(), 288u);
    ASSERT_TRUE(pump([&] { return s.core.surface()->generation() == 2; }));
    EXPECT_EQ(s.core.surface()->width(), 384u);
    s.expectNoMoreResults(1);
}

// One-shot delivery is covered by every authenticated test below (FakeCore's default). Here: the inline
// variants and a credential_fd_passed message without its descriptor.
TEST_F(VncWorker, CredentialDeliveryInlinePolicyAndMissingDescriptor) {
    rfb::testing::SyntheticServerOptions opt;
    opt.vncAuth = true;
    opt.password = "rightpw1";
    rfb::testing::SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    auto expectCancelled = [](FakeCore& core) {
        const auto* failed = core.state(pb::WORKER_CONNECTION_STATE_FAILED);
        ASSERT_NE(failed, nullptr) << "a credential that must be refused produced a connection";
        EXPECT_EQ(failed->error().code(), pb::ERROR_CODE_CANCELLED);
        EXPECT_EQ(failed->detail(), "authentication_cancelled");
        EXPECT_EQ(core.surface(), nullptr);
    };
    {
        FakeCore core;  // inline refused: authentication fails promptly, the secret is never used
        core.extraArgs = {"--forbid-inline-credentials"};
        core.delivery = FakeCore::Delivery::Inline;
        core.password = "rightpw1";
        core.launch();
        if (HasFatalFailure())
            return;
        auto m = core.makeConnect(server.port());
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }, 10s));
        expectCancelled(core);
        ASSERT_TRUE(pump([&] { return core.workerLog.contains("worker.credential_rejected"); }, 3s));
        EXPECT_FALSE(core.workerLog.contains("rightpw1"));
        // same worker, same policy: the one-shot descriptor is accepted
        core.events.clear();
        core.delivery = FakeCore::Delivery::OneShot;
        auto again = core.makeConnect(server.port());
        core.send(again);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        EXPECT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
    }
    {
        FakeCore core;  // inline allowed (transition / tests): works, with a deprecation line in the log
        core.extraArgs = {"--allow-inline-credentials"};
        core.delivery = FakeCore::Delivery::Inline;
        core.password = "rightpw1";
        core.launch();
        if (HasFatalFailure())
            return;
        auto m = core.makeConnect(server.port());
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        EXPECT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
        ASSERT_TRUE(pump([&] { return core.workerLog.contains("worker.credential_inline_deprecated"); }, 3s));
        EXPECT_FALSE(core.workerLog.contains("rightpw1"));
    }
    {
        FakeCore core;  // credential_fd_passed without a descriptor: refused, not a hang
        core.delivery = FakeCore::Delivery::FdFlagWithoutDescriptor;
        core.password = "rightpw1";
        core.launch();
        if (HasFatalFailure())
            return;
        auto m = core.makeConnect(server.port());
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }, 10s));
        expectCancelled(core);
    }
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
        dir = fs::temp_directory_path() /
              ("remotewm-vncworker-" + std::to_string(getpid()) + "-" + std::to_string(display));
        fs::create_directories(dir);
    }
    ~Xvnc() {
        for (pid_t p : pids)
            kill(p, SIGTERM);
        for (pid_t p : pids) {
            int st = 0;
            waitpid(p, &st, 0);
        }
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
            for (auto& a : args)
                argv.push_back(a.data());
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
    bool start(const std::vector<std::string>& extra, bool acceptSetDesktopSize = true) {
        std::vector<std::string> args = {
            "Xvnc",       ":" + std::to_string(display),
            "-rfbport",   std::to_string(port),
            "-localhost", "-geometry",
            "640x480",    "-depth",
            "24",         acceptSetDesktopSize ? "-AcceptSetDesktopSize=1" : "-AcceptSetDesktopSize=0"};
        args.insert(args.end(), extra.begin(), extra.end());
        spawn(args);
        return pump([&] { return portOpen(); }, 10s);
    }
};
}  // namespace

TEST_F(VncWorker, RealXvncVncAuthFramesAndInput) {
    if (access("/usr/bin/Xvnc", X_OK) != 0)
        GTEST_SKIP() << "Xvnc not installed";
    Xvnc x;
    ASSERT_TRUE(x.start({"-SecurityTypes", "VncAuth", "-PasswordFile", x.passwordFile("tiger42x")}));
    const std::string typed = (x.dir / "typed.txt").string();
    x.spawn({"xterm", "-bg", "#336699", "-fg", "#f0f0f0", "-geometry", "90x30+0+0", "-e", "sh", "-c",
             "read line; printf '%s' \"$line\" > '" + typed + "'; sleep 60"});
    FakeCore core;  // production transport: fd rings + one-shot credential
    core.extraArgs = {"--fd-rings", "--forbid-inline-credentials"};
    core.password = "tiger42x";
    core.launch();
    auto m = core.makeConnect(x.port);
    core.send(m);
    ASSERT_TRUE(pump([&] { return core.settled(); }));
    ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
    ASSERT_NE(core.find([](const auto& e) { return e.has_authentication_requested(); }), nullptr);
    ASSERT_TRUE(pump([&] { return core.surface() != nullptr; }));
    EXPECT_EQ(core.surface()->width(), 640u);
    EXPECT_TRUE(core.surface()->ring_fd_attached());
    auto reader = core.openRing(*core.surface());
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    ASSERT_TRUE(pump([&] { return ringCount(*reader, 0xFF336699u) > 50000; }, 15s)) << ringCount(*reader, 0xFF336699u);
    std::printf("[vnc-worker/xvnc] ring %ux%u pixels of #336699 = %zu\n", core.surface()->width(),
                core.surface()->height(), ringCount(*reader, 0xFF336699u));
    const std::string disp = "DISPLAY=:" + std::to_string(x.display) + " ";
    core.pointer(123, 77, 0);
    ASSERT_TRUE(pump(
        [&] { return sh(disp + "xdotool getmouselocation 2>/dev/null").find("x:123 y:77") != std::string::npos; }));
    const std::pair<std::uint32_t, char> keys[] = {{0x1A, 'w'}, {0x10, 'm'}, {0x1E, '1'}};  // HID usages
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
        return line == "wm1";
    })) << sh("cat '" + typed + "' 2>&1");
    // resize through the real server
    ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->video().dynamic_resolution(); }));
    pb::CoreToWorker r;
    r.mutable_request_resolution()->mutable_display()->set_width(800);
    r.mutable_request_resolution()->mutable_display()->set_height(600);
    core.send(r);
    ASSERT_TRUE(pump([&] { return core.surface()->width() == 800 && core.surface()->height() == 600; }));
    EXPECT_NE(sh(disp + "xdpyinfo 2>/dev/null | grep dimensions").find("800x600"), std::string::npos);
    ASSERT_TRUE(pump([&] { return !core.displayResults().empty(); }))
        << "real Xvnc resized but no DisplayRequestResult";
    EXPECT_TRUE(core.displayResults()[0].applied());
    EXPECT_FALSE(core.displayResults()[0].has_error());
    EXPECT_EQ(core.displayResults()[0].width(), 800u);
    EXPECT_EQ(core.displayResults()[0].height(), 600u);
    EXPECT_EQ(core.surface()->generation(), 2u);  // a new ring generation for the new size
    EXPECT_EQ(core.displayResults().size(), 1u);
    auto resized = core.openRing(*core.surface());  // the resized desktop arrives through a new descriptor
    ASSERT_TRUE(resized.has_value()) << resized.error().message;
    ASSERT_TRUE(pump([&] { return ringCount(*resized, 0xFF336699u) > 50000; }, 15s))
        << ringCount(*resized, 0xFF336699u);
    core.conn->close();
    ASSERT_TRUE(pump([&] { return core.proc.state() == QProcess::NotRunning; }, 8s));
}

TEST_F(VncWorker, RealXvncResizeAppliedThenRefusedByServerPolicy) {
    if (access("/usr/bin/Xvnc", X_OK) != 0)
        GTEST_SKIP() << "Xvnc not installed";
    {
        Xvnc x;  // RandR-backed SetDesktopSize: applied, new size, new ring generation, twice in a row
        ASSERT_TRUE(x.start({"-SecurityTypes", "None"}));
        FakeCore core;
        core.launch();
        if (HasFatalFailure())
            return;
        auto m = core.makeConnect(x.port);
        (*m.mutable_connect()->mutable_protocol_options())["vnc.allow_none"] = "true";
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
        ASSERT_TRUE(pump([&] { return core.surface() && core.caps() && core.caps()->video().dynamic_resolution(); }));
        const std::string disp = "DISPLAY=:" + std::to_string(x.display) + " ";
        std::uint64_t generation = core.surface()->generation();
        for (auto [w, h] : {std::pair<std::uint32_t, std::uint32_t>{1024, 768}, {800, 600}}) {
            const auto r = core.resolve(w, h, 15s);
            ASSERT_TRUE(r.has_value()) << "no DisplayRequestResult from a real Xvnc resize to " << w << "x" << h;
            EXPECT_TRUE(r->applied()) << r->error().message();
            EXPECT_FALSE(r->has_error());
            EXPECT_EQ(r->width(), w);
            EXPECT_EQ(r->height(), h);
            EXPECT_EQ(core.surface()->width(), w);  // announced before the result
            EXPECT_EQ(core.surface()->height(), h);
            EXPECT_EQ(core.surface()->generation(), generation + 1);
            generation = core.surface()->generation();
            EXPECT_TRUE(core.surface()->ring_fd_attached());
            EXPECT_NE(
                sh(disp + "xdpyinfo 2>/dev/null | grep dimensions").find(std::to_string(w) + "x" + std::to_string(h)),
                std::string::npos);
            auto ring = core.openRing(*core.surface());
            ASSERT_TRUE(ring.has_value()) << ring.error().message;
            EXPECT_EQ(ring->geometry().width, w);
        }
        pump([] { return false; }, 300ms);
        EXPECT_EQ(core.displayResults().size(), 2u);
    }
    {
        Xvnc x;  // the administrator forbids client resizes: a failure result, never silence
        ASSERT_TRUE(x.start({"-SecurityTypes", "None"}, false));
        FakeCore core;
        core.launch();
        if (HasFatalFailure())
            return;
        auto m = core.makeConnect(x.port);
        (*m.mutable_connect()->mutable_protocol_options())["vnc.allow_none"] = "true";
        core.send(m);
        ASSERT_TRUE(pump([&] { return core.settled(); }));
        ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
        ASSERT_TRUE(
            pump([&] { return core.surface() && core.find([](const auto& e) { return e.has_frame_ready(); }); }));
        // Xvnc keeps advertising ExtendedDesktopSize and refuses the request with status 1 (prohibited).
        ASSERT_TRUE(pump([&] { return core.caps() && core.caps()->video().dynamic_resolution(); }));
        const auto r = core.resolve(800, 600, 15s);
        ASSERT_TRUE(r.has_value()) << "silence after a resize request the server does not accept";
        EXPECT_FALSE(r->applied());
        EXPECT_EQ(r->error().code(), pb::ERROR_CODE_PERMISSION_DENIED) << r->error().message();
        EXPECT_EQ(r->width(), 640u);
        EXPECT_EQ(r->height(), 480u);
        const std::string disp = "DISPLAY=:" + std::to_string(x.display) + " ";
        EXPECT_NE(sh(disp + "xdpyinfo 2>/dev/null | grep dimensions").find("640x480"), std::string::npos);
        EXPECT_EQ(core.surface()->generation(), 1u);
        EXPECT_EQ(core.state(pb::WORKER_CONNECTION_STATE_FAILED), nullptr);
        pump([] { return false; }, 300ms);
        EXPECT_EQ(core.displayResults().size(), 1u);
    }
}

TEST_F(VncWorker, RealXvncX509TofuThenPinMismatchFailsClosed) {
    if (access("/usr/bin/Xvnc", X_OK) != 0)
        GTEST_SKIP() << "Xvnc not installed";
    Xvnc x;
    const std::string cert = (x.dir / "cert.pem").string(), key = (x.dir / "key.pem").string();
    sh("openssl req -x509 -newkey rsa:2048 -nodes -keyout '" + key + "' -out '" + cert +
       "' -subj /CN=localhost -days 2 2>&1");
    ASSERT_TRUE(fs::exists(cert));
    if (!x.start({"-SecurityTypes", "X509Vnc", "-X509Cert", cert, "-X509Key", key, "-PasswordFile",
                  x.passwordFile("tiger42x")}))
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
        ASSERT_TRUE(pump(
            [&] { return core.caps() != nullptr && core.find([](const auto& e) { return e.has_frame_ready(); }); }));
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

// ---------------------------------------------------------------- macOS Screen Sharing (agentless Mac, ADR 0011)
namespace {
rfb::testing::SyntheticServerOptions syntheticMac() {
    rfb::testing::SyntheticServerOptions o;
    o.version = "RFB 003.889\n";
    o.securityTypes = {30, 33, 36, 35};
    o.appleUsername = "alice";
    o.password = "mac account pw";
    o.enabledEncodings = {0, 5, 16};
    o.extendedDesktopSize = false;
    o.extendedClipboard = false;
    return o;
}
}  // namespace

TEST_F(VncWorker, MacScreenSharingLoginWithProfileUsername) {
    auto opt = syntheticMac();
    opt.sendExtensionMessages = true;
    rfb::testing::SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    FakeCore core;
    core.password = "mac account pw";
    core.launch();
    if (HasFatalFailure())
        return;
    auto connect = core.makeConnect(server.port());
    connect.mutable_connect()->set_username("alice");  // the profile's account name (core: Connect.username)
    core.send(connect);
    ASSERT_TRUE(pump([&] { return core.settled(); }));
    ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr) << core.events.back().ShortDebugString();
    const auto* auth = core.find([](const auto& e) { return e.has_authentication_requested(); });
    ASSERT_NE(auth, nullptr);
    EXPECT_EQ(auth->authentication_requested().kind(),
              pb::CREDENTIAL_KIND_PASSWORD);  // account password, not a VNC password
    EXPECT_EQ(auth->authentication_requested().username_hint(), "alice");
    const auto attempts = server.authAttempts();
    ASSERT_EQ(attempts.size(), 1u);
    EXPECT_EQ(attempts[0].securityType, 30);
    EXPECT_EQ(attempts[0].username, "alice");
    EXPECT_TRUE(attempts[0].ok);
    ASSERT_NE(core.caps(), nullptr);
    EXPECT_FALSE(core.caps()->identity().encrypted_transport());  // the session itself is not encrypted
    // The worker never logs the password.
    EXPECT_EQ(core.workerLog.indexOf("mac account pw"), -1);
    // Keys reach the Mac: Command (Super_L) + c.
    core.key(0xE3, 0, true);
    core.key(0x06, 'c', true);
    core.key(0x06, 'c', false);
    core.key(0xE3, 0, false);
    ASSERT_TRUE(pump([&] {
        int keys = 0;
        for (const auto& e : server.events())
            keys += e.kind == rfb::testing::InputEvent::Kind::Key;
        return keys >= 4;
    }));
    std::vector<std::pair<std::uint32_t, bool>> keys;
    for (const auto& e : server.events())
        if (e.kind == rfb::testing::InputEvent::Kind::Key)
            keys.emplace_back(e.keysym, e.down);
    EXPECT_EQ(keys, (std::vector<std::pair<std::uint32_t, bool>>{
                        {0xFFEB, true}, {'c', true}, {'c', false}, {0xFFEB, false}}));
    server.stop();
}

TEST_F(VncWorker, MacCredentialUsernameWinsAndWrongPasswordFails) {
    rfb::testing::SyntheticServer server(syntheticMac());
    ASSERT_TRUE(server.start());
    FakeCore core;
    core.username = "alice";  // the stored credential's username
    core.password = "not it";
    core.launch();
    if (HasFatalFailure())
        return;
    auto connect = core.makeConnect(server.port());
    connect.mutable_connect()->set_username("someone-else");
    core.send(connect);
    ASSERT_TRUE(pump([&] { return core.settled(); }));
    const auto* failed = core.state(pb::WORKER_CONNECTION_STATE_FAILED);
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->detail(), "authentication_failed");
    ASSERT_EQ(server.authAttempts().size(), 1u);
    EXPECT_EQ(server.authAttempts()[0].username, "alice");
    server.stop();
}

TEST_F(VncWorker, MacWithoutUsernameFailsBeforeSendingAnything) {
    rfb::testing::SyntheticServer server(syntheticMac());
    ASSERT_TRUE(server.start());
    FakeCore core;
    core.password = "mac account pw";
    core.launch();
    if (HasFatalFailure())
        return;
    auto connect = core.makeConnect(server.port());  // no username anywhere
    core.send(connect);
    ASSERT_TRUE(pump([&] { return core.settled(); }));
    const auto* failed = core.state(pb::WORKER_CONNECTION_STATE_FAILED);
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->detail(), "authentication_cancelled");
    EXPECT_NE(failed->error().message().find("account name"), std::string::npos);
    EXPECT_TRUE(server.authAttempts().empty());
    server.stop();
}

TEST_F(VncWorker, MacApprovalWaitIsReported) {
    auto opt = syntheticMac();
    opt.serverInitDelayMs = 4000;  // longer than the worker's 3 s notice
    rfb::testing::SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    FakeCore core;
    core.password = "mac account pw";
    core.launch();
    if (HasFatalFailure())
        return;
    auto connect = core.makeConnect(server.port());
    connect.mutable_connect()->set_username("alice");
    core.send(connect);
    ASSERT_TRUE(pump([&] { return core.settled(); }, 15s));
    ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
    const auto* waiting = core.find([](const pb::WorkerToCore& m) {
        return m.has_connection_state_changed() &&
               m.connection_state_changed().detail().rfind("waiting_for_remote_approval", 0) == 0;
    });
    ASSERT_NE(waiting, nullptr);
    EXPECT_EQ(waiting->connection_state_changed().state(), pb::WORKER_CONNECTION_STATE_AUTHENTICATING);
    server.stop();
}

TEST_F(VncWorker, MacAppleAuthOffUsesVncPassword) {
    auto opt = syntheticMac();
    opt.securityTypes = {30, 2};  // "VNC viewers may control screen with password" also on
    opt.vncAuth = true;
    opt.password = "vncpw";
    rfb::testing::SyntheticServer server(opt);
    ASSERT_TRUE(server.start());
    FakeCore core;
    core.password = "vncpw";
    core.launch();
    if (HasFatalFailure())
        return;
    auto connect = core.makeConnect(server.port());
    (*connect.mutable_connect()->mutable_protocol_options())["vnc.apple_auth"] = "off";
    core.send(connect);
    ASSERT_TRUE(pump([&] { return core.settled(); }));
    ASSERT_NE(core.state(pb::WORKER_CONNECTION_STATE_CONNECTED), nullptr);
    const auto* auth = core.find([](const auto& e) { return e.has_authentication_requested(); });
    ASSERT_NE(auth, nullptr);
    EXPECT_EQ(auth->authentication_requested().kind(), pb::CREDENTIAL_KIND_VNC_PASSWORD);
    EXPECT_TRUE(server.authAttempts().empty());
    server.stop();
}
