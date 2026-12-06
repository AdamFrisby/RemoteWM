// remotewm-core integration tests (lifecycle, identity, credentials, restart, hostile input).
#include "core_fixture.h"

using namespace remotewm_core_test;

namespace {

TEST_F(CoreTest, LifecycleFramesInputCrashRecoveryShield) {
    subscribe();
    auto first = client_->waitEvent([](const v1::StateEvent&) { return true; });
    ASSERT_TRUE(first.has_value());
    EXPECT_TRUE(first->has_snapshot()) << "first StateEvent after Subscribe must be the snapshot";

    const std::string cred = addCredential();
    ASSERT_FALSE(cred.empty());
    auto ep = addEndpoint("alpha", {{"mock.expect_password_sha256", passwordHash()}}, cred);
    EXPECT_FALSE(ep.colour().empty()) << "host colour must be assigned";
    ASSERT_TRUE(client_->waitEvent([&](const v1::StateEvent& e) {
        return e.has_endpoint_changed() && e.endpoint_changed().endpoint().id() == ep.id();
    }));

    const std::string sid = connect(ep);
    ASSERT_FALSE(sid.empty());
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));

    // Surface announced through a StateEvent carrying the shm ring description.
    auto surfEv = client_->waitEvent([&](const v1::StateEvent& e) {
        return e.has_surface_changed() && !e.surface_changed().removed() &&
               e.surface_changed().surface().session_id() == sid;
    });
    ASSERT_TRUE(surfEv.has_value());
    const auto shm = surfEv->surface_changed().surface().shm();
    EXPECT_EQ(shm.width(), 320u);
    EXPECT_EQ(shm.ring_fd_attached(), !legacyTransport());
    EXPECT_EQ(shm.shm_name().empty(), !legacyTransport())
        << "a ring is either a sealed memfd or a named object, never both";
    auto reader = client_->openRing(surfEv->surface_changed().surface());
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    std::uint64_t seq1 = 0;
    std::string pixels1;
    ASSERT_TRUE(waitFor([&] {
        auto v = reader->acquireLatest(frame::AcquireMode::AllowRepeat);
        if (!v)
            return false;
        seq1 = v->sequence;
        pixels1.assign(reinterpret_cast<const char*>(v->pixels.data()), v->pixels.size());
        reader->release();
        return true;
    }));
    bool changed = false;
    ASSERT_TRUE(waitFor([&] {
        auto v = reader->acquireLatest(frame::AcquireMode::NewOnly);
        if (!v)
            return false;
        changed = v->sequence > seq1 &&
                  std::string(reinterpret_cast<const char*>(v->pixels.data()), v->pixels.size()) != pixels1;
        reader->release();
        return changed;
    })) << "frame ring content must keep changing";
    EXPECT_TRUE(client_->waitEvent([&](const v1::StateEvent& e) { return e.has_frame_ready(); }).has_value());

    // Input is dropped while the session is not the focused, input-eligible target.
    sendKey(sid, true);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_dropped") == 1; }));
    EXPECT_EQ(client_->counter("input_forwarded"), 0);

    focus(sid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
    EXPECT_TRUE(client_->session(sid)->input_enabled());
    EXPECT_EQ(client_->session(sid)->visibility(), v1::VISIBILITY_TIER_FOCUSED);
    sendKey(sid, true);
    sendKey(sid, false);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_forwarded") == 2; }));
    // The mock worker echoes its input-event count as metrics.bytes_sent.
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->metrics().bytes_sent() == 2; }, 5000));

    // kill -9 the worker: same session id shows RECONNECTING, then recovers on a new worker.
    const auto pid = client_->session(sid)->worker_pid();
    ASSERT_GT(pid, 0u);
    const std::size_t mark = client_->events().size();
    ASSERT_EQ(::kill(static_cast<pid_t>(pid), SIGKILL), 0);
    ASSERT_TRUE(client_->waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_session_changed() && e.session_changed().session().id() == sid &&
                   e.session_changed().session().state() == v1::SESSION_STATE_RECONNECTING;
        },
        mark));
    EXPECT_TRUE(client_->waitEvent(
        [&](const v1::StateEvent& e) { return e.has_surface_changed() && e.surface_changed().removed(); }, mark));
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED, 15000));
    auto after = client_->session(sid);
    EXPECT_NE(after->worker_pid(), pid);
    EXPECT_EQ(after->endpoint_id(), ep.id());
    ASSERT_EQ(after->surfaces_size(), 1);
    ASSERT_TRUE(client_->waitEvent(
        [&](const v1::StateEvent& e) { return e.has_surface_changed() && !e.surface_changed().removed(); }, mark));
    {
        // The reader opened before the kill stays valid (no SIGBUS, nothing to unlink for a memfd).
        EXPECT_TRUE(reader->acquireLatest(frame::AcquireMode::AllowRepeat).has_value());
        reader->release();
        EXPECT_FALSE(after->surfaces(0).shm().ring_fd_attached()) << "session copies never claim a descriptor";
        auto reader2 = client_->openRing(after->surfaces(0));
        ASSERT_TRUE(reader2.has_value()) << reader2.error().message;
        EXPECT_TRUE(waitFor([&] {
            auto v = reader2->acquireLatest(frame::AcquireMode::NewOnly);
            if (v)
                reader2->release();
            return v.has_value();
        })) << "frames must flow again after recovery";
    }
    {
        v1::ClientToCore req;
        req.mutable_list_sessions();
        EXPECT_EQ(client_->request(req).list_sessions().sessions_size(), 1) << "recovery must keep the same session";
    }

    // Shield: blocks all input, reports SHIELDED, and unshield leaves the input target at none.
    const auto forwardedBefore = client_->counter("input_forwarded");
    auto sh = client_->invoke("security.shield");
    ASSERT_EQ(sh.error().code(), v1::ERROR_CODE_OK) << sh.error().message();
    ASSERT_TRUE(client_->waitEvent(
        [](const v1::StateEvent& e) { return e.has_shield_changed() && e.shield_changed().shield_active(); }));
    const auto droppedBefore = client_->counter("input_dropped");
    sendKey(sid, true);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_dropped") == droppedBefore + 1; }));
    EXPECT_EQ(client_->counter("input_forwarded"), forwardedBefore);
    EXPECT_EQ(client_->session(sid)->visibility(), v1::VISIBILITY_TIER_SHIELDED);
    EXPECT_FALSE(client_->session(sid)->input_enabled());
    focus(sid);  // focusing while shielded must not make the session eligible
    EXPECT_FALSE(client_->session(sid)->input_enabled());

    ASSERT_EQ(client_->invoke("security.unshield").error().code(), v1::ERROR_CODE_OK);
    {
        v1::ClientToCore req;
        req.mutable_get_status();
        auto st = client_->request(req).get_status();
        EXPECT_FALSE(st.shield_active());
        EXPECT_TRUE(st.focus().session_id().empty()) << "input target must stay none after unshield";
    }
    sendKey(sid, true);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_dropped") == droppedBefore + 2; }));
    focus(sid);
    sendKey(sid, true);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_forwarded") == forwardedBefore + 1; }));

    // Unimplemented commands are explicit, never fake success.
    EXPECT_EQ(client_->invoke("endpoint.power.lock").error().code(), v1::ERROR_CODE_UNSUPPORTED);
    EXPECT_EQ(client_->invoke("file.transfer").error().code(), v1::ERROR_CODE_UNSUPPORTED);
    EXPECT_EQ(client_->invoke("no.such.command").error().code(), v1::ERROR_CODE_NOT_FOUND);

    // User disconnect stops the session and does not reconnect.
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "alpha"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
    pump(1200);
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_OFFLINE);
}

TEST_F(CoreTest, DesktopLockAndSleepSignalsShield) {
    subscribe(false);
    auto ep = addEndpoint("zeta", {});
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    focus(sid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
    auto status = [&] {
        v1::ClientToCore req;
        req.mutable_get_status();
        return client_->request(req).get_status();
    };

    core_->handleControllerLock(true);  // what the logind Lock / ScreenSaver signal invokes
    EXPECT_TRUE(status().controller_locked());
    EXPECT_TRUE(status().shield_active());
    EXPECT_TRUE(client_
                    ->waitEvent([](const v1::StateEvent& e) {
                        return e.has_shield_changed() && e.shield_changed().controller_locked();
                    })
                    .has_value());
    const auto dropped = client_->counter("input_dropped");
    sendKey(sid, true);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_dropped") == dropped + 1; }));
    EXPECT_EQ(client_->invoke("security.unshield").error().code(), v1::ERROR_CODE_LOCKED)
        << "cannot unshield while locked";

    core_->handleControllerLock(false);
    EXPECT_FALSE(status().shield_active());
    EXPECT_TRUE(status().focus().session_id().empty()) << "input target stays none after unlock";
    EXPECT_FALSE(client_->session(sid)->input_enabled());

    core_->handlePrepareForSleep(true);
    EXPECT_TRUE(status().shield_active());
    EXPECT_FALSE(status().controller_locked());
    EXPECT_TRUE(status().sleeping());
    core_->handlePrepareForSleep(false);  // resume: sleep shield lifted, nothing focused (§5.11)
    EXPECT_FALSE(status().shield_active());
    EXPECT_FALSE(status().sleeping());
    EXPECT_TRUE(status().focus().session_id().empty());
    EXPECT_FALSE(client_->session(sid)->input_enabled());

    // A wake profile naming a relay that was never enrolled is refused with the fix spelled out.
    v1::ClientToCore up;
    *up.mutable_upsert_endpoint()->mutable_endpoint() = ep;
    up.mutable_upsert_endpoint()->mutable_endpoint()->mutable_wake_on_lan()->set_mac_address("aa:bb:cc:dd:ee:ff");
    up.mutable_upsert_endpoint()->mutable_endpoint()->mutable_wake_on_lan()->set_relay_address("127.0.0.1:47810");
    ASSERT_EQ(client_->request(up).error().code(), v1::ERROR_CODE_OK);
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "zeta"}}).error().code(), v1::ERROR_CODE_OK);
    auto wake = client_->invoke("session.wake", {{"endpoint", "zeta"}});
    EXPECT_EQ(wake.error().code(), v1::ERROR_CODE_NOT_FOUND);
    EXPECT_NE(wake.error().message().find("not enrolled"), std::string::npos) << wake.error().message();
}

TEST_F(CoreTest, WrongCredentialStopsInAuthRequired) {
    subscribe(false);
    const std::string cred = addCredential();
    auto ep = addEndpoint("beta", {{"mock.expect_password", "a-different-password"}}, cred);
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_AUTH_REQUIRED));
    pump(1500);  // no retry loop with a rejected credential
    auto s = client_->session(sid);
    EXPECT_EQ(s->state(), v1::SESSION_STATE_AUTH_REQUIRED);
    EXPECT_EQ(s->last_error().code(), v1::ERROR_CODE_UNAUTHENTICATED);
    EXPECT_EQ(client_->counter("credentials_delivered"), 1);
}

TEST_F(CoreTest, CredentialNotReleasedBeforeIdentityIsTrusted) {
    subscribe(false);
    const std::string fpFile = (tmp_.path() + "/fp2").toStdString();
    {
        std::ofstream(fpFile) << std::string(64, 'c');
    }
    const std::string cred = addCredential();
    auto ep = addEndpoint("epsilon",
                          {{"mock.fingerprint_file", fpFile}, {"mock.expect_password_sha256", passwordHash()}}, cred);
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_IDENTITY_BLOCKED));
    pump(500);
    EXPECT_EQ(client_->counter("credentials_delivered"), 0) << "no secret before the identity is reviewed";
    v1::ClientToCore dec;
    dec.mutable_certificate_decision()->set_session_id(sid);
    dec.mutable_certificate_decision()->mutable_decision()->set_accept(true);
    dec.mutable_certificate_decision()->mutable_decision()->set_pin(true);
    dec.mutable_certificate_decision()->mutable_decision()->set_fingerprint_sha256(std::string(64, 'c'));
    ASSERT_EQ(client_->request(dec).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_EQ(client_->counter("credentials_delivered"), 1);
}

TEST_F(CoreTest, FingerprintChangeBlocksReconnect) {
    subscribe(false);
    const std::string fpFile = (tmp_.path() + "/fingerprint").toStdString();
    const std::string fpA(64, 'a'), fpB(64, 'b');
    {
        std::ofstream(fpFile) << fpA;
    }
    auto ep = addEndpoint("gamma", {{"mock.fingerprint_file", fpFile}});
    const std::string sid = connect(ep);

    // Trust on first use: the shell is asked; nothing is accepted automatically.
    auto ask = client_->waitEvent([&](const v1::StateEvent& e) { return e.has_identity_decision_requested(); });
    ASSERT_TRUE(ask.has_value());
    EXPECT_EQ(ask->identity_decision_requested().observed().identity().fingerprint_sha256(), fpA);
    EXPECT_FALSE(ask->identity_decision_requested().observed().changed_from_pinned());
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_IDENTITY_BLOCKED));
    pump(500);
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_IDENTITY_BLOCKED);
    // First-seen is "unverified", never "changed".
    EXPECT_EQ(client_->session(sid)->last_error().code(), v1::ERROR_CODE_PERMISSION_DENIED);
    EXPECT_EQ(client_->session(sid)->last_error().message().rfind("unverified:", 0), 0u);
    EXPECT_TRUE(ask->identity_decision_requested().pinned_fingerprint_sha256().empty());
    {  // A shell that attaches later is asked too, and session.connect re-asks.
        ApiClient late(core_->socketPath());
        ASSERT_TRUE(late.connectAndHello());
        v1::ClientToCore sub;
        sub.mutable_subscribe()->set_include_snapshot(true);
        ASSERT_EQ(late.request(sub).error().code(), v1::ERROR_CODE_OK);
        auto again = late.waitEvent([](const v1::StateEvent& e) { return e.has_identity_decision_requested(); });
        ASSERT_TRUE(again.has_value());
        EXPECT_FALSE(again->identity_decision_requested().observed().changed_from_pinned());
        const std::size_t before = late.events().size();
        ASSERT_EQ(late.invoke("session.connect", {{"endpoint", "gamma"}}).error().code(), v1::ERROR_CODE_OK);
        EXPECT_TRUE(late.waitEvent([](const v1::StateEvent& e) { return e.has_identity_decision_requested(); }, before)
                        .has_value());
    }

    v1::ClientToCore dec;
    dec.mutable_certificate_decision()->set_session_id(sid);
    dec.mutable_certificate_decision()->mutable_decision()->set_accept(true);
    dec.mutable_certificate_decision()->mutable_decision()->set_pin(true);
    // Accepting without naming the fingerprint is refused.
    EXPECT_EQ(client_->request(dec).error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_IDENTITY_BLOCKED);
    dec.mutable_certificate_decision()->mutable_decision()->set_fingerprint_sha256(fpA);
    ASSERT_EQ(client_->request(dec).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));

    // Pinned identity reconnects silently after a crash...
    auto pid = client_->session(sid)->worker_pid();
    ASSERT_EQ(::kill(static_cast<pid_t>(pid), SIGKILL), 0);
    ASSERT_TRUE(waitFor(
        [&] {
            auto s = client_->session(sid);
            return s && s->state() == v1::SESSION_STATE_CONNECTED_BACKGROUND && s->worker_pid() != pid &&
                   s->worker_pid() != 0;
        },
        15000));

    // ...but a changed fingerprint blocks the reconnect and raises an event (UC-017).
    {
        std::ofstream(fpFile, std::ios::trunc) << fpB;
    }
    const std::size_t mark = client_->events().size();
    pid = client_->session(sid)->worker_pid();
    ASSERT_EQ(::kill(static_cast<pid_t>(pid), SIGKILL), 0);
    auto blocked = client_->waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_identity_decision_requested() &&
                   e.identity_decision_requested().observed().changed_from_pinned();
        },
        mark, 15000);
    ASSERT_TRUE(blocked.has_value());
    EXPECT_EQ(blocked->identity_decision_requested().pinned_fingerprint_sha256(), fpA);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_IDENTITY_BLOCKED));
    const auto launched = client_->counter("workers_launched");
    pump(2500);
    auto s = client_->session(sid);
    EXPECT_EQ(s->state(), v1::SESSION_STATE_IDENTITY_BLOCKED);
    EXPECT_EQ(s->last_error().code(), v1::ERROR_CODE_IDENTITY_MISMATCH);
    EXPECT_EQ(s->surfaces_size(), 0);
    EXPECT_EQ(client_->counter("workers_launched"), launched) << "no reconnect attempts while identity is blocked";
    EXPECT_EQ(s->last_error().message().rfind("changed:", 0), 0u);

    // session.reconnect relaunches the worker and asks again (still changed, still blocked).
    const std::size_t mark2 = client_->events().size();
    ASSERT_EQ(client_->invoke("session.reconnect", {{"endpoint", "gamma"}}).error().code(), v1::ERROR_CODE_OK);
    auto again = client_->waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_identity_decision_requested() &&
                   e.identity_decision_requested().observed().changed_from_pinned();
        },
        mark2, 15000);
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(again->identity_decision_requested().observed().identity().fingerprint_sha256(), fpB);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_IDENTITY_BLOCKED));

    // A plain accept is refused for a changed identity; an explicit replace (pin + fingerprint) works.
    v1::ClientToCore weak;
    weak.mutable_certificate_decision()->set_session_id(sid);
    weak.mutable_certificate_decision()->mutable_decision()->set_accept(true);
    EXPECT_EQ(client_->request(weak).error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);  // no fingerprint named
    weak.mutable_certificate_decision()->mutable_decision()->set_fingerprint_sha256(fpB);
    EXPECT_EQ(client_->request(weak).error().code(), v1::ERROR_CODE_PERMISSION_DENIED);  // accept without replace-pin
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_IDENTITY_BLOCKED);
    weak.mutable_certificate_decision()->mutable_decision()->set_pin(true);
    weak.mutable_certificate_decision()->mutable_decision()->set_fingerprint_sha256(fpB);
    ASSERT_EQ(client_->request(weak).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 15000));
}

TEST_F(CoreTest, RestartPersistsStateAndLeaksNoSecrets) {
    subscribe(false);
    const std::string cred = addCredential();
    auto ep = addEndpoint("delta", {{"mock.expect_password_sha256", passwordHash()}}, cred);
    {
        v1::ClientToCore req;
        auto* w = req.mutable_upsert_workspace()->mutable_workspace();
        w->set_name("main");
        auto* t = w->add_tiles();
        t->set_endpoint_id(ep.id());
        t->mutable_rect()->set_width(1);
        t->mutable_rect()->set_height(1);
        ASSERT_EQ(client_->request(req).error().code(), v1::ERROR_CODE_OK);
    }
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_EQ(client_->counter("credentials_delivered"), 1);

    stopCore();
    startCore();  // same data dir; the client reconnects to the new instance

    v1::ClientToCore list;
    list.mutable_list_endpoints();
    auto eps = client_->request(list).list_endpoints();
    ASSERT_EQ(eps.endpoints_size(), 1);
    EXPECT_EQ(eps.endpoints(0).id(), ep.id());
    EXPECT_EQ(eps.endpoints(0).display_name(), "delta");
    EXPECT_EQ(eps.endpoints(0).colour(), ep.colour());
    EXPECT_EQ(eps.endpoints(0).trust_zone(), v1::TRUST_ZONE_WORK);
    ASSERT_EQ(eps.endpoints(0).profiles_size(), 1);
    EXPECT_EQ(eps.endpoints(0).profiles(0).protocol(), v1::PROTOCOL_FAKE);
    EXPECT_EQ(eps.endpoints(0).profiles(0).credential_id(), cred);
    v1::ClientToCore lw;
    lw.mutable_list_workspaces();
    auto wss = client_->request(lw).list_workspaces();
    ASSERT_EQ(wss.workspaces_size(), 1);
    EXPECT_EQ(wss.workspaces(0).tiles_size(), 1);
    v1::ClientToCore lc;
    lc.mutable_list_credentials();
    auto creds = client_->request(lc).list_credentials();
    ASSERT_EQ(creds.credentials_size(), 1);
    EXPECT_TRUE(creds.credentials(0).has_secret());
    ASSERT_EQ(creds.credentials(0).allowed_endpoint_ids_size(), 1) << "linking binds the credential to the endpoint";
    EXPECT_EQ(creds.credentials(0).allowed_endpoint_ids(0), ep.id());

    // The persisted credential still works after restart (vault unsealed again).
    const std::string sid2 = connect(eps.endpoints(0));
    ASSERT_TRUE(client_->waitState(sid2, v1::SESSION_STATE_CONNECTED_BACKGROUND));

    // Export never contains secrets.
    v1::ClientToCore ex;
    ex.mutable_export_data();
    auto exported = client_->request(ex);
    ASSERT_EQ(exported.error().code(), v1::ERROR_CODE_OK) << exported.error().message();
    EXPECT_NE(exported.export_data().json().find("delta"), std::string::npos);
    EXPECT_EQ(exported.export_data().json().find(kPassword), std::string::npos);

    v1::ClientToCore diag;
    diag.mutable_get_diagnostics()->set_include_audit(true);
    diag.mutable_get_diagnostics()->set_audit_limit(100);
    auto d = client_->request(diag).get_diagnostics();
    EXPECT_GE(d.audit_size(), 1);
    stopCore();

    // No secret bytes in SQLite (incl. WAL/backups), in any state file, or in the logs.
    const fs::path dataDir(data_.toStdString());
    auto hits = storage::scanForSecrets(dataDir / "remotewm.sqlite", {kPassword});
    ASSERT_TRUE(hits.has_value()) << hits.error().message;
    EXPECT_TRUE(hits->empty());
    int files = 0;
    for (const auto& entry : fs::recursive_directory_iterator(tmp_.path().toStdString())) {
        if (!entry.is_regular_file())
            continue;
        ++files;
        std::ifstream in(entry.path(), std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(content.find(kPassword), std::string::npos) << "secret found in " << entry.path();
    }
    EXPECT_GE(files, 3);
    std::lock_guard lock(g_logMutex);
    EXPECT_FALSE(g_logs.empty());
    EXPECT_EQ(g_logs.find(kPassword), std::string::npos) << "secret leaked into logs";
    EXPECT_NE(g_logs.find("vault.insecure_dev_sealer"), std::string::npos) << "insecure sealer must be logged";
}

TEST_F(CoreTest, MalformedAndOversizedMessagesAreRejected) {
    auto expectDropped = [&](const QByteArray& bytes, const char* what) {
        QLocalSocket sock;
        sock.connectToServer(core_->socketPath());
        ASSERT_TRUE(sock.waitForConnected(2000)) << what;
        sock.write(bytes);
        sock.flush();
        EXPECT_TRUE(waitFor([&] { return sock.state() == QLocalSocket::UnconnectedState; }, 5000))
            << what << ": core must disconnect the client";
    };
    auto framed = [](const QByteArray& payload) {
        QByteArray out(4, '\0');
        const auto n = static_cast<std::uint32_t>(payload.size());
        for (int i = 0; i < 4; ++i)
            out[i] = static_cast<char>((n >> (8 * i)) & 0xff);
        return out + payload;
    };
    expectDropped(framed(QByteArray("\xff\xff\xff\xff\xff\xff\xff\xff\x01garbage", 16)), "malformed protobuf");
    expectDropped(QByteArray("\xff\xff\xff\x7f", 4) + QByteArray(64, 'x'), "oversized frame");
    v1::ClientToCore noHello;
    noHello.set_request_id(1);
    noHello.mutable_list_endpoints();
    expectDropped(framed(QByteArray::fromStdString(noHello.SerializeAsString())), "request before hello");
    v1::ClientToCore empty;
    empty.set_request_id(7);
    expectDropped(framed(QByteArray::fromStdString(empty.SerializeAsString())), "request without body");

    // Unsupported schema version is refused.
    {
        ApiClient other(core_->socketPath());
        // connectAndHello uses the current version, so craft a bad one by hand through request().
        ipc::Client raw(core_->socketPath());
        raw.setAutoReconnect(false);
        ASSERT_TRUE(raw.connectBlocking(2000).has_value());
        bool dropped = false;
        QObject::connect(&raw, &ipc::Client::disconnected, &raw, [&] { dropped = true; });
        v1::ClientToCore bad;
        bad.set_request_id(1);
        bad.mutable_hello()->set_schema_version(999);
        bad.mutable_hello()->set_min_schema_version(999);
        ASSERT_TRUE(raw.send(bad).has_value());
        EXPECT_TRUE(waitFor([&] { return dropped; }, 5000));
    }
    // The well-behaved client is unaffected.
    v1::ClientToCore st;
    st.mutable_get_status();
    auto r = client_->request(st);
    EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(r.get_status().core_version(), core::kCoreVersion);
    EXPECT_GE(client_->counter("clients_protocol_errors"), 3);
}

// Real-endpoint smoke test (skipped unless configured). xrdp (127.0.0.1:13389) needs REMOTEWM_SMOKE_RDP_NLA=0;
// REMOTEWM_SMOKE_RDP_DRIVE=1 also asks for a read-only drive redirection.
// Run with REMOTEWM_DOCKER_ARGS="--network host" and e.g.
//   REMOTEWM_SMOKE_VNC=127.0.0.1:15901 REMOTEWM_SMOKE_RDP=127.0.0.1:13390 REMOTEWM_SMOKE_PASSWORD=rwstest1
//   REMOTEWM_SMOKE_USER=rws REMOTEWM_SMOKE_VNC_AGENT=tcp:15951   (optional: seamless agent locator for the VNC
//   endpoint)
// against tests/integration/endpoints, using the real remotewm-vnc-worker / remotewm-rdp-worker next to the test
// binary.
TEST_F(CoreTest, RealEndpointSmoke) {
    const QByteArray vnc = qgetenv("REMOTEWM_SMOKE_VNC"), rdp = qgetenv("REMOTEWM_SMOKE_RDP");
    if (vnc.isEmpty() && rdp.isEmpty())
        GTEST_SKIP() << "REMOTEWM_SMOKE_VNC / REMOTEWM_SMOKE_RDP not set";
    const std::string password = qgetenv("REMOTEWM_SMOKE_PASSWORD").toStdString();
    const std::string user = qgetenv("REMOTEWM_SMOKE_USER").toStdString();
    subscribe();

    auto run = [&](const std::string& name, v1::Protocol protocol, const QByteArray& target, const std::string& agent) {
        SCOPED_TRACE(name);
        const auto parts = target.split(':');
        ASSERT_EQ(parts.size(), 2);
        v1::ClientToCore cr;
        auto* sc = cr.mutable_set_credential();
        sc->mutable_credential()->set_name(name + "-cred");
        sc->mutable_credential()->set_username(user);
        sc->mutable_credential()->set_kind(protocol == v1::PROTOCOL_VNC ? v1::CREDENTIAL_KIND_VNC_PASSWORD
                                                                        : v1::CREDENTIAL_KIND_PASSWORD);
        sc->mutable_secret()->set_secret(password);
        sc->mutable_secret()->set_sensitive(true);
        auto credResp = client_->request(cr);
        ASSERT_EQ(credResp.error().code(), v1::ERROR_CODE_OK) << credResp.error().message();

        v1::ClientToCore req;
        auto* e = req.mutable_upsert_endpoint()->mutable_endpoint();
        e->set_display_name(name);
        e->add_addresses(parts[0].toStdString());
        auto* p = e->add_profiles();
        p->set_name("default");
        p->set_protocol(protocol);
        p->set_port(parts[1].toUInt());
        p->set_is_default(true);
        p->set_username(user);
        p->set_credential_id(credResp.set_credential().credential().id());
        if (protocol == v1::PROTOCOL_VNC && qgetenv("REMOTEWM_SMOKE_VNC_LEVEL") == "tofu") {
            p->mutable_security()->set_level(v1::SECURITY_LEVEL_TRUST_ON_FIRST_USE);  // VeNCrypt X509 endpoint
        } else if (protocol == v1::PROTOCOL_VNC) {
            p->mutable_security()->set_level(v1::SECURITY_LEVEL_ALLOW_UNENCRYPTED);
            p->mutable_security()->set_allow_legacy_vnc_auth(true);
        } else {
            p->mutable_security()->set_level(v1::SECURITY_LEVEL_TRUST_ON_FIRST_USE);
            p->mutable_security()->set_require_nla(qgetenv("REMOTEWM_SMOKE_RDP_NLA") !=
                                                   "0");  // xrdp: REMOTEWM_SMOKE_RDP_NLA=0
            p->mutable_clipboard_policy()->set_direction(v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL);
            if (qgetenv("REMOTEWM_SMOKE_RDP_DRIVE") == "1")
                p->set_drive_redirection(v1::DRIVE_REDIRECTION_MODE_READ_ONLY);
            if (const QByteArray size = qgetenv("REMOTEWM_SMOKE_RDP_SIZE"); !size.isEmpty()) {  // e.g. 1024x768
                p->mutable_display()->set_width(size.split('x').value(0).toUInt());
                p->mutable_display()->set_height(size.split('x').value(1).toUInt());
            }
        }
        if (!agent.empty())
            (*p->mutable_protocol_options())["seamless_agent"] = agent;
        auto er = client_->request(req);
        ASSERT_EQ(er.error().code(), v1::ERROR_CODE_OK) << er.error().message();
        const std::size_t mark = client_->events().size();
        const std::string sid = connect(er.upsert_endpoint().endpoint());
        ASSERT_FALSE(sid.empty());

        bool decided = false;
        const bool connected = waitFor(
            [&] {
                auto s = client_->session(sid);
                if (!s)
                    return false;
                if (s->state() == v1::SESSION_STATE_IDENTITY_BLOCKED &&
                    !decided) {  // trust on first use: accept, no pin
                    decided = true;
                    v1::ClientToCore dec;
                    dec.mutable_certificate_decision()->set_session_id(sid);
                    dec.mutable_certificate_decision()->mutable_decision()->set_accept(true);
                    dec.mutable_certificate_decision()->mutable_decision()->set_fingerprint_sha256(
                        s->peer_identity().fingerprint_sha256());
                    EXPECT_EQ(client_->request(dec).error().code(), v1::ERROR_CODE_OK);
                }
                return s->state() == v1::SESSION_STATE_CONNECTED_BACKGROUND;
            },
            45000);
        auto s = client_->session(sid);
        ASSERT_TRUE(s.has_value());
        ASSERT_TRUE(connected) << "state=" << v1::SessionState_Name(s->state())
                               << " error=" << s->last_error().message();
        ASSERT_TRUE(waitFor([&] { return client_->session(sid)->surfaces_size() >= 1; }, 15000));
        s = client_->session(sid);
        const auto shm = s->surfaces(0).shm();
        std::printf("[smoke] %s connected: %ux%u ring=%s identity_prompted=%d\n", name.c_str(), shm.width(),
                    shm.height(), shm.shm_name().c_str(), decided ? 1 : 0);
        // The worker may replace the ring (server-dictated size): always read the current surface.
        bool nonBlank = false;
        std::uint64_t lastSeq = 0;
        std::string ringName;
        int surfaces = 0;
        const bool gotFrame = waitFor(
            [&] {
                auto cur = client_->session(sid);
                surfaces = cur ? cur->surfaces_size() : 0;
                if (!cur || surfaces == 0)
                    return false;
                const auto& sf = cur->surfaces(surfaces - 1);
                ringName = sf.shm().shm_name();
                lastSeq = sf.last_frame_sequence();
                auto reader = client_->openRing(sf);
                if (!reader)
                    return false;
                auto v = reader->acquireLatest(frame::AcquireMode::AllowRepeat);
                if (!v)
                    return false;
                const auto first = v->pixels[0];
                for (std::size_t i = 0; i < v->pixels.size(); i += 4097)
                    nonBlank = nonBlank || v->pixels[i] != first;
                reader->release();
                return nonBlank;
            },
            20000);
        EXPECT_TRUE(gotFrame) << "no non-blank frame: ring=" << ringName << " surfaces=" << surfaces
                              << " last_frame_sequence=" << lastSeq
                              << " frames_published=" << client_->session(sid)->metrics().frames_published();
        // Input reaches the real worker only once focused.
        focus(sid);
        ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
        const auto fwd = client_->counter("input_forwarded");
        v1::ClientToCore in;
        auto* ptr = in.mutable_input()->mutable_pointer();
        ptr->set_session_id(sid);
        ptr->set_x(200);
        ptr->set_y(200);
        client_->fire(in);
        EXPECT_TRUE(waitFor([&] { return client_->counter("input_forwarded") == fwd + 1; }));
        pump(1500);
        EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_CONNECTED_FOCUSED) << "session must survive input";
        if (protocol == v1::PROTOCOL_RDP) {
            // Feature wiring against the real worker: whatever it negotiated must be routed honestly.
            auto cur = *client_->session(sid);
            const auto& caps = cur.capabilities();
            std::printf(
                "[smoke] %s caps: dynamic_resolution=%d multi_monitor=%d audio=%d drive=%d(ro=%d) clip_html=%d "
                "clip_images=%d fd_surface=%d\n",
                name.c_str(), caps.video().dynamic_resolution(), caps.video().multi_monitor(), caps.audio().playback(),
                caps.drive_redirection(), caps.drive_redirection_read_only(), caps.clipboard().html(),
                caps.clipboard().images(), static_cast<int>(client_->hasRingFd(cur.surfaces(0).surface_id())));
            if (qgetenv("REMOTEWM_SMOKE_RDP_DRIVE") == "1") {
                EXPECT_FALSE(cur.drive_directory().empty());
                EXPECT_TRUE(cur.drive_read_only());
                EXPECT_EQ(caps.drive_redirection(), caps.drive_redirection_read_only())
                    << "a read-only request is never negotiated read-write";
            }
            if (caps.audio().playback()) {  // focused: the policy coordinator enables playback, the worker reports its
                                            // output state
                EXPECT_TRUE(waitFor([&] { return !client_->session(sid)->audio().output_state().empty(); }, 8000));
                std::printf("[smoke] %s audio: action=%s output_state=%s muted=%d detail=%s\n", name.c_str(),
                            client_->session(sid)->audio().action().c_str(),
                            client_->session(sid)->audio().output_state().c_str(),
                            client_->session(sid)->audio().output_muted(),
                            client_->session(sid)->audio().output_detail().c_str());
                EXPECT_EQ(client_->session(sid)->audio().action(), "play");
            }
            const std::size_t rmark = client_->events().size();
            auto resize = client_->invoke("session.resize", {{"endpoint", name}, {"width", "1280"}, {"height", "800"}});
            if (caps.video().dynamic_resolution()) {
                ASSERT_EQ(resize.error().code(), v1::ERROR_CODE_OK) << resize.error().message();
                auto res = client_->waitEvent(
                    [&](const v1::StateEvent& ev) {
                        return ev.has_display_request_result() && ev.display_request_result().session_id() == sid;
                    },
                    rmark, 15000);
                ASSERT_TRUE(res.has_value()) << "every RequestResolution is answered";
                const auto& dr = res->display_request_result().result();
                std::printf("[smoke] %s resize 1280x800: applied=%d size=%ux%u error=%s\n", name.c_str(), dr.applied(),
                            dr.width(), dr.height(), dr.error().message().c_str());
                if (dr.applied()) {
                    EXPECT_TRUE(waitFor(
                        [&] {
                            auto now = client_->session(sid);
                            return now && now->surfaces_size() > 0 &&
                                   now->surfaces(now->surfaces_size() - 1).shm().width() == dr.width();
                        },
                        10000))
                        << "the surface follows the new desktop size";
                    EXPECT_TRUE(
                        client_
                            ->waitEvent([&](const v1::StateEvent& ev) { return ev.has_monitor_layout_changed(); },
                                        rmark, 5000)
                            .has_value());
                }
            } else {
                EXPECT_EQ(resize.error().code(), v1::ERROR_CODE_UNSUPPORTED) << "no dynamic resolution: honest refusal";
            }
            pump(500);
            EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_CONNECTED_FOCUSED)
                << "session must survive the feature requests";
        }
        if (!agent.empty()) {
            auto win = client_->waitEvent(
                [&](const v1::StateEvent& ev) {
                    return ev.has_window_added() && ev.window_added().window().session_id() == sid;
                },
                mark, 15000);
            // The test agents serve one client at a time; another core holding it is not a failure here.
            if (!win)
                std::printf("[smoke] %s: no seamless window events (agent busy or absent)\n", name.c_str());
            if (win)
                std::printf("[smoke] %s seamless windows: %d\n", name.c_str(), client_->session(sid)->windows_size());
        }
        EXPECT_EQ(client_->invoke("session.disconnect", {{"endpoint", name}}).error().code(), v1::ERROR_CODE_OK);
        EXPECT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
    };
    if (!vnc.isEmpty())
        run("smoke-vnc", v1::PROTOCOL_VNC, vnc, qgetenv("REMOTEWM_SMOKE_VNC_AGENT").toStdString());
    if (!rdp.isEmpty())
        run("smoke-rdp", v1::PROTOCOL_RDP, rdp, {});
    if (!password.empty()) {
        std::lock_guard lock(g_logMutex);
        EXPECT_EQ(g_logs.find(password), std::string::npos) << "secret leaked into logs";
    }
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    remotewm::log::setSink([](remotewm::log::Level, std::string_view, std::string_view, const std::string& line) {
        std::lock_guard lock(g_logMutex);
        g_logs += line;
        g_logs += '\n';
    });
    return RUN_ALL_TESTS();
}
