// remotewm-core integration tests for policy-level behaviour: relay wake, desktop lock / sleep over
// a real D-Bus, persistence policies and visibility tiers, workspace activation and morning
// restore, audio policy, clipboard brokerage, topology profiles and diagnostics.
#include <sys/stat.h>

#include <QFile>
#include <QProcess>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>

#include "core_fixture.h"
#include "remotewm/wol/mac.h"
#include "remotewm/wol/packet.h"

using namespace remotewm_core_test;

namespace {

QString binDir() {
    return QCoreApplication::applicationDirPath();
}

std::string hex(const std::string& text) {
    return QByteArray::fromStdString(text).toHex().toStdString();
}

struct ProcResult {
    int exitCode = -1;
    std::string out, err;
};
// Runs a helper to completion while the in-process core keeps serving it.
ProcResult runProcess(const QString& program, const QStringList& args, const QByteArray& stdinData = {},
                      int timeoutMs = 20000,
                      const QProcessEnvironment& env = QProcessEnvironment::systemEnvironment()) {
    QProcess p;
    p.setProcessEnvironment(env);
    p.start(program, args);
    if (!p.waitForStarted(5000))
        return {};
    if (!stdinData.isEmpty())
        p.write(stdinData);
    p.closeWriteChannel();
    waitFor([&] { return p.state() == QProcess::NotRunning; }, timeoutMs);
    ProcResult r;
    if (p.state() != QProcess::NotRunning) {
        p.kill();
        p.waitForFinished(2000);
        return r;
    }
    r.exitCode = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    r.out = p.readAllStandardOutput().toStdString();
    r.err = p.readAllStandardError().toStdString();
    return r;
}

quint16 freeTcpPort() {
    QTcpServer s;
    s.listen(QHostAddress::LocalHost, 0);
    return s.serverPort();
}
quint16 freeUdpPort() {
    QUdpSocket s;
    s.bind(QHostAddress::LocalHost, 0);
    return s.localPort();
}

// True once a datagram equal to the magic packet for `mac` has arrived on `sock`.
bool sawMagicPacket(QUdpSocket& sock, const std::string& mac, int timeoutMs = 8000) {
    const auto parsed = wol::MacAddress::parse(mac);
    if (!parsed)
        return false;
    const auto want = wol::buildMagicPacket(*parsed);
    bool seen = false;
    waitFor(
        [&] {
            while (sock.hasPendingDatagrams()) {
                QByteArray d(static_cast<int>(sock.pendingDatagramSize()), '\0');
                sock.readDatagram(d.data(), d.size());
                seen = seen || (d.size() == static_cast<qsizetype>(want.size()) &&
                                std::equal(want.begin(), want.end(), d.begin(),
                                           [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); }));
            }
            return seen;
        },
        timeoutMs);
    return seen;
}

class CoreFeatureTest : public CoreTest {
protected:
    std::vector<v1::AuditEvent> auditRows() {
        v1::ClientToCore diag;
        diag.mutable_get_diagnostics()->set_include_audit(true);
        diag.mutable_get_diagnostics()->set_audit_limit(500);
        auto d = client_->request(diag).get_diagnostics();
        return {d.audit().begin(), d.audit().end()};
    }
    bool hasAudit(const std::string& action, const std::string& detailNeedle = {}) {
        for (const auto& a : auditRows())
            if (a.action() == action && a.detail().find(detailNeedle) != std::string::npos)
                return true;
        return false;
    }
    void reportTier(const std::string& idBytes, v1::VisibilityTier tier) {
        v1::ClientToCore req;
        req.mutable_report_tile_geometry()->set_tile_id(idBytes);
        req.mutable_report_tile_geometry()->set_visibility(tier);
        EXPECT_EQ(client_->request(req).error().code(), v1::ERROR_CODE_OK);
    }
    std::vector<v1::Workspace> workspaces() {
        v1::ClientToCore req;
        req.mutable_list_workspaces();
        auto r = client_->request(req).list_workspaces();
        return {r.workspaces().begin(), r.workspaces().end()};
    }
    // The persisted layout: runtime decoration (session binding, live tier) removed.
    static std::string layoutOf(v1::Workspace w) {
        for (auto& t : *w.mutable_tiles()) {
            t.clear_visibility();
            t.clear_session_id();
        }
        return w.SerializeAsString();
    }
    std::string uuid(const std::string& bytes) { return Uuid::fromBytes(bytes)->toString(); }
};

// ---------------------------------------------------------------- 1. relay wake

TEST_F(CoreFeatureTest, RelayEnrolmentAndWakeThroughRealCompanion) {
    const QString companion = binDir() + "/remotewm-companion";
    if (!QFile::exists(companion))
        GTEST_SKIP() << "remotewm-companion not built (apps/companion not configured)";
    subscribe(false);
    const quint16 relayPort = freeTcpPort(), udpPort = freeUdpPort(), probePort = freeTcpPort();
    const std::string approved = "02:00:00:aa:bb:01", unapproved = "02:00:00:aa:bb:02";
    const QString config = tmp_.path() + "/companion.json", state = tmp_.path() + "/companion-state";
    {
        std::ofstream(config.toStdString())
            << R"({"name":"test-relay","listen_address":"127.0.0.1","port":)" << relayPort
            << R"(,"allowed_endpoints":[{"mac":")" << approved << R"(","name":"sleeper"}],)"
            << R"("wake":{"ports":[)" << udpPort
            << R"(],"interface_broadcasts":false,"addresses":["127.0.0.1"],"bursts":1}})";
    }
    const QStringList common{"--config", config, "--state-dir", state};
    QUdpSocket udp;
    ASSERT_TRUE(udp.bind(QHostAddress::LocalHost, udpPort));

    auto code = runProcess(companion, QStringList{"enrol-code", "--scopes", "health,relay.wake"} + common);
    ASSERT_EQ(code.exitCode, 0) << code.err;
    const auto m = QRegularExpression(R"(valid \d+ s\): (\S+))").match(QString::fromStdString(code.out));
    ASSERT_TRUE(m.hasMatch()) << code.out;
    const std::string enrolCode = m.captured(1).toStdString();

    QProcess relay;
    relay.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    relay.start(companion, QStringList{"run"} + common);
    ASSERT_TRUE(relay.waitForStarted(5000));
    ASSERT_TRUE(waitFor(
        [&] {
            QTcpSocket s;
            s.connectToHost(QHostAddress::LocalHost, relayPort);
            return s.waitForConnected(200);
        },
        8000))
        << "relay did not start listening";

    // A wrong code is refused and nothing is stored.
    v1::ClientToCore bad;
    bad.mutable_relay_enrol()->set_name("lan");
    bad.mutable_relay_enrol()->set_address("127.0.0.1:" + std::to_string(relayPort));
    std::string wrongCode = enrolCode;  // right shape, wrong value
    wrongCode[0] = wrongCode[0] == 'A' ? 'B' : 'A';
    wrongCode[1] = wrongCode[1] == 'C' ? 'D' : 'C';
    bad.mutable_relay_enrol()->mutable_code()->set_secret(wrongCode);
    bad.mutable_relay_enrol()->mutable_code()->set_sensitive(true);
    auto refused = client_->request(bad, 15000);
    EXPECT_EQ(refused.error().code(), v1::ERROR_CODE_UNAUTHENTICATED) << refused.error().message();
    {
        v1::ClientToCore list;
        list.mutable_list_relays();
        EXPECT_EQ(client_->request(list).list_relays().relays_size(), 0);
    }

    // Enrol: the companion's certificate is pinned and persisted in 0600 files.
    v1::ClientToCore enrol = bad;
    enrol.mutable_relay_enrol()->mutable_code()->set_secret(enrolCode);
    auto enrolled = client_->request(enrol, 15000);
    ASSERT_EQ(enrolled.error().code(), v1::ERROR_CODE_OK) << enrolled.error().message();
    const auto relayInfo = enrolled.relay_enrol().relay();
    EXPECT_EQ(relayInfo.name(), "lan");
    EXPECT_EQ(relayInfo.fingerprint_sha256().size(), 64u);
    EXPECT_NE(std::find(relayInfo.scopes().begin(), relayInfo.scopes().end(), "relay.wake"), relayInfo.scopes().end());
    for (const char* f : {"companions.json", "controller_key.pem",
                          "controller_cert.pem"}) {  // remotewm::companion_client::CompanionStore
        struct stat st{};
        const std::string file = data_.toStdString() + "/companion/" + f;
        ASSERT_EQ(::stat(file.c_str(), &st), 0) << file;
        EXPECT_EQ(st.st_mode & 0777, 0600u) << file;
    }
    EXPECT_TRUE(hasAudit("relay.enrolled"));

    // The CLI lists it (and the enrolment survives a core restart).
    stopCore();
    startCore();
    subscribe(false);
    if (QFile::exists(binDir() + "/remotewm")) {
        auto listed = runProcess(binDir() + "/remotewm", {"--socket", core_->socketPath(), "relay", "list", "--json"});
        EXPECT_EQ(listed.exitCode, 0) << listed.err;
        EXPECT_NE(listed.out.find("\"lan\""), std::string::npos) << listed.out;
        EXPECT_NE(listed.out.find(relayInfo.fingerprint_sha256()), std::string::npos);
    }

    // Enrolled wake: the relay emits the magic packet; core then probes until the port answers.
    auto sleeper = addEndpoint("sleeper", {{"mock.probe_port", std::to_string(probePort)}}, {}, [&](v1::Endpoint& e) {
        e.mutable_wake_on_lan()->set_mac_address(approved);
        e.mutable_wake_on_lan()->set_relay_id(relayInfo.id());
        e.mutable_wake_on_lan()->set_wake_timeout_s(30);
    });
    auto wake = client_->invoke("session.wake", {{"endpoint", "sleeper"}});
    ASSERT_EQ(wake.error().code(), v1::ERROR_CODE_OK) << wake.error().message();
    EXPECT_EQ(wake.invoke_command().result().at("mechanism"), "relay");
    EXPECT_EQ(wake.invoke_command().result().at("relay"), "lan");
    EXPECT_TRUE(sawMagicPacket(udp, approved)) << "the relay must emit the magic packet";
    ASSERT_TRUE(waitFor([&] { return client_->counter("wake_emitted_relay") == 1; }));
    ASSERT_TRUE(waitEndpointState(sleeper, v1::SESSION_STATE_PROBING));
    pump(700);  // emission is not "awake": still probing while the port is closed (WOL-002/003)
    EXPECT_EQ(sessionOf(sleeper)->state(), v1::SESSION_STATE_PROBING);
    QTcpServer awake;
    ASSERT_TRUE(awake.listen(QHostAddress::LocalHost, probePort));
    ASSERT_TRUE(waitEndpointState(sleeper, v1::SESSION_STATE_CONNECTED_BACKGROUND, 15000));
    EXPECT_TRUE(hasAudit("endpoint.wake_sent", "relay"));

    // Unapproved MAC: the relay refuses; the session ends Offline with a clear error + notification.
    auto stranger = addEndpoint("stranger", {}, {}, [&](v1::Endpoint& e) {
        e.mutable_wake_on_lan()->set_mac_address(unapproved);
        e.mutable_wake_on_lan()->set_relay_address("127.0.0.1:" + std::to_string(relayPort));  // resolved by address
    });
    const std::size_t mark = client_->events().size();
    ASSERT_EQ(client_->invoke("session.wake", {{"endpoint", "stranger"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor(
        [&] {
            auto s = sessionOf(stranger);
            return s && s->state() == v1::SESSION_STATE_OFFLINE && s->last_error().code() != v1::ERROR_CODE_OK;
        },
        15000));
    const auto err = sessionOf(stranger)->last_error();
    EXPECT_EQ(err.code(), v1::ERROR_CODE_PERMISSION_DENIED) << err.message();
    EXPECT_NE(err.message().find("relay 'lan' rejected"), std::string::npos) << err.message();
    EXPECT_TRUE(client_->waitEvent(
        [](const v1::StateEvent& e) { return e.has_notification() && e.notification().severity() == "error"; }, mark));
    EXPECT_FALSE(sawMagicPacket(udp, unapproved, 500)) << "no packet for a MAC that is not allow-listed";

    // Remove: the endpoint's wake now fails up front, naming the problem.
    v1::ClientToCore del;
    del.mutable_delete_relay()->set_name("lan");
    ASSERT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_OK);
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "sleeper"}}).error().code(), v1::ERROR_CODE_OK);
    auto gone = client_->invoke("session.wake", {{"endpoint", "sleeper"}});
    EXPECT_EQ(gone.error().code(), v1::ERROR_CODE_NOT_FOUND);
    EXPECT_NE(gone.error().message().find("no longer enrolled"), std::string::npos) << gone.error().message();

    relay.terminate();
    relay.waitForFinished(3000);
    stopCore();
    std::lock_guard lock(g_logMutex);
    EXPECT_EQ(g_logs.find(enrolCode), std::string::npos) << "enrolment code leaked into logs";
}

// ---------------------------------------------------------------- 2. lock / sleep over a real bus

TEST_F(CoreFeatureTest, DesktopLockAndSleepOverRealDBus) {
    const QString helper = binDir() + "/remotewm-fake-login1";
    const QString daemon = QStringLiteral("/usr/bin/dbus-daemon");
    if (!QFile::exists(helper) || !QFile::exists(daemon))
        GTEST_SKIP() << "needs dbus-daemon and remotewm-fake-login1 (Qt6DBus)";
    static QTemporaryDir busDir("/tmp/remotewm-bus-XXXXXX");  // outlives the test: QtDBus keeps its connections
    const QString address = "unix:path=" + busDir.path() + "/bus";
    static QProcess bus;
    if (bus.state() == QProcess::NotRunning) {
        bus.start(daemon, {"--session", "--nofork", "--address=" + address});
        ASSERT_TRUE(bus.waitForStarted(5000));
        ASSERT_TRUE(waitFor([&] { return QFile::exists(busDir.path() + "/bus"); }, 5000));
    }
    qputenv("DBUS_SESSION_BUS_ADDRESS", address.toLocal8Bit());
    qputenv("DBUS_SYSTEM_BUS_ADDRESS", address.toLocal8Bit());
    QProcess fake;
    fake.start(helper, QStringList{});
    ASSERT_TRUE(fake.waitForStarted(5000));
    ASSERT_TRUE(waitFor([&] { return fake.canReadLine() && fake.readLine().trimmed() == "ready"; }, 8000));
    auto signal = [&](const char* name) {
        fake.write(QByteArray(name) + "\n");
        ASSERT_TRUE(waitFor([&] { return fake.canReadLine() && fake.readLine().startsWith("sent"); }, 5000));
    };

    stopCore();
    tune_ = [](core::Options& o) { o.watchDesktopLock = true; };  // the real watcher, on the private bus
    startCore();
    subscribe(false);
    {
        std::lock_guard lock(g_logMutex);
        const auto at = g_logs.rfind("lock_watcher.started");
        ASSERT_NE(at, std::string::npos);
        const std::string line = g_logs.substr(at, g_logs.find('\n', at) - at);
        EXPECT_NE(line.find("login1.Session"), std::string::npos) << line;
        EXPECT_NE(line.find("login1.PrepareForSleep"), std::string::npos) << line;
        EXPECT_NE(line.find("ScreenSaver"), std::string::npos) << line;
    }

    const std::string rec = path("ordinary.rec");
    auto ordinary =
        addEndpoint("ordinary", {{"mock.record_file", rec}, {"mock.audio", "1"}, {"mock.metrics_ms", "100"}});
    auto sensitive = addEndpoint("sensitive", {}, {}, [](v1::Endpoint& e) {
        e.mutable_profiles(0)->set_persistence_policy(v1::PERSISTENCE_POLICY_SENSITIVE_DISCONNECT_ON_LOCK);
    });
    auto production =
        addEndpoint("production", {}, {}, [](v1::Endpoint& e) { e.set_trust_zone(v1::TRUST_ZONE_RESTRICTED); });
    const std::string sid = connect(ordinary);
    connect(sensitive);
    connect(production);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitEndpointState(sensitive, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitEndpointState(production, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    focus(sid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
    sendKey(sid, true);  // a key is held when the lock arrives
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_forwarded") == 1; }));
    ASSERT_TRUE(waitFor([&] { return recordedLine(rec, "audio mode=1 playback=1"); }));
    const auto releasesBefore = client_->session(sid)->metrics().bytes_received();

    // --- logind Session.Lock: shield first, default policy keeps ordinary transports (§14.6).
    signal("lock");
    ASSERT_TRUE(waitFor([&] { return status().controller_locked(); })) << "Lock signal did not reach core";
    EXPECT_TRUE(status().shield_active());
    EXPECT_EQ(status().lock_policy(), "shielded_persistence");
    EXPECT_TRUE(status().focus().session_id().empty());
    auto shielded = client_->session(sid);
    EXPECT_EQ(shielded->state(), v1::SESSION_STATE_CONNECTED_BACKGROUND) << "ordinary session stays connected";
    EXPECT_EQ(shielded->visibility(), v1::VISIBILITY_TIER_SHIELDED);
    EXPECT_FALSE(shielded->input_enabled());
    EXPECT_EQ(shielded->freshness(), "shielded");
    EXPECT_EQ(shielded->audio().reason(), "controller_locked");
    // Held keys released on the remote, output suppressed, audio muted.
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->metrics().bytes_received() > releasesBefore; }, 5000));
    EXPECT_TRUE(waitFor([&] { return recordedLine(rec, "visibility tier=5 fps=0"); }));
    EXPECT_TRUE(waitFor([&] { return recordedLine(rec, "audio mode=3 playback=0"); }));
    const auto dropped = client_->counter("input_dropped");
    sendKey(sid, true);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_dropped") == dropped + 1; }));
    EXPECT_EQ(client_->counter("input_forwarded"), 1);
    // The profile that demands it is disconnected on lock under every policy (SES-010)...
    ASSERT_TRUE(waitEndpointState(sensitive, v1::SESSION_STATE_OFFLINE));
    // ...while a production-zone endpoint is kept by the default policy.
    EXPECT_EQ(sessionOf(production)->state(), v1::SESSION_STATE_CONNECTED_BACKGROUND);
    EXPECT_TRUE(hasAudit("controller.locked"));
    EXPECT_TRUE(hasAudit("session.disconnected", "controller_lock"));

    signal("unlock");
    ASSERT_TRUE(waitFor([&] { return !status().controller_locked(); }));
    EXPECT_FALSE(status().shield_active());
    EXPECT_TRUE(status().focus().session_id().empty()) << "input target stays none after unlock";
    EXPECT_FALSE(client_->session(sid)->input_enabled());
    EXPECT_EQ(client_->session(sid)->visibility(), v1::VISIBILITY_TIER_VISIBLE);
    pump(600);
    EXPECT_EQ(sessionOf(sensitive)->state(), v1::SESSION_STATE_OFFLINE)
        << "a lock-disconnected sensitive session needs the user";

    // --- stricter policy, lock arriving as ScreenSaver.ActiveChanged: sensitive ZONES are dropped.
    ASSERT_EQ(client_->invoke("policy.set", {{"key", "lock_policy"}, {"value", "disconnect_sensitive"}}).error().code(),
              v1::ERROR_CODE_OK);
    signal("saver-on");
    ASSERT_TRUE(waitFor([&] { return status().controller_locked(); }));
    ASSERT_TRUE(waitEndpointState(production, v1::SESSION_STATE_OFFLINE));
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_CONNECTED_BACKGROUND);
    signal("saver-off");
    ASSERT_TRUE(waitFor([&] { return !status().shield_active(); }));

    // --- disconnect-all.
    ASSERT_EQ(client_->invoke("policy.set", {{"key", "lock_policy"}, {"value", "disconnect_all"}}).error().code(),
              v1::ERROR_CODE_OK);
    signal("lock");
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
    signal("unlock");
    ASSERT_TRUE(waitFor([&] { return !status().shield_active(); }));
    ASSERT_EQ(client_->invoke("policy.set", {{"key", "lock_policy"}, {"value", "shielded_persistence"}}).error().code(),
              v1::ERROR_CODE_OK);

    // --- sleep / resume (SES-011): transports re-established, tiles unchanged, nothing focused.
    auto ws = addWorkspace("desk", {ordinary.id()});
    ASSERT_EQ(client_->invoke("workspace.activate", {{"name", "desk"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND))
        << "activation reconnects what the workspace needs";
    focus(sid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
    const auto tilesBefore = workspaces();
    signal("sleep");
    ASSERT_TRUE(waitFor([&] { return status().sleeping(); })) << "PrepareForSleep(true) did not reach core";
    EXPECT_TRUE(status().shield_active());
    EXPECT_TRUE(status().focus().session_id().empty());
    // The network goes away while asleep: the transport dies and no reconnect is attempted.
    const auto pid = client_->session(sid)->worker_pid();
    ASSERT_GT(pid, 0u);
    ASSERT_EQ(::kill(static_cast<pid_t>(pid), SIGKILL), 0);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_RECONNECTING));
    const auto launched = client_->counter("workers_launched");
    pump(1500);
    EXPECT_EQ(client_->counter("workers_launched"), launched) << "no reconnect attempts while the controller sleeps";
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_RECONNECTING);

    signal("resume");
    ASSERT_TRUE(waitFor([&] { return !status().sleeping(); }));
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 15000))
        << "transport re-established after resume";
    EXPECT_FALSE(status().shield_active());
    EXPECT_TRUE(status().focus().session_id().empty()) << "no automatic focus after resume";
    EXPECT_FALSE(client_->session(sid)->input_enabled());
    EXPECT_EQ(client_->session(sid)->reconnect_count(), 1u);
    const auto tilesAfter = workspaces();
    ASSERT_EQ(tilesAfter.size(), tilesBefore.size());
    for (std::size_t i = 0; i < tilesAfter.size(); ++i)
        EXPECT_EQ(layoutOf(tilesAfter[i]), layoutOf(tilesBefore[i])) << "workspace geometry must not change";
    EXPECT_EQ(status().active_workspace_id(), ws.id());
    const auto droppedAfter = client_->counter("input_dropped");
    sendKey(sid, true);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_dropped") == droppedAfter + 1; }));
    focus(sid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));

    fake.write("quit\n");
    fake.waitForFinished(3000);
}

// ---------------------------------------------------------------- 3. session policy

TEST_F(CoreFeatureTest, PersistencePoliciesVisibilityTiersAndEndOfDay) {
    subscribe(false);
    const std::string recA = path("a.rec"), ctlN = path("never.ctl");
    auto a = addEndpoint("a", {{"mock.record_file", recA}, {"mock.metrics_ms", "100"}});
    auto b = addEndpoint("b", {});
    auto whileActive = addEndpoint("while-active", {}, {}, [](v1::Endpoint& e) {
        e.mutable_profiles(0)->set_persistence_policy(v1::PERSISTENCE_POLICY_WHILE_WORKSPACE_ACTIVE);
    });
    auto never = addEndpoint("never", {{"mock.control_file", ctlN}}, {}, [](v1::Endpoint& e) {
        e.mutable_profiles(0)->set_persistence_policy(v1::PERSISTENCE_POLICY_NEVER_AUTO_CONNECT);
    });
    auto prod = addEndpoint("prod", {}, {}, [](v1::Endpoint& e) { e.set_trust_zone(v1::TRUST_ZONE_RESTRICTED); });
    addWorkspace("one", {a.id(), whileActive.id(), never.id(), prod.id()}, [](v1::Workspace& w) { w.set_slot(1); });
    addWorkspace("two", {b.id()}, [](v1::Workspace& w) { w.set_slot(2); });

    // Activation connects what the workspace needs, per profile policy, without being asked.
    auto act = client_->invoke("workspace.activate", {{"name", "one"}});
    ASSERT_EQ(act.error().code(), v1::ERROR_CODE_OK) << act.error().message();
    ASSERT_TRUE(waitEndpointState(a, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitEndpointState(whileActive, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitEndpointState(prod, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    pump(400);
    EXPECT_FALSE(sessionOf(never) && sessionOf(never)->state() != v1::SESSION_STATE_OFFLINE)
        << "NeverAutoConnect must not auto-connect";
    EXPECT_FALSE(sessionOf(b) && sessionOf(b)->state() != v1::SESSION_STATE_OFFLINE)
        << "b is not in the active workspace";
    EXPECT_EQ(sessionOf(a)->persistence_policy(), v1::PERSISTENCE_POLICY_MAINTAIN_WHILE_CONTROLLER_LOGGED_IN);
    EXPECT_TRUE(status().focus().session_id().empty()) << "activation never focuses on its own";
    const std::string sa = sessionOf(a)->id();
    const auto pidA = sessionOf(a)->worker_pid();

    // Thumbnail tier: throttled to the thumbnail frame rate (worker told, worker obeys).
    reportTier(a.id(), v1::VISIBILITY_TIER_THUMBNAIL);
    ASSERT_TRUE(waitFor([&] { return recordedLine(recA, "visibility tier=3 fps=2"); }));
    EXPECT_EQ(client_->session(sa)->target_fps(), 2u);
    ASSERT_TRUE(waitFor([&] { return client_->session(sa)->metrics().current_fps_x10() == 20; }, 5000));
    reportTier(a.id(), v1::VISIBILITY_TIER_VISIBLE);
    ASSERT_TRUE(waitFor([&] { return recordedLine(recA, "visibility tier=2 fps=20"); }));

    // Switching workspace: hidden-persistent sessions are suppressed, NOT disconnected (§38.5).
    ASSERT_EQ(client_->invoke("workspace.activate", {{"slot", "2"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitEndpointState(b, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(client_->waitState(sa, v1::SESSION_STATE_OUTPUT_SUPPRESSED));
    auto hidden = client_->session(sa);
    EXPECT_EQ(hidden->visibility(), v1::VISIBILITY_TIER_HIDDEN_PERSISTENT);
    EXPECT_TRUE(hidden->hidden_by_workspace());
    EXPECT_EQ(hidden->worker_pid(), pidA) << "same worker: the transport stayed up";
    EXPECT_EQ(hidden->target_fps(), 0u);
    EXPECT_EQ(hidden->freshness(), "suppressed");
    EXPECT_TRUE(hidden->stale());
    ASSERT_TRUE(waitFor([&] { return recordedLine(recA, "visibility tier=4 fps=0"); }));
    ASSERT_TRUE(waitFor([&] { return client_->session(sa)->metrics().current_fps_x10() == 0; }, 5000));
    const auto frames = client_->session(sa)->metrics().frames_published();
    pump(600);
    EXPECT_LE(client_->session(sa)->metrics().frames_published(), frames + 1) << "no frames while hidden";
    const auto dropped = client_->counter("input_dropped");
    sendKey(sa, true);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_dropped") == dropped + 1; }))
        << "hidden sessions take no input";
    // WhileWorkspaceActive follows the workspace: its transport is closed by policy.
    ASSERT_TRUE(waitEndpointState(whileActive, v1::SESSION_STATE_OFFLINE));
    EXPECT_GE(client_->counter("policy_disconnects"), 1);

    // Back: the hidden session is revealed (full refresh requested) and the policy reconnects.
    const std::size_t linesBefore = recorded(recA).size();
    ASSERT_EQ(client_->invoke("workspace.activate", {{"name", "one"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sa, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitFor([&] { return recordedLine(recA, "visibility tier=2 fps=20", linesBefore); }));
    EXPECT_FALSE(client_->session(sa)->hidden_by_workspace());
    ASSERT_TRUE(waitEndpointState(whileActive, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_EQ(sessionOf(b)->state(), v1::SESSION_STATE_OUTPUT_SUPPRESSED) << "b is hidden now, still connected";

    // NeverAutoConnect: explicit connect works, a lost transport is not retried.
    const std::string sn = connect(never);
    ASSERT_TRUE(client_->waitState(sn, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    control(ctlN, "drop");
    ASSERT_TRUE(client_->waitState(sn, v1::SESSION_STATE_OFFLINE));
    pump(1200);
    EXPECT_EQ(client_->session(sn)->state(), v1::SESSION_STATE_OFFLINE);
    EXPECT_EQ(client_->counter("reconnects_denied_by_policy"), 1);

    // End of day (§5.14): sensitive only...
    auto eod = client_->invoke("session.end_of_day", {{"mode", "disconnect_sensitive"}});
    ASSERT_EQ(eod.error().code(), v1::ERROR_CODE_OK) << eod.error().message();
    EXPECT_EQ(eod.invoke_command().result().at("disconnected"), "1");
    ASSERT_TRUE(waitEndpointState(prod, v1::SESSION_STATE_OFFLINE));
    EXPECT_EQ(client_->session(sa)->state(), v1::SESSION_STATE_CONNECTED_BACKGROUND);
    // ...keep...
    eod = client_->invoke("session.end_of_day", {{"mode", "keep"}});
    EXPECT_EQ(eod.invoke_command().result().at("disconnected"), "0");
    // ...and the configured default (disconnect all). Transports only; nothing reconnects by itself.
    ASSERT_EQ(client_->invoke("policy.set", {{"key", "end_of_day"}, {"value", "disconnect_all"}}).error().code(),
              v1::ERROR_CODE_OK);
    EXPECT_EQ(status().end_of_day_policy(), "disconnect_all");
    eod = client_->invoke("session.end_of_day");
    ASSERT_EQ(eod.error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(eod.invoke_command().result().at("mode"), "disconnect_all");
    ASSERT_TRUE(client_->waitState(sa, v1::SESSION_STATE_OFFLINE));
    ASSERT_TRUE(waitEndpointState(b, v1::SESSION_STATE_OFFLINE));
    pump(1200);
    EXPECT_EQ(status().connected_session_count(), 0u);
    EXPECT_TRUE(hasAudit("session.end_of_day", "disconnect_all"));
    EXPECT_EQ(client_->invoke("endpoint.power.sleep", {{"confirm", "true"}}).error().code(), v1::ERROR_CODE_UNSUPPORTED)
        << "end of day never sleeps or logs out an endpoint; power actions do not exist in core";
    // The next explicit activation brings the workspace back.
    ASSERT_EQ(client_->invoke("workspace.activate", {{"name", "one"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sa, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_EQ(client_->invoke("session.end_of_day", {{"mode", "log_out"}}).error().code(),
              v1::ERROR_CODE_INVALID_ARGUMENT);
}

TEST_F(CoreFeatureTest, MorningRestoreWakesSleepingEndpointAndRestoresWorkspace) {
    subscribe(false);
    const quint16 udpPort = freeUdpPort(), probePort = freeTcpPort();
    const std::string mac = "02:00:00:cc:dd:01";
    QUdpSocket udp;
    ASSERT_TRUE(udp.bind(QHostAddress::LocalHost, udpPort));
    auto desk = addEndpoint("desk-pc", {{"mock.probe_port", std::to_string(probePort)}}, {}, [&](v1::Endpoint& e) {
        e.mutable_wake_on_lan()->set_mac_address(mac);
        e.mutable_wake_on_lan()->set_broadcast_address("127.0.0.1");
        e.mutable_wake_on_lan()->set_port(udpPort);
        e.mutable_wake_on_lan()->set_wake_timeout_s(60);
    });
    auto ws = addWorkspace("desk", {desk.id()});

    // Activation: the endpoint does not answer, so it is woken (direct WoL) and probed.
    ASSERT_EQ(client_->invoke("workspace.activate", {{"name", "desk"}}).error().code(), v1::ERROR_CODE_OK);
    EXPECT_TRUE(sawMagicPacket(udp, mac)) << "a sleeping endpoint of the activated workspace must be woken";
    ASSERT_TRUE(waitEndpointState(desk, v1::SESSION_STATE_PROBING));
    EXPECT_EQ(client_->counter("auto_wakes"), 1);
    EXPECT_EQ(client_->counter("wake_emitted_direct"), 1);

    // The controller "logs out" overnight; next morning core starts again on the same state.
    stopCore();
    startCore();
    subscribe(false);
    ASSERT_TRUE(waitFor([&] { return status().active_workspace_id() == ws.id(); }))
        << "last workspace restored at start";
    EXPECT_EQ(client_->counter("workspace_restores"), 1);
    EXPECT_TRUE(sawMagicPacket(udp, mac)) << "morning restore wakes the sleeping endpoint";
    ASSERT_TRUE(waitEndpointState(desk, v1::SESSION_STATE_PROBING));
    EXPECT_EQ(sessionOf(desk)->freshness(), "no_frame");
    QTcpServer awake;  // the machine finishes booting
    ASSERT_TRUE(awake.listen(QHostAddress::LocalHost, probePort));
    ASSERT_TRUE(waitEndpointState(desk, v1::SESSION_STATE_CONNECTED_BACKGROUND, 15000));
    EXPECT_TRUE(status().focus().session_id().empty()) << "input target stays none until the user focuses";
    const auto wss = workspaces();
    ASSERT_EQ(wss.size(), 1u);
    EXPECT_TRUE(wss[0].active());
    ASSERT_EQ(wss[0].tiles_size(), 1);
    EXPECT_EQ(wss[0].tiles(0).session_id(), sessionOf(desk)->id()) << "the session lands on its tile";

    // The restore can be vetoed.
    ASSERT_EQ(client_->invoke("policy.set", {{"key", "restore_on_start"}, {"value", "false"}}).error().code(),
              v1::ERROR_CODE_OK);
    stopCore();
    startCore();
    pump(500);
    EXPECT_TRUE(status().active_workspace_id().empty());
    EXPECT_EQ(status().connected_session_count(), 0u);
}

// Soak finding (docs/testing/soak.md): after core crashed and systemd restarted it, nothing reconnected when no
// workspace had been activated (the shell's automatic layout). Sessions that were up come back; ones the user
// disconnected stay down; the restore_on_start veto applies.
TEST_F(CoreFeatureTest, SessionsThatWereUpComeBackAfterARestartWithoutAWorkspace) {
    subscribe(false);
    auto solo = addEndpoint("solo", {});
    auto other = addEndpoint("other", {});
    ASSERT_EQ(client_->invoke("session.connect", {{"endpoint", "solo"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_EQ(client_->invoke("session.connect", {{"endpoint", "other"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitEndpointState(solo, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitEndpointState(other, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "other"}}).error().code(), v1::ERROR_CODE_OK);
    pump(2600);  // the wanted set is saved 2 s after the last change
    stopCore();  // a crash would leave the same saved state; a clean stop must not erase it
    startCore();
    subscribe(false);
    ASSERT_TRUE(waitEndpointState(solo, v1::SESSION_STATE_CONNECTED_BACKGROUND, 15000));
    EXPECT_EQ(client_->counter("session_restores"), 1);
    pump(1500);  // and it stays up: a policy pass (vault unlock, topology) does not drop a session outside a workspace
    EXPECT_EQ(sessionOf(solo)->state(), v1::SESSION_STATE_CONNECTED_BACKGROUND);
    const auto o = sessionOf(other);
    EXPECT_TRUE(!o || o->state() == v1::SESSION_STATE_OFFLINE) << "a session the user ended stays down";

    ASSERT_EQ(client_->invoke("policy.set", {{"key", "restore_on_start"}, {"value", "false"}}).error().code(),
              v1::ERROR_CODE_OK);
    pump(2600);
    stopCore();
    startCore();
    pump(1000);
    EXPECT_EQ(status().connected_session_count(), 0u);
}

TEST_F(CoreFeatureTest, RebootReconnectsToSameTileWithStaleStateAndRemoteLockPassthrough) {
    subscribe(true);
    const std::string gate = path("rebooting"), ctl = path("r.ctl");
    auto ep = addEndpoint("rebooter",
                          {{"mock.unreachable_file", gate}, {"mock.control_file", ctl}, {"mock.metrics_ms", "100"}});
    auto ws = addWorkspace("main", {ep.id()});
    ASSERT_EQ(client_->invoke("workspace.activate", {{"name", "main"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitEndpointState(ep, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    const std::string sid = sessionOf(ep)->id();
    const std::string tile = workspaces()[0].tiles(0).id();
    focus(sid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->freshness() == "live"; }));
    EXPECT_FALSE(client_->session(sid)->stale());

    // The endpoint reboots: transport drops and the host stays unreachable for a while.
    {
        std::ofstream(gate) << "down";
    }
    control(ctl, "drop");
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_RECONNECTING));
    auto stale = client_->session(sid);
    EXPECT_EQ(stale->freshness(), "reconnecting");
    EXPECT_TRUE(stale->stale()) << "the last frame must never be presented as live (§5.9)";
    EXPECT_FALSE(stale->input_enabled());
    EXPECT_EQ(workspaces()[0].tiles(0).session_id(), sid);
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->reconnect_attempt() >= 2; }, 10000))
        << "bounded backoff retries";
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_RECONNECTING);
    const auto dropped = client_->counter("input_dropped");
    sendKey(sid, true);
    ASSERT_TRUE(waitFor([&] { return client_->counter("input_dropped") == dropped + 1; }));

    // It comes back: same session, same tile, live again; input only once fully ready.
    std::remove(gate.c_str());
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED, 20000));
    auto back = client_->session(sid);
    EXPECT_EQ(back->reconnect_count(), 1u);
    EXPECT_EQ(back->endpoint_id(), ep.id());
    const auto tiles = workspaces()[0];
    ASSERT_EQ(tiles.tiles_size(), 1);
    EXPECT_EQ(tiles.tiles(0).id(), tile);
    EXPECT_EQ(tiles.tiles(0).session_id(), sid);
    ASSERT_TRUE(waitFor([&] {
        auto s = client_->session(sid);
        return s->freshness() == "live" && !s->stale();
    }));
    EXPECT_TRUE(hasAudit("session.reconnected"));

    // Remote lock screen state is passed through, never "solved" (§14.5).
    const std::size_t mark = client_->events().size();
    control(ctl, "remote_lock 1");
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->remote_locked(); }));
    EXPECT_TRUE(client_->waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_session_changed() && e.session_changed().session().id() == sid &&
                   e.session_changed().session().remote_locked();
        },
        mark));
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_CONNECTED_FOCUSED) << "the transport is unaffected";
    control(ctl, "remote_lock 0");
    ASSERT_TRUE(waitFor([&] { return !client_->session(sid)->remote_locked(); }));

    // ADR 0014: a host service's stream reports the console (lock / sign-in screen, secure desktop) by name; each
    // change is audited and the sign-in screen is announced once. The transport is never touched.
    const std::size_t mark2 = client_->events().size();
    control(ctl, "console logon");
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->remote_console() == "logon"; }));
    EXPECT_TRUE(client_->session(sid)->remote_locked());
    EXPECT_TRUE(client_->waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_notification() && e.notification().text().find("sign-in screen") != std::string::npos;
        },
        mark2));
    EXPECT_TRUE(hasAudit("remote_console.logon"));
    control(ctl, "console secure_desktop");
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->remote_console() == "secure_desktop"; }));
    EXPECT_FALSE(client_->session(sid)->remote_locked()) << "UAC / Ctrl+Alt+Del screen: signed in, not locked";
    control(ctl, "console user");
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->remote_console() == "user"; }));
    EXPECT_FALSE(client_->session(sid)->remote_locked());
    EXPECT_TRUE(hasAudit("remote_console.user"));
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_CONNECTED_FOCUSED);
}

// Linux VM finding 9: after the KDE VM rebooted, Krfb answered but refused (portal consent pending) and core left
// the endpoint OFFLINE for good; a manual connect worked at once. A refusal while reconnecting a session that had
// been stably connected is retried at the slow cadence; one right after a fresh connect that never worked stably
// (a server refusing this client's capabilities, e.g. KRdp without H.264) still ends OFFLINE with the reason.
TEST_F(CoreFeatureTest, RefusalWhileReconnectingAfterAStableConnectionIsRetriedNotFinal) {
    tune_ = [](core::Options& o) {
        o.stableConnectionMs = 600;
        o.slowRetryFloorMs = 300;
    };
    stopCore();
    startCore();
    subscribe(false);
    const std::string down = path("krfb-down"), refuse = path("krfb-refuse"), ctl = path("krfb.ctl");
    auto ep = addEndpoint("krfb", {{"mock.unreachable_file", down},
                                   {"mock.refuse_file", refuse},
                                   {"mock.control_file", ctl},
                                   {"mock.caps_protocol", "vnc"}});
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    pump(900);  // a stable connection
    // Reboot: unreachable, then the server answers but refuses (not retryable), then it shares again.
    {
        std::ofstream(down) << "down";
    }
    control(ctl, "drop");
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_RECONNECTING));
    {
        std::ofstream(refuse) << "consent pending";
    }
    std::remove(down.c_str());
    ASSERT_TRUE(waitFor([&] { return client_->counter("reconnect_refusals_retried") >= 2; }, 15000))
        << v1::SessionState_Name(client_->session(sid)->state()) << " "
        << client_->session(sid)->last_error().message();
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_RECONNECTING) << "never OFFLINE while it may come back";
    std::remove(refuse.c_str());
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 15000))
        << "back without a manual connect";
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "krfb"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));

    // A server that refuses right after a fresh connect (never stable): terminal, explained, no retry loop.
    auto krdp = addEndpoint("krdp", {{"mock.refuse_after_ms", "100"}, {"mock.caps_protocol", "rdp"}});
    const std::string sk = connect(krdp);
    ASSERT_TRUE(client_->waitState(sk, v1::SESSION_STATE_OFFLINE, 15000))
        << v1::SessionState_Name(client_->session(sk)->state());
    EXPECT_EQ(client_->session(sk)->last_error().code(), v1::ERROR_CODE_UNSUPPORTED);
    EXPECT_FALSE(client_->session(sk)->last_error().message().empty());
    const auto launched = client_->counter("workers_launched");
    pump(1500);
    EXPECT_EQ(client_->session(sk)->state(), v1::SESSION_STATE_OFFLINE);
    EXPECT_EQ(client_->counter("workers_launched"), launched) << "no reconnect loop";
}

// ---------------------------------------------------------------- 4. audio

TEST_F(CoreFeatureTest, AudioPolicyDirectivesFollowFocusPinMixMuteAndLock) {
    subscribe(false);
    const std::string r1 = path("a1.rec"), r2 = path("a2.rec"), rv = path("vnc.rec");
    auto a1 = addEndpoint("a1", {{"mock.audio", "1"}, {"mock.record_file", r1}});
    auto a2 = addEndpoint("a2", {{"mock.audio", "1"}, {"mock.record_file", r2}});
    auto vnc = addEndpoint("vnc", {{"mock.caps_protocol", "vnc"}, {"mock.record_file", rv}});
    const std::string s1 = connect(a1), s2 = connect(a2), sv = connect(vnc);
    for (const auto& s : {s1, s2, sv})
        ASSERT_TRUE(client_->waitState(s, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    auto audioLine = [&](const std::string& file, const char* needle, std::size_t from = 0) {
        return waitFor([&] { return recordedLine(file, needle, from); }, 5000);
    };
    const char *kPlay = "audio mode=1 playback=1", *kPinned = "audio mode=2 playback=1",
               *kMuted = "audio mode=3 playback=0", *kDisabled = "audio mode=0 playback=0";
    // Default: follow focus. Nothing focused => every capable session is muted (AUD-001/002).
    ASSERT_TRUE(audioLine(r1, kMuted));
    ASSERT_TRUE(audioLine(r2, kMuted));
    EXPECT_EQ(status().audio_mode(), "follow_focus");
    // VNC without companion: honestly unsupported, told to the worker and to the shell (AUD-004).
    ASSERT_TRUE(audioLine(rv, kDisabled));
    auto v = client_->session(sv)->audio();
    EXPECT_EQ(v.action(), "unavailable");
    EXPECT_EQ(v.support(), "unsupported");
    EXPECT_EQ(v.detail(), "Audio unavailable in this connection mode.");

    focus(s1);
    ASSERT_TRUE(audioLine(r1, kPlay));
    EXPECT_EQ(client_->session(s1)->audio().action(), "play");
    EXPECT_EQ(client_->session(s1)->audio().reason(), "focused");
    EXPECT_EQ(client_->session(s1)->audio().support(), "protocol");
    EXPECT_EQ(client_->session(s2)->audio().reason(), "background");
    std::size_t m1 = recorded(r1).size(), m2 = recorded(r2).size();
    focus(s2);
    ASSERT_TRUE(audioLine(r1, kMuted, m1)) << "audio leaves the session that lost focus";
    ASSERT_TRUE(audioLine(r2, kPlay, m2));

    // Pin a1: it plays in the background while a2 has focus.
    m1 = recorded(r1).size();
    auto pin = client_->invoke("audio.pin.toggle", {{"endpoint", "a1"}});
    ASSERT_EQ(pin.error().code(), v1::ERROR_CODE_OK) << pin.error().message();
    EXPECT_EQ(pin.invoke_command().result().at("pinned"), "true");
    ASSERT_TRUE(audioLine(r1, kPinned, m1));
    EXPECT_TRUE(client_->session(s1)->audio().pinned());
    EXPECT_EQ(client_->session(s2)->audio().action(), "play");
    auto volume = client_->invoke("audio.volume", {{"endpoint", "a1"}, {"percent", "35"}});
    ASSERT_EQ(volume.error().code(), v1::ERROR_CODE_OK) << volume.error().message();
    EXPECT_FLOAT_EQ(client_->session(s1)->audio().volume(), 0.35f);
    EXPECT_EQ(client_->session(s2)->audio().playback_percent(), 100u);
    for (const auto* invalid : {"", "101", "-1", "25%"})
        EXPECT_EQ(client_->invoke("audio.volume", {{"endpoint", "a1"}, {"percent", invalid}}).error().code(),
                  v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(client_->session(s1)->audio().playback_percent(), 35u);
    ASSERT_EQ(client_->invoke("audio.volume", {{"endpoint", "a1"}, {"percent", "100"}}).error().code(),
              v1::ERROR_CODE_OK);
    // Pinning a session that cannot play audio is refused honestly.
    auto pinVnc = client_->invoke("audio.pin.toggle", {{"endpoint", "vnc"}});
    EXPECT_EQ(pinVnc.error().code(), v1::ERROR_CODE_UNSUPPORTED);
    EXPECT_NE(pinVnc.error().message().find("Audio unavailable"), std::string::npos);

    // Mute all, then back.
    m1 = recorded(r1).size(), m2 = recorded(r2).size();
    auto mute = client_->invoke("audio.mute_all");
    EXPECT_EQ(mute.invoke_command().result().at("muted"), "true");
    ASSERT_TRUE(audioLine(r1, kMuted, m1));
    ASSERT_TRUE(audioLine(r2, kMuted, m2));
    EXPECT_EQ(status().audio_mode(), "mute_all");
    EXPECT_EQ(client_->session(s1)->audio().reason(), "mute_all");
    m1 = recorded(r1).size(), m2 = recorded(r2).size();
    EXPECT_EQ(client_->invoke("audio.mute_all").invoke_command().result().at("muted"), "false");
    ASSERT_TRUE(audioLine(r1, kPinned, m1));
    ASSERT_TRUE(audioLine(r2, kPlay, m2));

    // Controller lock mutes everything, pinned included (AUD-003); unlock restores the pin only.
    m1 = recorded(r1).size(), m2 = recorded(r2).size();
    core_->handleControllerLock(true);
    ASSERT_TRUE(audioLine(r1, kMuted, m1));
    ASSERT_TRUE(audioLine(r2, kMuted, m2));
    EXPECT_EQ(client_->session(s1)->audio().reason(), "controller_locked");
    m1 = recorded(r1).size(), m2 = recorded(r2).size();
    core_->handleControllerLock(false);
    ASSERT_TRUE(audioLine(r1, kPinned, m1));
    pump(300);
    EXPECT_FALSE(recordedLine(r2, kPlay, m2)) << "nothing is focused after unlock, so a2 stays muted";

    // Mix: a2 plays without focus.
    m2 = recorded(r2).size();
    auto mix = client_->invoke("audio.mix.toggle", {{"endpoint", "a2"}});
    ASSERT_EQ(mix.error().code(), v1::ERROR_CODE_OK) << mix.error().message();
    ASSERT_TRUE(audioLine(r2, kPlay, m2));
    EXPECT_EQ(client_->session(s2)->audio().reason(), "mixed");
    EXPECT_EQ(status().audio_mode(), "mix");
    // audio.follow_focus returns to the default: pins and mix cleared.
    m1 = recorded(r1).size(), m2 = recorded(r2).size();
    ASSERT_EQ(client_->invoke("audio.follow_focus").error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(audioLine(r1, kMuted, m1));
    ASSERT_TRUE(audioLine(r2, kMuted, m2));
    EXPECT_FALSE(client_->session(s1)->audio().pinned());
    EXPECT_EQ(status().audio_mode(), "follow_focus");
    // No directive ever asked the VNC worker to play.
    EXPECT_FALSE(recordedLine(rv, "playback=1"));
}

// ---------------------------------------------------------------- 5. clipboard

TEST_F(CoreFeatureTest, ClipboardBrokerEndToEnd) {
    subscribe(false);
    const std::string T = "clip-TEXT-remotewm-4711-alpha", T2 = "clip-SECOND-remotewm-9931",
                      C = "controller-CLIP-remotewm-5522";
    auto mk = [&](const char* name, v1::TrustZone zone) {
        return addEndpoint(
            name,
            {{"mock.control_file", path((std::string(name) + ".ctl").c_str())},
             {"mock.record_file", path((std::string(name) + ".rec").c_str())}},
            {}, [&](v1::Endpoint& e) {
                e.set_trust_zone(zone);
                e.mutable_profiles(0)->mutable_clipboard_policy()->set_direction(v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL);
            });
    };
    auto A = mk("A", v1::TRUST_ZONE_WORK), B = mk("B", v1::TRUST_ZONE_WORK), P = mk("P", v1::TRUST_ZONE_RESTRICTED),
         Q = mk("Q", v1::TRUST_ZONE_PERSONAL);
    const std::string sA = connect(A), sB = connect(B), sP = connect(P), sQ = connect(Q);
    for (const auto& s : {sA, sB, sP, sQ})
        ASSERT_TRUE(client_->waitState(s, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    auto received = [&](const char* name, const std::string& text) {
        return recordedLine(path((std::string(name) + ".rec").c_str()), "clipboard_received " + hex(text));
    };

    // Copy on A: an origin-tagged, content-free offer; nothing is broadcast to anyone (CLIP-001/002).
    const std::size_t mark = client_->events().size();
    control(path("A.ctl"), "clip " + hex(T));
    auto offer = client_->waitEvent([](const v1::StateEvent& e) { return e.has_clipboard_offer(); }, mark);
    ASSERT_TRUE(offer.has_value());
    EXPECT_EQ(offer->clipboard_offer().origin_endpoint_id(), A.id());
    EXPECT_EQ(offer->clipboard_offer().trust_zone(), v1::TRUST_ZONE_WORK);
    EXPECT_EQ(offer->clipboard_offer().total_size_bytes(), T.size());
    EXPECT_EQ(offer->SerializeAsString().find(T), std::string::npos) << "offer events never carry content";
    ASSERT_TRUE(waitFor([&] { return client_->counter("clipboard_content_fetched") == 1; }));
    pump(400);
    for (const char* n : {"B", "P", "Q"})
        EXPECT_FALSE(received(n, T)) << n << " got clipboard data without a paste";

    // Explicit paste into the focused endpoint of the same zone.
    EXPECT_EQ(client_->invoke("clipboard.paste").error().code(), v1::ERROR_CODE_UNAVAILABLE)
        << "needs a focused target";
    focus(sB);
    auto paste = client_->invoke("clipboard.paste");
    ASSERT_EQ(paste.error().code(), v1::ERROR_CODE_OK) << paste.error().message();
    EXPECT_EQ(paste.invoke_command().result().at("status"), "delivered");
    ASSERT_TRUE(waitFor([&] { return received("B", T); }));

    // Loop prevention (CLIP-004): B's clipboard now holds T and announces it; the echo is dropped
    // and pasting back into the origin is suppressed.
    control(path("B.ctl"), "clip " + hex(T));
    ASSERT_TRUE(waitFor([&] { return client_->counter("clipboard_offer_suppressed_echo") == 1; }));
    focus(sA);
    auto back = client_->invoke("clipboard.paste");
    EXPECT_FALSE(back.invoke_command().accepted());
    EXPECT_EQ(back.invoke_command().result().at("status"), "suppressed_same_origin");
    pump(300);
    EXPECT_FALSE(received("A", T));

    // Trust zones (CLIP-003): Work -> Personal is denied.
    focus(sQ);
    auto denied = client_->invoke("clipboard.paste");
    EXPECT_EQ(denied.error().code(), v1::ERROR_CODE_PERMISSION_DENIED);
    EXPECT_NE(denied.error().message().find("trust-zone policy"), std::string::npos);
    pump(300);
    EXPECT_FALSE(received("Q", T));

    // Work -> Production needs confirmation: event -> shell answer -> proceed.
    focus(sP);
    std::size_t evMark = client_->events().size();
    auto ask = client_->invoke("clipboard.paste");
    ASSERT_EQ(ask.error().code(), v1::ERROR_CODE_OK);
    EXPECT_FALSE(ask.invoke_command().accepted());
    EXPECT_EQ(ask.invoke_command().result().at("status"), "needs_confirmation");
    auto confirmEv = client_->waitEvent([](const v1::StateEvent& e) { return e.has_clipboard_confirmation(); }, evMark);
    ASSERT_TRUE(confirmEv.has_value());
    const auto& cr = confirmEv->clipboard_confirmation();
    EXPECT_EQ(cr.target_session_id(), sP);
    EXPECT_EQ(cr.origin_endpoint_id(), A.id());
    EXPECT_EQ(cr.origin_zone(), "work");
    EXPECT_EQ(cr.target_zone(), "production");
    EXPECT_EQ(std::to_string(cr.request_id()), ask.invoke_command().result().at("request"));
    pump(300);
    EXPECT_FALSE(received("P", T)) << "nothing is delivered before the user answers";
    // Declined first...
    auto no = client_->invoke("clipboard.confirm", {{"request", std::to_string(cr.request_id())}, {"allow", "false"}});
    EXPECT_EQ(no.invoke_command().result().at("status"), "declined");
    EXPECT_EQ(client_->invoke("clipboard.confirm", {{"request", std::to_string(cr.request_id())}, {"allow", "true"}})
                  .error()
                  .code(),
              v1::ERROR_CODE_NOT_FOUND)
        << "a confirmation can be answered once";
    pump(300);
    EXPECT_FALSE(received("P", T));
    // ...then asked again and allowed.
    evMark = client_->events().size();
    ASSERT_EQ(client_->invoke("clipboard.paste").error().code(), v1::ERROR_CODE_OK);
    confirmEv = client_->waitEvent([](const v1::StateEvent& e) { return e.has_clipboard_confirmation(); }, evMark);
    ASSERT_TRUE(confirmEv.has_value());
    auto yes = client_->invoke(
        "clipboard.confirm",
        {{"request", std::to_string(confirmEv->clipboard_confirmation().request_id())}, {"allow", "true"}});
    ASSERT_EQ(yes.error().code(), v1::ERROR_CODE_OK) << yes.error().message();
    EXPECT_EQ(yes.invoke_command().result().at("status"), "delivered");
    ASSERT_TRUE(waitFor([&] { return received("P", T); }));

    // Audit: metadata only (zones, format, size), never the content (CLIP-006, §32.6).
    bool crossed = false;
    for (const auto& a : auditRows()) {
        EXPECT_EQ(a.detail().find(T), std::string::npos);
        if (a.action() != "clipboard.crossed_zone")
            continue;
        crossed = true;
        EXPECT_NE(a.detail().find("\"byte_count\":\"" + std::to_string(T.size()) + "\""), std::string::npos)
            << a.detail();
        EXPECT_NE(a.detail().find("production"), std::string::npos);
    }
    EXPECT_TRUE(crossed);
    EXPECT_TRUE(hasAudit("clipboard.denied"));

    // Controller-local clipboard bridge. Controller zone = work for this part.
    ASSERT_EQ(client_->invoke("policy.set", {{"key", "controller_trust_zone"}, {"value", "work"}}).error().code(),
              v1::ERROR_CODE_OK);
    evMark = client_->events().size();
    v1::ClientToCore co;
    co.mutable_clipboard_offer()->set_offer_id("ctl-offer-1");
    auto* fmt = co.mutable_clipboard_offer()->add_formats();
    fmt->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
    fmt->set_size_bytes(C.size());
    co.mutable_clipboard_offer()->set_total_size_bytes(C.size());
    ASSERT_EQ(client_->request(co).error().code(), v1::ERROR_CODE_OK);
    auto want = client_->waitEvent([](const v1::StateEvent& e) { return e.has_clipboard_request(); }, evMark);
    ASSERT_TRUE(want.has_value()) << "core must ask the shell for the text of its offer";
    EXPECT_EQ(want->clipboard_request().offer_id(), "ctl-offer-1");
    v1::ClientToCore cd;
    cd.mutable_clipboard_data()->set_offer_id("ctl-offer-1");
    cd.mutable_clipboard_data()->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
    cd.mutable_clipboard_data()->set_data(C);
    ASSERT_EQ(client_->request(cd).error().code(), v1::ERROR_CODE_OK);
    focus(sB);
    auto fromCtl = client_->invoke("clipboard.paste");
    ASSERT_EQ(fromCtl.error().code(), v1::ERROR_CODE_OK) << fromCtl.error().message();
    ASSERT_TRUE(waitFor([&] { return received("B", C); })) << "controller text reaches the remote by explicit paste";
    // Remote -> controller: the shell asks for the current broker item.
    control(path("A.ctl"), "clip " + hex(T2));
    ASSERT_TRUE(waitFor([&] { return client_->counter("clipboard_content_fetched") == 2; }));
    v1::ClientToCore get;
    get.mutable_clipboard_request()->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
    auto got = client_->request(get);
    ASSERT_EQ(got.error().code(), v1::ERROR_CODE_OK) << got.error().message();
    EXPECT_EQ(got.clipboard_data().data(), T2);
    // With the controller in the personal zone, Work -> controller is denied.
    ASSERT_EQ(client_->invoke("policy.set", {{"key", "controller_trust_zone"}, {"value", "personal"}}).error().code(),
              v1::ERROR_CODE_OK);
    EXPECT_EQ(client_->request(get).error().code(), v1::ERROR_CODE_PERMISSION_DENIED);

    // Linux VM finding 4: an endpoint whose clipboard channel is off (the default) or from-remote only is refused
    // with the reason, never counted as delivered (the worker would drop the data).
    for (const auto dir : {v1::CLIPBOARD_DIRECTION_DISABLED, v1::CLIPBOARD_DIRECTION_FROM_REMOTE}) {
        const std::string name = dir == v1::CLIPBOARD_DIRECTION_DISABLED ? "OFF" : "RO";
        auto off = addEndpoint(name, {{"mock.record_file", path((name + ".rec").c_str())}}, {}, [&](v1::Endpoint& e) {
            e.mutable_profiles(0)->mutable_clipboard_policy()->set_direction(dir);
        });
        const std::string sOff = connect(off);
        ASSERT_TRUE(client_->waitState(sOff, v1::SESSION_STATE_CONNECTED_BACKGROUND));
        focus(sOff);
        const auto delivered = client_->counter("clipboard_paste_delivered");
        auto refused = client_->invoke("clipboard.paste");
        EXPECT_EQ(refused.error().code(), v1::ERROR_CODE_UNSUPPORTED) << name;
        EXPECT_NE(refused.error().message().find(dir == v1::CLIPBOARD_DIRECTION_DISABLED ? "is off" : "from-remote"),
                  std::string::npos)
            << refused.error().message();
        EXPECT_EQ(client_->counter("clipboard_paste_delivered"), delivered) << "a refused paste is not a delivery";
        pump(200);
        EXPECT_FALSE(received(name.c_str(), T2));
    }
    EXPECT_GE(client_->counter("clipboard_paste_refused_channel_off"), 2);
    focus(sB);

    // Controller lock clears the history; nothing is pasteable afterwards.
    core_->handleControllerLock(true);
    EXPECT_EQ(client_->invoke("clipboard.paste").error().code(), v1::ERROR_CODE_LOCKED);
    EXPECT_EQ(client_->request(get).error().code(), v1::ERROR_CODE_LOCKED);
    EXPECT_EQ(client_->request(co).error().code(), v1::ERROR_CODE_LOCKED);
    core_->handleControllerLock(false);
    focus(sB);
    EXPECT_EQ(client_->invoke("clipboard.paste").error().code(), v1::ERROR_CODE_NOT_FOUND)
        << "history is cleared on lock";

    // Diagnostics and every persisted byte are content-free.
    v1::ClientToCore diag;
    diag.mutable_get_diagnostics()->set_include_audit(true);
    diag.mutable_get_diagnostics()->set_include_logs(true);
    const std::string dump = client_->request(diag).SerializeAsString();
    stopCore();
    for (const auto& secret : {T, T2, C}) {
        EXPECT_EQ(dump.find(secret), std::string::npos) << "clipboard text in diagnostics";
        for (const auto& entry : fs::recursive_directory_iterator(data_.toStdString())) {
            if (!entry.is_regular_file())
                continue;
            std::ifstream in(entry.path(), std::ios::binary);
            const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            EXPECT_EQ(content.find(secret), std::string::npos) << "clipboard text persisted in " << entry.path();
        }
        std::lock_guard lock(g_logMutex);
        EXPECT_EQ(g_logs.find(secret), std::string::npos) << "clipboard text in logs";
    }
}

// ---------------------------------------------------------------- 6. topology / workspace API

TEST_F(CoreFeatureTest, TopologyProfilesZonesTilesPersistExportImport) {
    subscribe(false);
    auto ep = addEndpoint("tiled", {});
    auto display = [](v1::DisplayTopology* t, const char* key, int x, unsigned w, unsigned h, bool primary) {
        auto* d = t->add_displays();
        d->set_key(key);
        d->set_name(std::string("Display ") + key);
        d->set_manufacturer("RemoteWM");
        d->set_model(std::to_string(w) + "x" + std::to_string(h));
        d->set_serial(std::string("SN-") + key);
        d->mutable_geometry()->set_x(x);
        d->mutable_geometry()->set_width(w);
        d->mutable_geometry()->set_height(h);
        d->set_scale(1.0);
        d->set_primary(primary);
        d->set_refresh_mhz(60000);
    };
    v1::DisplayTopology desk;
    display(&desk, "DP-1", 0, 3440, 1440, true);
    display(&desk, "DP-2", 3440, 1920, 1080, false);

    v1::ClientToCore up;
    auto* tp = up.mutable_upsert_topology()->mutable_topology();
    tp->set_name("desk");
    *tp->mutable_topology() = desk;
    for (auto [name, key, x, w] :
         {std::tuple{"Centre/Main", "DP-1", 0.0, 0.66}, std::tuple{"Centre/Rail", "DP-1", 0.66, 0.34},
          std::tuple{"Right/Full", "DP-2", 0.0, 1.0}}) {
        auto* z = tp->add_zones();
        z->set_name(name);
        z->set_display_key(key);
        z->mutable_rect()->set_x(x);
        z->mutable_rect()->set_width(w);
        z->mutable_rect()->set_height(1.0);
    }
    auto saved = client_->request(up);
    ASSERT_EQ(saved.error().code(), v1::ERROR_CODE_OK) << saved.error().message();
    const auto profile = saved.upsert_topology().topology();
    EXPECT_EQ(profile.fingerprint().size(), 16u) << "core derives the fingerprint";
    ASSERT_EQ(profile.zones_size(), 3);
    for (const auto& z : profile.zones())
        EXPECT_EQ(z.id().size(), 16u);
    // Invalid zones are refused.
    v1::ClientToCore badZone = up;
    badZone.mutable_upsert_topology()->mutable_topology()->mutable_zones(0)->mutable_rect()->set_width(1.7);
    EXPECT_EQ(client_->request(badZone).error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);

    // A workspace laid out on that topology: zones + tiles.
    auto ws = addWorkspace("coding", {}, [&](v1::Workspace& w) {
        w.set_topology_profile_id(profile.id());
        w.set_slot(3);
        auto* z = w.add_zones();
        z->set_name("Centre/Main");
        z->set_display_key("DP-1");
        z->mutable_rect()->set_width(0.66);
        z->mutable_rect()->set_height(1.0);
        auto* t = w.add_tiles();
        t->set_endpoint_id(ep.id());
        t->mutable_rect()->set_x(0.25);
        t->mutable_rect()->set_width(0.5);
        t->mutable_rect()->set_height(0.75);
        t->set_fit_mode(v1::FIT_MODE_CONTAIN);
        t->set_z_order(4);
        t->set_label_visible(true);
    });
    ASSERT_EQ(ws.zones_size(), 1);
    ASSERT_EQ(ws.tiles_size(), 1);
    // Tiles reference zones by id: bind the tile to its zone and save again (the shell's flow).
    v1::ClientToCore bind;
    *bind.mutable_upsert_workspace()->mutable_workspace() = ws;
    bind.mutable_upsert_workspace()->mutable_workspace()->mutable_tiles(0)->set_zone_id(ws.zones(0).id());
    ws = client_->request(bind).upsert_workspace().workspace();
    EXPECT_EQ(ws.tiles(0).zone_id(), ws.zones(0).id());

    // Reporting the displays activates the matching profile.
    std::size_t mark = client_->events().size();
    v1::ClientToCore report;
    *report.mutable_report_display_topology()->mutable_topology() = desk;
    ASSERT_EQ(client_->request(report).error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(status().active_topology_profile_id(), profile.id());
    EXPECT_TRUE(client_->waitEvent(
        [&](const v1::StateEvent& e) { return e.has_topology_changed() && e.topology_changed().topology().active(); },
        mark));
    // The same monitors behind a dock (connector names change): still the desk profile.
    v1::DisplayTopology docked = desk;
    docked.mutable_displays(0)->set_key("DP-5");
    docked.mutable_displays(1)->set_key("DP-6");
    *report.mutable_report_display_topology()->mutable_topology() = docked;
    ASSERT_EQ(client_->request(report).error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(status().active_topology_profile_id(), profile.id());
    // An unknown arrangement (laptop panel) derives, stores and activates a new profile.
    v1::DisplayTopology laptop;
    display(&laptop, "eDP-1", 0, 1920, 1200, true);
    *report.mutable_report_display_topology()->mutable_topology() = laptop;
    ASSERT_EQ(client_->request(report).error().code(), v1::ERROR_CODE_OK);
    v1::ClientToCore list;
    list.mutable_list_topologies();
    auto tops = client_->request(list).list_topologies();
    ASSERT_EQ(tops.topologies_size(), 2);
    std::string laptopId;
    for (const auto& t : tops.topologies()) {
        if (t.id() == profile.id()) {
            EXPECT_FALSE(t.active());
            continue;
        }
        laptopId = t.id();
        EXPECT_TRUE(t.active());
        EXPECT_GE(t.zones_size(), 1) << "derived profile has a zone per display";
        EXPECT_EQ(t.topology().displays_size(), 1);
    }
    EXPECT_EQ(status().active_topology_profile_id(), laptopId);
    // Re-reporting it does not create a third profile; the desk layout is untouched (DISP-006).
    ASSERT_EQ(client_->request(report).error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(client_->request(list).list_topologies().topologies_size(), 2);
    auto act = client_->invoke("topology.activate", {{"name", "desk"}});
    ASSERT_EQ(act.error().code(), v1::ERROR_CODE_OK) << act.error().message();
    EXPECT_EQ(status().active_topology_profile_id(), profile.id());

    // Export, restart, and import into an empty store: profiles, zones and tiles survive.
    v1::ClientToCore ex;
    ex.mutable_export_data();
    const std::string json = client_->request(ex).export_data().json();
    EXPECT_NE(json.find("Centre/Rail"), std::string::npos);
    auto check = [&](const char* when) {
        SCOPED_TRACE(when);
        v1::ClientToCore l;
        l.mutable_list_topologies();
        auto ts = client_->request(l).list_topologies();
        const v1::TopologyProfile* d = nullptr;
        for (const auto& t : ts.topologies())
            if (t.name() == "desk")
                d = &t;
        ASSERT_NE(d, nullptr);
        EXPECT_EQ(d->id(), profile.id());
        EXPECT_EQ(d->fingerprint(), profile.fingerprint());
        ASSERT_EQ(d->zones_size(), 3);
        EXPECT_EQ(d->zones(1).name(), "Centre/Rail");
        EXPECT_DOUBLE_EQ(d->zones(1).rect().x(), 0.66);
        EXPECT_EQ(d->zones(1).id(), profile.zones(1).id());
        ASSERT_EQ(d->topology().displays_size(), 2);
        EXPECT_EQ(d->topology().displays(0).geometry().width(), 3440u);
        const auto wss = workspaces();
        ASSERT_EQ(wss.size(), 1u);
        EXPECT_EQ(wss[0].name(), "coding");
        EXPECT_EQ(wss[0].topology_profile_id(), profile.id());
        ASSERT_EQ(wss[0].zones_size(), 1);
        ASSERT_EQ(wss[0].tiles_size(), 1);
        EXPECT_EQ(wss[0].tiles(0).endpoint_id(), ep.id());
        EXPECT_EQ(wss[0].tiles(0).zone_id(), wss[0].zones(0).id());
        EXPECT_DOUBLE_EQ(wss[0].tiles(0).rect().x(), 0.25);
        EXPECT_DOUBLE_EQ(wss[0].tiles(0).rect().height(), 0.75);
        EXPECT_EQ(wss[0].tiles(0).z_order(), 4);
        EXPECT_EQ(wss[0].tiles(0).fit_mode(), v1::FIT_MODE_CONTAIN);
    };
    stopCore();
    startCore();
    check("after restart");
    stopCore();
    data_ = tmp_.path() + "/data-imported";
    startCore();
    v1::ClientToCore im;
    im.mutable_import_data()->set_json(json);
    im.mutable_import_data()->set_overwrite(true);
    auto imported = client_->request(im);
    ASSERT_EQ(imported.error().code(), v1::ERROR_CODE_OK) << imported.error().message();
    check("after import into an empty store");

    // Delete: the profile goes, the workspace stays (unbound).
    v1::ClientToCore del;
    del.mutable_delete_topology()->set_id(profile.id());
    ASSERT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_NOT_FOUND);
    const auto after = workspaces();
    ASSERT_EQ(after.size(), 1u);
    EXPECT_TRUE(after[0].topology_profile_id().empty());
    EXPECT_EQ(after[0].tiles_size(), 1);
}

// ---------------------------------------------------------------- 7. diagnostics

TEST_F(CoreFeatureTest, DiagnosticsMetricsAndRedactedBundle) {
    subscribe(false);
    const std::string host = "secret-host.corp.example", addr = "10.99.88.77", user = "s3cret-user-name",
                      clip = "CLIPBOARD-planted-secret-7788", typed = "qzjxkvw";
    const std::string ctl = path("diag.ctl");
    const std::string cred = addCredential();
    auto ep = addEndpoint(
        host, {{"mock.expect_password_sha256", passwordHash()}, {"mock.metrics_ms", "100"}, {"mock.control_file", ctl}},
        cred, [&](v1::Endpoint& e) {
            e.clear_addresses();
            e.add_addresses(addr);
            e.mutable_profiles(0)->set_username(user);
            e.mutable_profiles(0)->set_host(addr);
        });
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    focus(sid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
    for (char ch : typed) {  // "keystrokes": must never appear anywhere
        v1::ClientToCore req;
        auto* k = req.mutable_input()->mutable_keyboard();
        k->set_session_id(sid);
        k->set_keysym(static_cast<std::uint32_t>(ch));
        k->set_unicode_scalar(static_cast<std::uint32_t>(ch));
        k->set_pressed(true);
        k->set_monotonic_time_ns(frame::monotonicNowNs());
        client_->fire(req);
    }
    control(ctl, "clip " + hex(clip));
    ASSERT_TRUE(waitFor([&] { return client_->counter("clipboard_content_fetched") == 1; }));
    ASSERT_TRUE(
        waitFor([&] { return client_->counter("input_forwarded") == static_cast<std::int64_t>(typed.size()); }));
    // One worker crash so reconnect counters are non-trivial.
    ASSERT_EQ(::kill(static_cast<pid_t>(client_->session(sid)->worker_pid()), SIGKILL), 0);
    ASSERT_TRUE(waitFor(
        [&] {
            auto s = client_->session(sid);
            return s->reconnect_count() == 1 && s->state() == v1::SESSION_STATE_CONNECTED_FOCUSED;
        },
        15000));
    pump(1300);  // a full fps window

    v1::ClientToCore dg;
    dg.mutable_get_diagnostics()->set_include_audit(true);
    dg.mutable_get_diagnostics()->set_include_logs(true);
    auto d = client_->request(dg).get_diagnostics();
    ASSERT_EQ(d.session_metrics_size(), 1);
    const auto& m = d.session_metrics(0);
    EXPECT_EQ(m.session_id(), sid);
    EXPECT_EQ(m.reconnect_count(), 1u);
    EXPECT_EQ(m.worker_restarts(), 1u);
    EXPECT_GT(m.frames_relayed(), 10u);
    EXPECT_GT(m.relay_fps_x10(), 100u) << "focused mock session publishes well above 10 fps";
    EXPECT_EQ(m.input_forwarded(), typed.size());
    EXPECT_GT(m.input_route_latency_us_max(), 0u);
    EXPECT_LT(m.input_route_latency_us_avg(), 2'000'000u);
    EXPECT_EQ(m.state(), v1::SESSION_STATE_CONNECTED_FOCUSED);
    EXPECT_EQ(m.visibility(), v1::VISIBILITY_TIER_FOCUSED);
    EXPECT_GT(m.metrics().current_fps_x10(), 0u);
    EXPECT_EQ(d.counters().at("worker_restarts"), 1);
    EXPECT_NE(d.json().find("\"capabilities\""), std::string::npos) << "capability snapshot";
    EXPECT_NE(d.json().find("\"endpoint-1\""), std::string::npos) << "hosts are aliased";
    EXPECT_NE(d.json().find("\"integrity_ok\":true"), std::string::npos);

    auto scan = [&](const std::string& blob, const char* what, bool namesAllowed) {
        SCOPED_TRACE(what);
        EXPECT_EQ(blob.find(kPassword), std::string::npos) << "credential";
        EXPECT_EQ(blob.find(clip), std::string::npos) << "clipboard content";
        EXPECT_EQ(blob.find(typed), std::string::npos) << "keystrokes";
        EXPECT_EQ(blob.find(addr), std::string::npos) << "address";
        EXPECT_EQ(blob.find(user), std::string::npos) << "user name";
        if (!namesAllowed) {
            EXPECT_EQ(blob.find(host), std::string::npos) << "host name";
        }
    };
    scan(d.SerializeAsString(), "GetDiagnostics", false);
    dg.mutable_get_diagnostics()->set_include_names(true);
    const auto named = client_->request(dg).get_diagnostics();
    EXPECT_NE(named.json().find(host), std::string::npos) << "export policy may keep display names";
    scan(named.SerializeAsString(), "GetDiagnostics(include_names)", true);

    // The bundle the CLI writes (stored zip: plain bytes are searchable).
    const QString remotewm = binDir() + "/remotewm";
    if (!QFile::exists(remotewm)) {
        std::printf("[diag] remotewm CLI not built; bundle scan skipped\n");
        return;
    }
    auto readAll = [](const QString& file) {
        QFile f(file);
        return f.open(QIODevice::ReadOnly) ? f.readAll().toStdString() : std::string();
    };
    const QString zip = tmp_.path() + "/bundle.zip", zipNamed = tmp_.path() + "/bundle-named.zip";
    auto run = runProcess(remotewm, {"--socket", core_->socketPath(), "diagnostics", "collect", "--output", zip});
    ASSERT_EQ(run.exitCode, 0) << run.err;
    const std::string bundle = readAll(zip);
    ASSERT_GT(bundle.size(), 2000u);
    EXPECT_EQ(bundle.compare(0, 2, "PK"), 0);
    for (const char* member :
         {"manifest.json", "core-diagnostics.json", "session-metrics.json", "counters.json", "audit.json"})
        EXPECT_NE(bundle.find(member), std::string::npos) << member;
    EXPECT_NE(bundle.find("input_route_latency_us_avg"), std::string::npos);
    EXPECT_NE(bundle.find("endpoint-1"), std::string::npos);
    scan(bundle, "bundle", false);
    scan(run.out, "cli output", false);
    run = runProcess(
        remotewm, {"--socket", core_->socketPath(), "diagnostics", "collect", "--output", zipNamed, "--include-names"});
    ASSERT_EQ(run.exitCode, 0) << run.err;
    const std::string bundleNamed = readAll(zipNamed);
    EXPECT_NE(bundleNamed.find(host), std::string::npos);
    scan(bundleNamed, "bundle --include-names", true);
}

}  // namespace
