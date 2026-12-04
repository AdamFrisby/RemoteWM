// fd transport on the core side (security review 2026-12-05 findings 3 and 4): sealed-memfd
// rings relayed to the ring reader, late subscribers, legacy peers, descriptor accounting, and
// one-shot credential delivery. Each test pins the worker mode itself (RWS_MOCK_WORKER_FLAGS).
#include "core_fixture.h"

using namespace rws_core_test;

namespace {

class TransportTest : public CoreTest {
protected:
    static void workerMode(bool legacy) {
        if (legacy) qputenv("RWS_MOCK_WORKER_FLAGS", "--legacy-rings --legacy-credentials");
        else qunsetenv("RWS_MOCK_WORKER_FLAGS");
    }
    std::unique_ptr<ApiClient> extraClient(bool fdRings, v1::ClientKind kind = v1::CLIENT_KIND_SHELL) {
        auto c = std::make_unique<ApiClient>(core_->socketPath());
        EXPECT_TRUE(c->connectAndHello(kind));
        EXPECT_EQ(c->request(subscribeRequest(true, fdRings)).error().code(), v1::ERROR_CODE_OK);
        return c;
    }
    static bool readsFrames(frame::FrameRingReader& reader) {
        return waitFor([&] {
            auto v = reader.acquireLatest(frame::AcquireMode::AllowRepeat);
            if (v) reader.release();
            return v.has_value();
        });
    }
    static std::optional<v1::StateEvent> surfaceEvent(ApiClient& c, const std::string& sid, bool removed, std::size_t from = 0,
                                                      int timeoutMs = 8000) {
        return c.waitEvent(
            [&](const v1::StateEvent& e) {
                return e.has_surface_changed() && e.surface_changed().removed() == removed &&
                       e.surface_changed().surface().session_id() == sid;
            },
            from, timeoutMs);
    }
};

TEST_F(TransportTest, RingDescriptorReachesReaderLateSubscriberAndLegacyShellSeesNothing) {
    workerMode(false);
    ASSERT_EQ(client_->request(subscribeRequest(true, true)).error().code(), v1::ERROR_CODE_OK);
    auto ep = addEndpoint("fd-alpha", {});
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    auto ev = surfaceEvent(*client_, sid, false);
    ASSERT_TRUE(ev.has_value());
    const auto surface = ev->surface_changed().surface();
    EXPECT_TRUE(surface.shm().ring_fd_attached());
    EXPECT_TRUE(surface.shm().shm_name().empty());
    ASSERT_TRUE(client_->hasRingFd(surface.surface_id()));
    auto reader = client_->openRing(surface);
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    EXPECT_TRUE(readsFrames(*reader));
    // Nothing is published under a name.
    for (const auto& entry : fs::directory_iterator("/dev/shm"))
        EXPECT_EQ(entry.path().filename().string().find(SessionId{*Uuid::fromBytes(sid)}.toString()), std::string::npos);

    // The session copy (snapshot / session_changed / ListSessions) never claims a descriptor.
    auto listed = client_->session(sid);
    ASSERT_EQ(listed->surfaces_size(), 1);
    EXPECT_FALSE(listed->surfaces(0).shm().ring_fd_attached());

    // A legacy shell is only served named-shm surfaces: this fd-only surface is withheld.
    auto legacy = extraClient(false);
    pump(300);
    EXPECT_FALSE(surfaceEvent(*legacy, sid, false, 0, 300).has_value());
    EXPECT_EQ(legacy->fdsSeen(), 0u);
    // ...while a non-shell watcher still learns about the surface, without a descriptor.
    auto cli = extraClient(false, v1::CLIENT_KIND_CLI);
    const std::size_t cliMark = cli->events().size();

    // Late fd-capable subscriber: snapshot first, then one surface_changed + descriptor per
    // live surface. Rings are single-reader: the latest subscriber wins and the previous
    // reader is told its surface is gone.
    const std::size_t mark = client_->events().size();
    auto late = extraClient(true);
    ASSERT_FALSE(late->events().empty());
    EXPECT_TRUE(late->events().front().has_snapshot());
    auto lateEv = surfaceEvent(*late, sid, false);
    ASSERT_TRUE(lateEv.has_value());
    EXPECT_TRUE(lateEv->surface_changed().surface().shm().ring_fd_attached());
    EXPECT_EQ(late->ringFdCount(), 1u);
    {
        auto lateReader = late->openRing(lateEv->surface_changed().surface());
        ASSERT_TRUE(lateReader.has_value()) << lateReader.error().message;
        EXPECT_TRUE(readsFrames(*lateReader));
    }
    EXPECT_TRUE(surfaceEvent(*client_, sid, true, mark).has_value()) << "previous ring reader must be told";
    EXPECT_GE(client_->counter("ring_reader_takeovers"), 1);

    // Worker restart: only the current reader receives the new ring.
    const std::size_t lateMark = late->events().size(), firstMark = client_->events().size();
    ASSERT_EQ(::kill(static_cast<pid_t>(client_->session(sid)->worker_pid()), SIGKILL), 0);
    ASSERT_TRUE(surfaceEvent(*late, sid, true, lateMark).has_value());
    auto fresh = surfaceEvent(*late, sid, false, lateMark, 15000);
    ASSERT_TRUE(fresh.has_value());
    EXPECT_TRUE(fresh->surface_changed().surface().shm().ring_fd_attached());
    EXPECT_FALSE(surfaceEvent(*client_, sid, false, firstMark, 300).has_value());
    EXPECT_GE(client_->counter("surfaces_withheld_from_legacy_shell"), 1) << "withholding from a legacy shell is logged";
    EXPECT_TRUE(surfaceEvent(*cli, sid, false, cliMark, 3000).has_value()) << "CLI watchers get the descriptor-less event";
    EXPECT_EQ(cli->fdsSeen(), 0u);

    // The reader leaves: the remaining fd-capable subscriber takes over and gets descriptors again.
    const std::size_t mark2 = client_->events().size();
    late.reset();
    auto back = surfaceEvent(*client_, sid, false, mark2);
    ASSERT_TRUE(back.has_value());
    EXPECT_TRUE(back->surface_changed().surface().shm().ring_fd_attached());
    auto again = client_->openRing(back->surface_changed().surface());
    ASSERT_TRUE(again.has_value()) << again.error().message;
    EXPECT_TRUE(readsFrames(*again));
}

TEST_F(TransportTest, LegacyWorkerNamedRingStillServedToEveryClient) {
    workerMode(true);
    ASSERT_EQ(client_->request(subscribeRequest(true, true)).error().code(), v1::ERROR_CODE_OK);
    auto legacyShell = extraClient(false);
    auto ep = addEndpoint("named-alpha", {});
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    for (ApiClient* c : {client_.get(), legacyShell.get()}) {
        auto ev = surfaceEvent(*c, sid, false);
        ASSERT_TRUE(ev.has_value());
        const auto& shm = ev->surface_changed().surface().shm();
        EXPECT_FALSE(shm.ring_fd_attached());
        EXPECT_FALSE(shm.shm_name().empty());
        auto reader = frame::FrameRingReader::open(shm.shm_name());
        ASSERT_TRUE(reader.has_value()) << reader.error().message;
    }
    EXPECT_EQ(client_->fdsSeen(), 0u);
    workerMode(false);
}

TEST_F(TransportTest, DescriptorsAreReleasedOnDestroyDisconnectAndWorkerDeath) {
    workerMode(false);
    ASSERT_EQ(client_->request(subscribeRequest(true, true)).error().code(), v1::ERROR_CODE_OK);
    auto ep = addEndpoint("fd-leak", {{"mock.metrics_ms", "100"}});
    // Warm up once so lazily created descriptors (thread pool, timers) are part of the baseline.
    std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "fd-leak"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
    client_->dropRings();
    pump(2200);  // worker process objects are reaped ~1.5 s after a graceful stop
    const int baseline = openFdCount();

    for (int round = 0; round < 4; ++round) {
        SCOPED_TRACE(round);
        const std::size_t mark = client_->events().size();
        sid = connect(ep);
        ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
        ASSERT_TRUE(surfaceEvent(*client_, sid, false, mark).has_value());
        EXPECT_GT(openFdCount(), baseline) << "a live fd surface holds descriptors (core's + the test client's)";
        if (round % 2 == 1) {  // kill -9: core drops the dead worker's ring, then recovers on a new worker
            const std::size_t killMark = client_->events().size();
            ASSERT_EQ(::kill(static_cast<pid_t>(client_->session(sid)->worker_pid()), SIGKILL), 0);
            ASSERT_TRUE(surfaceEvent(*client_, sid, true, killMark).has_value());
            ASSERT_TRUE(surfaceEvent(*client_, sid, false, killMark, 15000).has_value());
            ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 15000));
        }
        ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "fd-leak"}}).error().code(), v1::ERROR_CODE_OK);
        ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
        EXPECT_EQ(client_->ringFdCount(), 0u) << "surface removal must reach the reader";
    }
    client_->dropRings();
    EXPECT_TRUE(waitFor([&] { return openFdCount() <= baseline; }, 6000))
        << "descriptor leak: baseline=" << baseline << " now=" << openFdCount();
}

TEST_F(TransportTest, CredentialsUseTheOneShotDescriptorAndInlineIsDeprecated) {
    subscribe();
    std::size_t logMark = 0;  // the log sink is shared by every test of this process
    {
        std::lock_guard lock(g_logMutex);
        logMark = g_logs.size();
    }
    const std::string cred = addCredential();
    EXPECT_GE(client_->counter("sensitive_requests_wiped"), 1) << "SetCredential frames must be wiped";

    workerMode(false);
    auto fdEp = addEndpoint("cred-fd", {{"mock.expect_password_sha256", passwordHash()}, {"mock.record_file", path("fd.rec")}}, cred);
    const std::string fdSid = connect(fdEp);
    ASSERT_TRUE(client_->waitState(fdSid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_TRUE(recordedLine(path("fd.rec"), "credential via=fd"));
    EXPECT_EQ(client_->counter("credentials_delivered_fd"), 1);
    EXPECT_EQ(client_->counter("credentials_delivered_inline"), 0);
    {
        std::lock_guard lock(g_logMutex);
        EXPECT_EQ(g_logs.find("credential.inline_delivery_deprecated", logMark), std::string::npos);
    }

    // The interactive path (prompt answered through SetCredential) uses the descriptor too.
    auto promptEp = addEndpoint("cred-prompt", {{"mock.expect_password_sha256", passwordHash()}, {"mock.record_file", path("prompt.rec")}});
    const std::string promptSid = connect(promptEp);
    ASSERT_TRUE(client_->waitState(promptSid, v1::SESSION_STATE_AUTH_REQUIRED));
    {
        v1::ClientToCore req;
        auto* sc = req.mutable_set_credential();
        sc->set_for_session_id(promptSid);
        sc->mutable_secret()->set_secret(kPassword);
        sc->mutable_secret()->set_sensitive(true);
        ASSERT_EQ(client_->request(req).error().code(), v1::ERROR_CODE_OK);
    }
    ASSERT_TRUE(client_->waitState(promptSid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_TRUE(recordedLine(path("prompt.rec"), "credential via=fd"));

    // A worker that did not declare accepts_fd_credentials still works, with a deprecation warning,
    // and the inline frame is wiped once written.
    workerMode(true);
    const auto wipedBefore = ipc::Connection::sensitiveBytesWiped();
    auto inlineEp = addEndpoint("cred-inline", {{"mock.expect_password_sha256", passwordHash()}, {"mock.record_file", path("inline.rec")}}, cred);
    const std::string inlineSid = connect(inlineEp);
    ASSERT_TRUE(client_->waitState(inlineSid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_TRUE(recordedLine(path("inline.rec"), "credential via=inline"));
    EXPECT_EQ(client_->counter("credentials_delivered_inline"), 1);
    EXPECT_GT(ipc::Connection::sensitiveBytesWiped(), wipedBefore);
    {
        std::lock_guard lock(g_logMutex);
        EXPECT_NE(g_logs.find("credential.inline_delivery_deprecated", logMark), std::string::npos);
        EXPECT_EQ(g_logs.find(kPassword), std::string::npos);
    }
    workerMode(false);
}

}  // namespace
