// ADR 0013: the RemoteWM native stream as a connection type, end to end with the REAL programs:
// remotewm-core (in process) -> remotewm-companion (scope `stream`, start_stream keyed from the TLS exporter) ->
// remotewm-stream-host on a private Xvfb desktop -> remotewm-stream-worker -> sealed-memfd ring -> this test (a shell).
// Plus the automatic fallback to the profile's transport (here the mock worker) when the stream cannot start.
// Skips when a program is missing (configure libs/stream + workers/stream + tools/stream-host, remotewm-stream image).
#include <QFile>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>

#include "core_fixture.h"

using namespace remotewm_core_test;

namespace {

QString binDir() {
    return QCoreApplication::applicationDirPath();
}
bool haveProgram(const char* name) {
    return !QStandardPaths::findExecutable(QString::fromLatin1(name)).isEmpty();
}
quint16 freeTcpPort() {
    QTcpServer s;
    s.listen(QHostAddress::LocalHost, 0);
    return s.serverPort();
}
bool portOpen(quint16 port) {
    QTcpSocket s;
    s.connectToHost(QHostAddress::LocalHost, port);
    return s.waitForConnected(300);
}
std::string uuid(const std::string& bytes) {
    return Uuid::fromBytes(bytes)->toString();
}

class StreamTest : public CoreTest {
protected:
    void TearDown() override {
        stopCompanion();
        for (auto* p : {&xterm_, &xvfb_})
            if (p->state() != QProcess::NotRunning) {
                p->terminate();
                if (!p->waitForFinished(3000))
                    p->kill();
                p->waitForFinished(2000);
            }
        CoreTest::TearDown();
    }
    static bool prerequisites(std::string* missing) {
        for (const char* f : {"/remotewm-companion", "/remotewm-stream-host", "/remotewm-stream-worker"})
            if (!QFile::exists(binDir() + f))
                return *missing = std::string(f) + " not built", false;
        for (const char* p : {"Xvfb", "xterm"})
            if (!haveProgram(p))
                return *missing = std::string(p) + " not installed", false;
        return true;
    }
    // Private X server with a red xterm in the top-left corner (something to recognise in the ring).
    bool startDesktop() {
        xvfb_.setStandardErrorFile(QProcess::nullDevice());
        xvfb_.start("Xvfb", {"-displayfd", "1", "-screen", "0", "1024x768x24", "-nolisten", "tcp"});
        if (!xvfb_.waitForStarted(5000))
            return false;
        QByteArray line;
        if (!waitFor(
                [&] {
                    line += xvfb_.readAllStandardOutput();
                    return line.contains('\n');
                },
                15000))
            return false;
        display_ = ":" + QString::fromLatin1(line.trimmed());
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("DISPLAY", display_);
        xterm_.setProcessEnvironment(env);
        xterm_.setStandardOutputFile(QProcess::nullDevice());
        xterm_.setStandardErrorFile(QProcess::nullDevice());
        xterm_.start("xterm", {"-bg", "#ff0000", "-fg", "#ffffff", "-geometry", "60x15+0+0", "-e", "cat"});
        pump(800);
        return xterm_.waitForStarted(5000);
    }
    static std::pair<int, std::string> run(const QString& program, const QStringList& args,
                                           const QByteArray& input = {}) {
        QProcess p;
        p.start(program, args);
        if (!p.waitForStarted(5000))
            return {-1, {}};
        if (!input.isEmpty())
            p.write(input);
        p.closeWriteChannel();
        waitFor([&] { return p.state() == QProcess::NotRunning; }, 30000);
        if (p.state() != QProcess::NotRunning) {
            p.kill();
            p.waitForFinished(2000);
            return {-2, {}};
        }
        return {p.exitCode(), (p.readAllStandardOutput() + p.readAllStandardError()).toStdString()};
    }
    void startCompanion(bool streamEnabled) {
        if (port_ == 0)
            port_ = freeTcpPort();
        config_ = tmp_.path() + "/companion.json";
        state_ = tmp_.path() + "/companion-state";
        std::ofstream(config_.toStdString())
            << R"({"name":"stream-companion","listen_address":"127.0.0.1","port":)" << port_
            << R"(,"stream":{"enabled":)" << (streamEnabled ? "true" : "false") << R"(,"display":")"
            << display_.toStdString() << R"("}})";
        companion_ = std::make_unique<QProcess>();
        companion_->setProcessChannelMode(QProcess::ForwardedErrorChannel);
        companion_->start(binDir() + "/remotewm-companion", {"run", "--config", config_, "--state-dir", state_});
        ASSERT_TRUE(companion_->waitForStarted(5000));
        ASSERT_TRUE(waitFor([&] { return portOpen(port_); }, 10000)) << "companion did not start listening";
    }
    void stopCompanion() {
        if (!companion_)
            return;
        companion_->terminate();
        if (!companion_->waitForFinished(8000))
            companion_->kill();
        companion_->waitForFinished(2000);
        companion_.reset();
    }
    std::string enrol(const QString& scopes) {
        auto [rc, out] = run(binDir() + "/remotewm-companion",
                             {"enrol-code", "--scopes", scopes, "--config", config_, "--state-dir", state_});
        EXPECT_EQ(rc, 0) << out;
        const auto m = QRegularExpression(R"(valid \d+ s\): (\S+))").match(QString::fromStdString(out));
        EXPECT_TRUE(m.hasMatch()) << out;
        v1::ClientToCore req;
        auto* en = req.mutable_relay_enrol();
        en->set_name("stream-host");
        en->set_address("127.0.0.1:" + std::to_string(port_));
        en->mutable_code()->set_secret(m.captured(1).toStdString());
        en->mutable_code()->set_sensitive(true);
        auto r = client_->request(req, 20000);
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        return r.relay_enrol().relay().id();
    }
    // Endpoint whose own profile is the mock worker (the fallback transport), associated with the companion.
    v1::Endpoint streamEndpoint(const std::string& relay) {
        auto ep = addEndpoint("stream-ep", {});
        ep.set_companion_id(relay);
        v1::ClientToCore up;
        *up.mutable_upsert_endpoint()->mutable_endpoint() = ep;
        EXPECT_EQ(client_->request(up).error().code(), v1::ERROR_CODE_OK);
        return ep;
    }
    v1::EndpointStatus endpointStatus(const v1::Endpoint& ep) {
        v1::ClientToCore req;
        req.mutable_list_endpoints();
        for (const auto& e : client_->request(req).list_endpoints().endpoints())
            if (e.id() == ep.id())
                return e.status();
        return {};
    }
    std::optional<v1::SurfaceInfo> surfaceOf(const std::string& sid) {
        std::optional<v1::SurfaceInfo> out;
        waitFor(
            [&] {
                for (const auto& ev : client_->events())
                    if (ev.has_surface_changed() && !ev.surface_changed().removed() &&
                        ev.surface_changed().surface().session_id() == sid)
                        out = ev.surface_changed().surface();
                return out.has_value();
            },
            10000);
        return out;
    }

    QProcess xvfb_, xterm_;
    QString display_;
    quint16 port_ = 0;
    QString config_, state_;
    std::unique_ptr<QProcess> companion_;
};

TEST_F(StreamTest, DesktopThroughNativeStreamKeyedByCompanionThenFallbackToProfile) {
    std::string missing;
    if (!prerequisites(&missing))
        GTEST_SKIP() << missing;
    ASSERT_TRUE(startDesktop());
    ASSERT_EQ(client_->request(subscribeRequest(true, true)).error().code(), v1::ERROR_CODE_OK);
    startCompanion(true);
    if (HasFatalFailure())
        return;
    const std::string relay = enrol("health,stream");
    ASSERT_EQ(relay.size(), 16u);
    auto ep = streamEndpoint(relay);
    {
        const auto st = endpointStatus(ep);
        EXPECT_TRUE(st.stream_available());
        EXPECT_EQ(st.tier(), "remotewm_host");
    }

    // 1. The stream: companion arms a session, the worker proves the exporter-derived secret, frames arrive.
    const std::string sid = connect(ep);
    ASSERT_TRUE(waitEndpointState(ep, v1::SESSION_STATE_CONNECTED_BACKGROUND, 20000))
        << endpointStatus(ep).display_transport_detail() << " / "
        << (sessionOf(ep) ? sessionOf(ep)->last_error().message() : "");
    auto st = endpointStatus(ep);
    EXPECT_EQ(st.display_transport(), "remotewm_stream") << st.display_transport_detail();
    EXPECT_EQ(st.stream_state(), "connected");
    EXPECT_NE(st.display_transport_detail().find("x11-xdamage-xshm"), std::string::npos)
        << st.display_transport_detail();
    EXPECT_GE(client_->counter("stream_secrets_delivered"), 1);
    EXPECT_EQ(client_->counter("stream_fallbacks"), 0);

    auto surface = surfaceOf(sid);
    ASSERT_TRUE(surface.has_value());
    EXPECT_EQ(surface->shm().width(), 1024u);
    EXPECT_EQ(surface->shm().height(), 768u);
    auto reader = client_->openRing(*surface);
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    // The red xterm is in the top-left corner of the streamed desktop (lossless tiles: exact colour).
    bool red = false;
    std::uint64_t seq = 0;
    waitFor(
        [&] {
            auto f = reader->acquireLatest(frame::AcquireMode::AllowRepeat);
            if (!f)
                return false;
            const auto* px = reinterpret_cast<const std::uint8_t*>(f->pixels.data()) + 40 * f->stride + 40 * 4;  // BGRX
            red = px[2] == 0xff && px[1] == 0 && px[0] == 0;
            seq = f->sequence;
            reader->release();
            return red;
        },
        10000);
    EXPECT_TRUE(red) << "streamed pixels do not show the red xterm";

    // Input travels back over the stream: the pointer moves over the xterm (no window manager: focus follows the
    // pointer), and typing into it changes the picture (new frames).
    focus(sid);
    {
        v1::ClientToCore req;
        auto* p = req.mutable_input()->mutable_pointer();
        p->set_session_id(sid);
        p->set_x(60);
        p->set_y(60);
        client_->fire(req);
    }
    pump(200);
    for (int i = 0; i < 6; ++i) {
        sendKey(sid, true);
        sendKey(sid, false);
    }
    EXPECT_TRUE(waitFor(
        [&] {
            auto f = reader->acquireLatest(frame::AcquireMode::NewOnly);
            const bool newer = f && f->sequence > seq;
            if (f)
                reader->release();
            return newer;
        },
        8000))
        << "no new frame after typing";
    // Every published frame reached core as a FrameReady (a full-screen tile frame has hundreds of tiles: the worker
    // coalesces them to the 64 rectangles a FrameReady may carry).
    EXPECT_GE(client_->counter("frames_relayed"), 2);

    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE, 10000));
    // The sender serves one session: once its client is gone it ends by itself (session mode, ~6 s of silence).
    EXPECT_TRUE(waitFor([&] { return std::system("pgrep -x remotewm-stream-host >/dev/null 2>&1") != 0; }, 12000))
        << "remotewm-stream-host still running after its client left";

    // 2. Fallback: the companion still grants `stream` but its stream is switched off -> start_stream answers
    //    Unsupported -> core uses the profile's own transport (mock worker) for this connection, no user action.
    stopCompanion();
    startCompanion(false);
    if (HasFatalFailure())
        return;
    const std::string sid2 = connect(ep);
    ASSERT_TRUE(waitFor(
        [&] {
            auto s = sessionOf(ep);
            return s && (s->state() == v1::SESSION_STATE_CONNECTED_BACKGROUND ||
                         s->state() == v1::SESSION_STATE_CONNECTED_FOCUSED);
        },
        20000))
        << endpointStatus(ep).display_transport() << " / " << endpointStatus(ep).display_transport_detail() << " / "
        << (sessionOf(ep) ? v1::SessionState_Name(sessionOf(ep)->state()) + " " + sessionOf(ep)->last_error().message()
                          : "");
    st = endpointStatus(ep);
    EXPECT_EQ(st.display_transport(), "mock") << st.display_transport_detail();
    EXPECT_EQ(st.stream_state(), "fallback");
    EXPECT_NE(st.display_transport_detail().find("companion"), std::string::npos) << st.display_transport_detail();
    EXPECT_GE(client_->counter("stream_fallbacks"), 1);
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid2, v1::SESSION_STATE_OFFLINE, 10000));
}

// ADR 0014: a stream that was up and then lost its endpoint (a tier-1 host rebooting: companion and sender gone, then
// back) keeps reconnecting through the stream with the ordinary policy instead of falling back to the profile's
// transport, so that the host's sign-in screen shows up in the stream once it is back.
TEST_F(StreamTest, StreamThatWasUpRetriesThroughTheStreamWhileTheHostReboots) {
    std::string missing;
    if (!prerequisites(&missing))
        GTEST_SKIP() << missing;
    ASSERT_TRUE(startDesktop());
    ASSERT_EQ(client_->request(subscribeRequest(true, true)).error().code(), v1::ERROR_CODE_OK);
    startCompanion(true);
    if (HasFatalFailure())
        return;
    auto ep = streamEndpoint(enrol("health,stream"));
    connect(ep);
    ASSERT_TRUE(waitEndpointState(ep, v1::SESSION_STATE_CONNECTED_BACKGROUND, 20000))
        << endpointStatus(ep).display_transport_detail();
    ASSERT_EQ(endpointStatus(ep).stream_state(), "connected");

    // "Reboot": the companion and its sender go away; the worker notices the silent sender and core reconnects.
    stopCompanion();
    [[maybe_unused]] const int killed = std::system("pkill -x remotewm-stream-host >/dev/null 2>&1");
    ASSERT_TRUE(waitFor([&] { return client_->counter("stream_retries") >= 1; }, 30000))
        << endpointStatus(ep).stream_state() << " / " << endpointStatus(ep).display_transport_detail();
    EXPECT_EQ(client_->counter("stream_fallbacks"), 0) << "fell back to the profile's transport during the reboot";
    EXPECT_EQ(sessionOf(ep)->state(), v1::SESSION_STATE_RECONNECTING);

    // Back up: the next attempt goes through the stream again.
    startCompanion(true);
    if (HasFatalFailure())
        return;
    ASSERT_TRUE(waitFor(
        [&] {
            const auto st = endpointStatus(ep);
            return st.display_transport() == "remotewm_stream" && st.stream_state() == "connected";
        },
        60000))
        << endpointStatus(ep).stream_state() << " / " << endpointStatus(ep).display_transport_detail();
    EXPECT_EQ(client_->counter("stream_fallbacks"), 0);
    // Exactly one surface: the new worker's (a stale one from before the reboot would be shown instead of it).
    EXPECT_TRUE(waitFor([&] { return sessionOf(ep) && sessionOf(ep)->surfaces_size() == 1; }, 10000))
        << (sessionOf(ep) ? sessionOf(ep)->surfaces_size() : -1);
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(), v1::ERROR_CODE_OK);
}

TEST_F(StreamTest, StreamOffInTheProfileAndNoCompanionKeepTheProfileTransport) {
    std::string missing;
    if (!prerequisites(&missing))
        GTEST_SKIP() << missing;
    // No companion: nothing to stream from.
    auto plain = addEndpoint("plain", {});
    EXPECT_FALSE(endpointStatus(plain).stream_available());
    ASSERT_TRUE(startDesktop());
    startCompanion(true);
    if (HasFatalFailure())
        return;
    const std::string relay = enrol("health,stream");
    auto ep = addEndpoint("stream-off", {{"stream", "off"}});
    ep.set_companion_id(relay);
    v1::ClientToCore up;
    *up.mutable_upsert_endpoint()->mutable_endpoint() = ep;
    ASSERT_EQ(client_->request(up).error().code(), v1::ERROR_CODE_OK);
    EXPECT_FALSE(endpointStatus(ep).stream_available());
    const std::string sid = connect(ep);
    ASSERT_TRUE(waitEndpointState(ep, v1::SESSION_STATE_CONNECTED_BACKGROUND, 15000));
    EXPECT_EQ(endpointStatus(ep).display_transport(), "mock");
    EXPECT_EQ(client_->counter("stream_attempts"), 0);
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE, 10000));
}

// A companion that does not grant `stream` (enrolled before the scope existed / without it): no stream attempt.
TEST_F(StreamTest, CompanionWithoutStreamScopeIsNotAStreamEndpoint) {
    std::string missing;
    if (!prerequisites(&missing))
        GTEST_SKIP() << missing;
    ASSERT_TRUE(startDesktop());
    startCompanion(true);
    if (HasFatalFailure())
        return;
    auto ep = streamEndpoint(enrol("health"));
    const auto st = endpointStatus(ep);
    EXPECT_FALSE(st.stream_available());
    const std::string sid = connect(ep);
    ASSERT_TRUE(waitEndpointState(ep, v1::SESSION_STATE_CONNECTED_BACKGROUND, 15000));
    EXPECT_EQ(endpointStatus(ep).display_transport(), "mock");
    EXPECT_EQ(client_->counter("stream_attempts"), 0);
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE, 10000));
}

}  // namespace
