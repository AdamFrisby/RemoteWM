// Companion-backed features against the REAL remotewm-companion: virtual desktop projection (UC-113)
// with the real Xvnc provider and the real remotewm-vnc-worker, and the seamless agent reached
// through the companion tunnel. Tests skip when a required program is not available.
#include <QFile>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>

#include "core_fixture.h"
#include "private_desktop.h"
#include "remotewm/input/keymap.h"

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

class CompanionTest : public CoreTest {
protected:
    void TearDown() override {
        stopCompanion();
        CoreTest::TearDown();
    }
    // Runs a helper to completion while the in-process core keeps serving.
    static std::pair<int, std::string> run(const QString& program, const QStringList& args,
                                           const QByteArray& input = {}, int timeoutMs = 30000) {
        QProcess p;
        p.start(program, args);
        if (!p.waitForStarted(5000))
            return {-1, {}};
        if (!input.isEmpty())
            p.write(input);
        p.closeWriteChannel();
        waitFor([&] { return p.state() == QProcess::NotRunning; }, timeoutMs);
        if (p.state() != QProcess::NotRunning) {
            p.kill();
            p.waitForFinished(2000);
            return {-2, {}};
        }
        return {p.exitCode(), (p.readAllStandardOutput() + p.readAllStandardError()).toStdString()};
    }
    void startCompanion(const std::string& extraJson) {
        if (port_ == 0)
            port_ = freeTcpPort();
        config_ = tmp_.path() + "/companion.json";
        state_ = tmp_.path() + "/companion-state";
        std::ofstream(config_.toStdString()) << R"({"name":"endpoint-companion","listen_address":"127.0.0.1","port":)"
                                             << port_ << (extraJson.empty() ? "" : ",") << extraJson << "}";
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
    std::string enrolCode(const QString& scopes) {
        auto [rc, out] = run(binDir() + "/remotewm-companion",
                             {"enrol-code", "--scopes", scopes, "--config", config_, "--state-dir", state_});
        EXPECT_EQ(rc, 0) << out;
        const auto m = QRegularExpression(R"(valid \d+ s\): (\S+))").match(QString::fromStdString(out));
        EXPECT_TRUE(m.hasMatch()) << out;
        return m.captured(1).toStdString();
    }
    // Enrols through the core API; returns the relay / companion id (bytes).
    std::string enrol(const QString& scopes, const std::vector<std::string>& expect) {
        v1::ClientToCore req;
        auto* en = req.mutable_relay_enrol();
        en->set_name("ws-companion");
        en->set_address("127.0.0.1:" + std::to_string(port_));
        en->mutable_code()->set_secret(enrolCode(scopes));
        en->mutable_code()->set_sensitive(true);
        for (const auto& s : expect)
            en->add_scopes(s);
        auto r = client_->request(req, 20000);
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        EXPECT_EQ(r.relay_enrol().missing_scopes_size(), 0);
        return r.relay_enrol().relay().id();
    }
    std::optional<v1::Projection> projection(const std::string& id) {
        v1::ClientToCore req;
        req.mutable_list_projections();
        for (const auto& p : client_->request(req).list_projections().projections())
            if (p.id() == id)
                return p;
        return std::nullopt;
    }
    bool waitProjection(const std::string& id, v1::ProjectionState state, int timeoutMs = 45000) {
        return waitFor(
            [&] {
                auto p = projection(id);
                return p && p->state() == state;
            },
            timeoutMs);
    }
    std::string describe(const std::string& id) {
        auto p = projection(id);
        if (!p)
            return "<gone>";
        return v1::ProjectionState_Name(p->state()) + " detail=" + p->state_detail() +
               " error=" + p->last_error().message();
    }
    static std::string uuid(const std::string& bytes) { return Uuid::fromBytes(bytes)->toString(); }
    static bool prerequisites(std::string* missing) {
        for (const char* f : {"/remotewm-companion", "/remotewm-vnc-worker"})
            if (!QFile::exists(binDir() + f))
                return *missing = std::string(f) + " not built", false;
        for (const char* p : {"Xvnc", "vncpasswd", "xterm"})
            if (!haveProgram(p))
                return *missing = std::string(p) + " not installed", false;
        return true;
    }
    std::string outputName() const {
        return "remotewmct" + std::to_string(QCoreApplication::applicationPid()) + suffix_;
    }
    static std::string outputsJson(const std::string& output) {
        return R"("projection":{"outputs":[{"name":")" + output +
               R"(","session_command":["xterm","-bg","white","-fg","black","-geometry","100x30+0+0"]}]})";
    }
    static bool outputAlive(const std::string& output) {
        return std::system(("pgrep -f 'Xvn[c].*RemoteWM " + output + "( |$)' >/dev/null 2>&1").c_str()) == 0;
    }
    // Companion with one Xvnc output, enrolled with the projection scopes and associated with a
    // new endpoint; the output's desktop is enumerated. Returns false (after failing) on any error.
    bool setUpProjectionEndpoint(v1::Endpoint* ep, v1::VirtualDesktop* desktop, std::string* companionId = nullptr) {
        startCompanion(outputsJson(outputName()));
        if (HasFatalFailure())
            return false;
        *ep = addEndpoint("ws" + suffix_, {});
        const std::string relay = enrol("health,projection", {"projection"});
        if (relay.size() != 16)
            return false;
        ep->set_companion_id(relay);
        v1::ClientToCore up;
        *up.mutable_upsert_endpoint()->mutable_endpoint() = *ep;
        if (client_->request(up).error().code() != v1::ERROR_CODE_OK)
            return false;
        if (companionId) {
            v1::ClientToCore list;
            list.mutable_list_relays();
            for (const auto& r : client_->request(list).list_relays().relays())
                if (r.id() == relay)
                    *companionId = r.companion_id();
        }
        return refreshDesktops(*ep, desktop) == 1;
    }
    int refreshDesktops(const v1::Endpoint& ep, v1::VirtualDesktop* desktop = nullptr) {
        v1::ClientToCore req;
        req.mutable_list_virtual_desktops()->set_endpoint_id(ep.id());
        req.mutable_list_virtual_desktops()->set_refresh(true);
        auto r = client_->request(req, 20000);
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        if (desktop && r.list_virtual_desktops().desktops_size() == 1)
            *desktop = r.list_virtual_desktops().desktops(0);
        return r.list_virtual_desktops().desktops_size();
    }
    std::string publish(const v1::Endpoint& ep, const v1::VirtualDesktop& desktop, const std::string& alias) {
        auto pub = client_->invoke("projection.publish", {{"endpoint", uuid(ep.id())},
                                                          {"desktop", desktop.display_name()},
                                                          {"alias", alias},
                                                          {"width", "800"},
                                                          {"height", "600"}});
        EXPECT_EQ(pub.error().code(), v1::ERROR_CODE_OK) << pub.error().message();
        if (pub.error().code() != v1::ERROR_CODE_OK)
            return {};
        return Uuid::parse(pub.invoke_command().result().at("projection"))->toBytes();
    }
    std::string suffix_;

    quint16 port_ = 0;
    QString config_, state_;
    std::unique_ptr<QProcess> companion_;
};

TEST_F(CompanionTest, PublishVirtualDesktopThroughRealCompanionXvncAndVncWorker) {
    for (const char* f : {"/remotewm-companion", "/remotewm-vnc-worker"})
        if (!QFile::exists(binDir() + f))
            GTEST_SKIP() << f << " not built";
    for (const char* p : {"Xvnc", "vncpasswd", "xterm"})
        if (!haveProgram(p))
            GTEST_SKIP() << p << " not installed";
    ASSERT_EQ(client_->request(subscribeRequest(true)).error().code(), v1::ERROR_CODE_OK);
    const std::string output = "remotewmct" + std::to_string(QCoreApplication::applicationPid());
    const std::string outputs =
        R"("projection":{"outputs":[{"name":")" + output +
        R"(","session_command":["xterm","-bg","white","-fg","black","-geometry","100x30+0+0"]}]})";
    auto outputAlive = [&] {
        return std::system(("pgrep -f 'Xvn[c].*RemoteWM " + output + "' >/dev/null 2>&1").c_str()) == 0;
    };
    startCompanion(outputs);
    if (HasFatalFailure())
        return;

    // An endpoint without a companion: honest "unsupported", no invented desktops.
    auto ep = addEndpoint("ws", {});
    {
        v1::ClientToCore req;
        req.mutable_list_virtual_desktops()->set_endpoint_id(ep.id());
        auto r = client_->request(req, 15000);
        ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        EXPECT_EQ(r.list_virtual_desktops().desktops_size(), 0);
        ASSERT_EQ(r.list_virtual_desktops().endpoints_size(), 1);
        EXPECT_NE(r.list_virtual_desktops().endpoints(0).unsupported_reason().find("no companion"), std::string::npos);
    }
    // Enrol and associate through the CLI (`remotewm companion enrol` is the relay enrolment plus scopes).
    const bool haveCli = QFile::exists(binDir() + "/remotewm");
    const QStringList cli{"--socket", core_->socketPath()};
    if (haveCli) {
        // A code that grants less than asked is reported (and still enrolled).
        auto [shortRc, shortOut] =
            run(binDir() + "/remotewm",
                cli + QStringList{"companion", "enrol", "127.0.0.1:" + QString::number(port_), "--code-stdin",
                                  "--scopes", "health,projection", "--name", "ws-companion"},
                QByteArray::fromStdString(enrolCode("health")) + "\n");
        EXPECT_NE(shortRc, 0) << shortOut;
        EXPECT_NE(shortOut.find("vdesktop.project"), std::string::npos) << shortOut;
        auto [rc, out] =
            run(binDir() + "/remotewm",
                cli + QStringList{"companion", "enrol", "127.0.0.1:" + QString::number(port_), "--code-stdin",
                                  "--scopes", "health,projection", "--name", "ws-companion"},
                QByteArray::fromStdString(enrolCode("health,projection")) + "\n");
        ASSERT_EQ(rc, 0) << out;
        EXPECT_NE(out.find("Enrolled companion ws-companion"), std::string::npos) << out;
        auto [arc, aout] =
            run(binDir() + "/remotewm", cli + QStringList{"endpoint", "companion", "ws", "ws-companion"});
        ASSERT_EQ(arc, 0) << aout;
        EXPECT_NE(aout.find("vdesktop.project"), std::string::npos) << aout;
        auto [lrc, lout] = run(binDir() + "/remotewm", cli + QStringList{"relay", "list"});
        EXPECT_EQ(lrc, 0);
        EXPECT_NE(lout.find("ws-companion"), std::string::npos) << "the relay commands see the same store: " << lout;
    } else {
        const std::string companionId = enrol("health,projection", {"projection"});
        ASSERT_EQ(companionId.size(), 16u);
        ep.set_companion_id(companionId);
        v1::ClientToCore req;
        *req.mutable_upsert_endpoint()->mutable_endpoint() = ep;
        ASSERT_EQ(client_->request(req).error().code(), v1::ERROR_CODE_OK);
    }
    {
        v1::ClientToCore req;
        req.mutable_get_endpoint()->set_id(ep.id());
        ep = client_->request(req).get_endpoint().endpoint();
        ASSERT_EQ(ep.companion_id().size(), 16u);
        const auto& scopes = ep.status().companion_scopes();
        EXPECT_NE(std::find(scopes.begin(), scopes.end(), "vdesktop.project"), scopes.end());
    }

    // Enumeration: descriptor, mode label, permission state; then served from the cache.
    v1::VirtualDesktop desktop;
    {
        v1::ClientToCore req;
        req.mutable_list_virtual_desktops()->set_endpoint_id(ep.id());
        req.mutable_list_virtual_desktops()->set_refresh(true);
        auto r = client_->request(req, 20000);
        ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        const auto& l = r.list_virtual_desktops();
        ASSERT_EQ(l.desktops_size(), 1) << l.endpoints(0).unsupported_reason() << l.endpoints(0).error().message();
        desktop = l.desktops(0);
        EXPECT_EQ(desktop.endpoint_id(), ep.id());
        EXPECT_EQ(desktop.mode(), v1::DESKTOP_PROJECTION_MODE_DEDICATED_VIRTUAL_OUTPUT);
        EXPECT_EQ(desktop.mode_label(), "Dedicated virtual output");
        EXPECT_EQ(desktop.permission_state(), "granted");
        EXPECT_FALSE(desktop.changes_physical_console());
        EXPECT_GT(desktop.last_observed_unix_ms(), 0);
        ASSERT_EQ(l.endpoints_size(), 1);
        EXPECT_FALSE(l.endpoints(0).from_cache());
        EXPECT_EQ(l.endpoints(0).project_permission(), "granted");
        EXPECT_EQ(l.endpoints(0).best_mode_label(), "Dedicated virtual output");
        EXPECT_TRUE(l.capabilities().requires_companion());

        req.mutable_list_virtual_desktops()->set_refresh(false);
        auto cached = client_->request(req, 5000);
        ASSERT_EQ(cached.list_virtual_desktops().desktops_size(), 1);
        EXPECT_TRUE(cached.list_virtual_desktops().endpoints(0).from_cache());
        EXPECT_EQ(cached.list_virtual_desktops().desktops(0).last_observed_unix_ms(), desktop.last_observed_unix_ms());
    }
    EXPECT_FALSE(outputAlive()) << "enumerating must not start anything on the endpoint";
    if (haveCli) {
        auto [rc, out] = run(binDir() + "/remotewm", cli + QStringList{"endpoint", "desktops", "ws"});
        EXPECT_EQ(rc, 0) << out;
        EXPECT_NE(out.find("Dedicated virtual output"), std::string::npos) << out;
        EXPECT_NE(out.find(desktop.display_name()), std::string::npos) << out;
    }

    // Active-only needs an explicit confirmation, and a requested mode is never substituted.
    {
        v1::ClientToCore up;
        auto* p = up.mutable_upsert_projection()->mutable_projection();
        p->set_endpoint_id(ep.id());
        p->set_virtual_desktop_id(desktop.id());
        p->set_alias("active-only attempt");
        p->set_requested_mode(v1::DESKTOP_PROJECTION_MODE_ACTIVE_ONLY);
        auto created = client_->request(up);
        ASSERT_EQ(created.error().code(), v1::ERROR_CODE_OK) << created.error().message();
        const std::string pid = created.upsert_projection().projection().id();
        EXPECT_EQ(created.upsert_projection().projection().state(), v1::PROJECTION_STATE_READY);
        auto refused = client_->invoke("projection.publish", {{"projection", uuid(pid)}});
        EXPECT_EQ(refused.error().code(), v1::ERROR_CODE_PERMISSION_DENIED);
        EXPECT_NE(refused.error().message().find("confirm=true"), std::string::npos) << refused.error().message();
        EXPECT_EQ(projection(pid)->state(), v1::PROJECTION_STATE_READY);
        auto confirmed = client_->invoke("projection.publish", {{"projection", uuid(pid)}, {"confirm", "true"}});
        ASSERT_EQ(confirmed.error().code(), v1::ERROR_CODE_OK) << confirmed.error().message();
        ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_ERROR)) << describe(pid);
        EXPECT_NE(projection(pid)->last_error().message().find("never substituted"), std::string::npos)
            << describe(pid);
        EXPECT_TRUE(projection(pid)->session_id().empty());
        EXPECT_FALSE(outputAlive()) << "a refused mode must not start the output";
        v1::ClientToCore del;
        del.mutable_delete_projection()->set_id(pid);
        ASSERT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_OK);
    }

    // Publish: enumerate -> prove -> start -> tunnel -> ordinary VNC worker with the one-time password.
    const std::size_t mark = client_->events().size();
    std::string pid;
    if (haveCli) {  // remotewm projection publish ... --wait: end to end through the CLI
        auto [rc, out] = run(
            binDir() + "/remotewm",
            cli + QStringList{"--json", "projection", "publish", "ws", QString::fromStdString(desktop.display_name()),
                              "--name", "ws / build", "--size", "800x600", "--wait", "--timeout", "60"},
            {}, 70000);
        ASSERT_EQ(rc, 0) << out;
        const auto m = QRegularExpression(R"re("id"\s*:\s*"([0-9a-f-]{36})")re").match(QString::fromStdString(out));
        ASSERT_TRUE(m.hasMatch()) << out;
        pid = Uuid::parse(m.captured(1).toStdString())->toBytes();
        auto [lrc, lout] = run(binDir() + "/remotewm", cli + QStringList{"projection", "list"});
        EXPECT_EQ(lrc, 0);
        EXPECT_NE(lout.find("ws / build"), std::string::npos) << lout;
        EXPECT_NE(lout.find("live"), std::string::npos) << lout;
    } else {
        auto pub = client_->invoke("projection.publish", {{"endpoint", "ws"},
                                                          {"desktop", desktop.display_name()},
                                                          {"alias", "ws / build"},
                                                          {"width", "800"},
                                                          {"height", "600"}});
        ASSERT_EQ(pub.error().code(), v1::ERROR_CODE_OK) << pub.error().message();
        EXPECT_EQ(pub.invoke_command().result().at("status"), "starting");
        pid = Uuid::parse(pub.invoke_command().result().at("projection"))->toBytes();
    }
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_LIVE)) << describe(pid);
    auto live = *projection(pid);
    EXPECT_EQ(live.alias(), "ws / build");
    EXPECT_EQ(live.negotiated_mode(), v1::DESKTOP_PROJECTION_MODE_DEDICATED_VIRTUAL_OUTPUT);
    EXPECT_EQ(live.transport(), v1::PROTOCOL_COMPANION_RFB);
    EXPECT_EQ(live.endpoint_id(), ep.id());
    EXPECT_FALSE(live.surface_id().empty());
    ASSERT_FALSE(live.session_id().empty());
    const std::string sid = live.session_id();
    auto s = client_->session(sid);
    ASSERT_TRUE(s.has_value());
    EXPECT_EQ(s->projection_id(), pid) << "the session is tagged as a projection of the endpoint";
    EXPECT_EQ(s->endpoint_id(), ep.id());
    EXPECT_TRUE(s->state() == v1::SESSION_STATE_CONNECTED_BACKGROUND ||
                s->state() == v1::SESSION_STATE_OUTPUT_SUPPRESSED)
        << v1::SessionState_Name(s->state());
    EXPECT_TRUE(outputAlive());
    // Lifecycle states were published as StateEvents.
    for (auto want : {v1::PROJECTION_STATE_STARTING, v1::PROJECTION_STATE_LIVE})
        EXPECT_TRUE(client_->waitEvent(
            [&](const v1::StateEvent& e) {
                return e.has_projection_changed() && e.projection_changed().projection().id() == pid &&
                       e.projection_changed().projection().state() == want;
            },
            mark, 2000))
            << v1::ProjectionState_Name(want);
    // The endpoint's own session is not this one: the endpoint itself is still not connected.
    {
        v1::ClientToCore req;
        req.mutable_get_endpoint()->set_id(ep.id());
        const auto e = client_->request(req).get_endpoint().endpoint();
        for (const auto& id : e.status().session_ids())
            EXPECT_NE(id, sid);
    }
    // Pixels: the surface is tagged with the projection and shows the xterm (white on the root).
    ASSERT_GE(s->surfaces_size(), 1);
    EXPECT_EQ(s->surfaces(0).projection_id(), pid);
    bool nonBlank = false;
    EXPECT_TRUE(waitFor(
        [&] {
            auto cur = client_->session(sid);
            if (!cur || cur->surfaces_size() == 0)
                return false;
            auto reader = client_->openRing(cur->surfaces(cur->surfaces_size() - 1));
            if (!reader)
                return false;
            auto v = reader->acquireLatest(frame::AcquireMode::AllowRepeat);
            if (!v)
                return false;
            const auto first = v->pixels[0];
            for (std::size_t i = 0; i < v->pixels.size(); i += 1021)
                nonBlank = nonBlank || v->pixels[i] != first;
            reader->release();
            return nonBlank;
        },
        20000))
        << "projection must deliver non-blank frames";
    // The one-time password went to the worker only: nothing in the vault / credential table.
    EXPECT_EQ(client_->counter("projection_passwords_delivered"), 1);
    EXPECT_EQ(client_->counter("credentials_delivered"), 0);
    EXPECT_EQ(client_->counter("credentials_stored"), 0);
    {
        v1::ClientToCore req;
        req.mutable_list_credentials();
        EXPECT_EQ(client_->request(req).list_credentials().credentials_size(), 0);
    }

    // Focus + input like any other tile.
    if (haveCli) {
        auto [rc, out] = run(binDir() + "/remotewm", cli + QStringList{"projection", "focus", "ws / build"});
        ASSERT_EQ(rc, 0) << out;
    } else {
        auto foc = client_->invoke("projection.focus", {{"projection", "ws / build"}});
        ASSERT_EQ(foc.error().code(), v1::ERROR_CODE_OK) << foc.error().message();
    }
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
    EXPECT_TRUE(client_->session(sid)->input_enabled());
    const auto fwd = client_->counter("input_forwarded");
    {
        v1::ClientToCore in;
        auto* ptr = in.mutable_input()->mutable_pointer();
        ptr->set_session_id(sid);
        ptr->set_x(100);
        ptr->set_y(100);
        client_->fire(in);
    }
    EXPECT_TRUE(waitFor([&] { return client_->counter("input_forwarded") == fwd + 1; }));

    // Stop: only the transport closes; the output and its applications survive.
    if (haveCli) {
        auto [rc, out] = run(binDir() + "/remotewm", cli + QStringList{"projection", "stop", "ws / build"});
        ASSERT_EQ(rc, 0) << out;
        EXPECT_NE(out.find("output: kept"), std::string::npos) << out;
    } else {
        auto stop = client_->invoke("projection.stop", {{"projection", uuid(pid)}});
        ASSERT_EQ(stop.error().code(), v1::ERROR_CODE_OK) << stop.error().message();
        EXPECT_EQ(stop.invoke_command().result().at("output"), "kept");
    }
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_STOPPED, 10000)) << describe(pid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
    pump(1500);
    EXPECT_TRUE(outputAlive()) << "stop must leave the virtual output and its applications running";
    EXPECT_EQ(std::system(("pgrep -f 'xter[m].*-bg white' >/dev/null 2>&1")), 0) << "applications must survive a stop";

    // Publish again: revalidated and re-attached with a fresh one-time password, same session id.
    auto again = client_->invoke("projection.publish", {{"projection", "ws / build"}});
    ASSERT_EQ(again.error().code(), v1::ERROR_CODE_OK) << again.error().message();
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_LIVE)) << describe(pid);
    EXPECT_EQ(projection(pid)->session_id(), sid);
    EXPECT_EQ(client_->counter("projection_passwords_delivered"), 2);

    // Destroying the output is a separate, explicitly confirmed request.
    auto noConfirm = client_->invoke("projection.stop", {{"projection", uuid(pid)}, {"destroy", "true"}});
    EXPECT_EQ(noConfirm.error().code(), v1::ERROR_CODE_PERMISSION_DENIED);
    EXPECT_EQ(projection(pid)->state(), v1::PROJECTION_STATE_LIVE);
    auto destroy =
        client_->invoke("projection.stop", {{"projection", uuid(pid)}, {"destroy", "true"}, {"confirm", "true"}});
    ASSERT_EQ(destroy.error().code(), v1::ERROR_CODE_OK) << destroy.error().message();
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_STOPPED, 10000));
    EXPECT_TRUE(waitFor([&] { return !outputAlive(); }, 15000)) << "destroy must remove the virtual output";

    // The source disappears (the operator renamed the output): Unbound, never a fallback to
    // whatever desktop exists now.
    stopCompanion();
    std::string renamed = outputs;
    renamed.replace(renamed.find(output), output.size(), output + "x");
    startCompanion(renamed);
    if (HasFatalFailure())
        return;
    auto rebind = client_->invoke("projection.publish", {{"projection", uuid(pid)}});
    ASSERT_EQ(rebind.error().code(), v1::ERROR_CODE_OK) << rebind.error().message();
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_UNBOUND)) << describe(pid);
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_OFFLINE);
    pump(500);
    EXPECT_NE(std::system(("pgrep -f 'Xvn[c].*RemoteWM " + output + "x' >/dev/null 2>&1").c_str()), 0)
        << "an unbound projection must not start some other desktop";

    // Delete: definition and transport session go away.
    const std::size_t delMark = client_->events().size();
    v1::ClientToCore del;
    del.mutable_delete_projection()->set_id(pid);
    ASSERT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_OK);
    EXPECT_FALSE(projection(pid).has_value());
    EXPECT_FALSE(client_->session(sid).has_value());
    EXPECT_TRUE(client_->waitEvent(
        [&](const v1::StateEvent& e) { return e.has_projection_changed() && e.projection_changed().removed(); },
        delMark));
}

// ---------------------------------------------------------------- projection robustness

// A projection whose transport is lost is revalidated and re-attached by core itself, a bounded
// number of times; a source that cannot be proven any more ends UNBOUND, never on another desktop.
TEST_F(CompanionTest, StaleProjectionIsReattachedWithBoundedRetriesAndUnboundWhenTheSourceIsGone) {
    std::string missing;
    if (!prerequisites(&missing))
        GTEST_SKIP() << missing;
    suffix_ = "r";
    stopCore();
    tune_ = [](core::Options& o) {
        o.projectionReattachAttempts = 4;
        o.projectionReattachBaseMs = 400;  // 0.4, 0.8, 1.6, 3.2 s
        o.relayTimeoutMs = 3000;
    };
    startCore();
    if (HasFatalFailure())
        return;
    ASSERT_EQ(client_->request(subscribeRequest(true)).error().code(), v1::ERROR_CODE_OK);
    v1::Endpoint ep;
    v1::VirtualDesktop desktop;
    ASSERT_TRUE(setUpProjectionEndpoint(&ep, &desktop));
    const std::string pid = publish(ep, desktop, "reattach me");
    ASSERT_FALSE(pid.empty());
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_LIVE)) << describe(pid);
    const std::string sid = projection(pid)->session_id();
    EXPECT_EQ(projection(pid)->reattach_max_attempts(), 4u);
    EXPECT_EQ(projection(pid)->reattach_attempt(), 0u);
    EXPECT_EQ(client_->counter("projection_passwords_delivered"), 1);

    // 1. The companion goes away: STALE, and core starts trying on its own.
    std::size_t mark = client_->events().size();
    stopCompanion();
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_STALE, 20000)) << describe(pid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
    ASSERT_TRUE(waitFor(
        [&] {
            return client_->counter("projection_reattach_attempts") >= 1 && projection(pid)->reattach_attempt() >= 1;
        },
        10000))
        << describe(pid);
    EXPECT_EQ(projection(pid)->state(), v1::PROJECTION_STATE_STALE)
        << "an unreachable companion keeps the projection STALE";
    // ...and it comes back in time: revalidated, re-attached with a fresh one-time password, same session.
    startCompanion(outputsJson(outputName()));
    if (HasFatalFailure())
        return;
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_LIVE, 60000)) << describe(pid);
    EXPECT_EQ(projection(pid)->session_id(), sid);
    EXPECT_EQ(projection(pid)->reattach_attempt(), 0u);
    EXPECT_EQ(client_->counter("projection_reattaches"), 1);
    EXPECT_EQ(client_->counter("projection_passwords_delivered"), 2);
    EXPECT_EQ(client_->counter("credentials_delivered"), 0);
    EXPECT_TRUE(outputAlive(outputName()));
    for (auto want : {v1::PROJECTION_STATE_STALE, v1::PROJECTION_STATE_STARTING, v1::PROJECTION_STATE_LIVE})
        EXPECT_TRUE(client_->waitEvent(
            [&](const v1::StateEvent& e) {
                return e.has_projection_changed() && e.projection_changed().projection().id() == pid &&
                       e.projection_changed().projection().state() == want;
            },
            mark, 2000))
            << v1::ProjectionState_Name(want);
    {  // pixels flow again
        bool frame = false;
        EXPECT_TRUE(waitFor(
            [&] {
                auto cur = client_->session(sid);
                if (!cur || cur->surfaces_size() == 0)
                    return false;
                auto reader = client_->openRing(cur->surfaces(cur->surfaces_size() - 1));
                if (!reader)
                    return false;
                auto v = reader->acquireLatest(frame::AcquireMode::AllowRepeat);
                frame = v.has_value();
                if (v)
                    reader->release();
                return frame;
            },
            20000));
    }

    // 2. The companion stays away: exactly the configured number of attempts, then core gives up
    //    (STALE, explicit publish needed) and says so.
    const auto attemptsBefore = client_->counter("projection_reattach_attempts");
    mark = client_->events().size();
    stopCompanion();
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_STALE, 20000)) << describe(pid);
    ASSERT_TRUE(waitFor([&] { return client_->counter("projection_reattach_exhausted") == 1; }, 40000))
        << describe(pid);
    EXPECT_EQ(client_->counter("projection_reattach_attempts"), attemptsBefore + 4);
    {
        const auto p = *projection(pid);
        EXPECT_EQ(p.state(), v1::PROJECTION_STATE_STALE);
        EXPECT_NE(p.state_detail().find("gave up after 4 attempts"), std::string::npos) << p.state_detail();
        EXPECT_EQ(p.reattach_attempt(), 0u);
    }
    EXPECT_TRUE(client_->waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_notification() &&
                   e.notification().text().find("could not be re-attached") != std::string::npos;
        },
        mark, 2000));
    pump(2500);
    EXPECT_EQ(client_->counter("projection_reattach_attempts"), attemptsBefore + 4)
        << "bounded: nothing is tried after giving up";

    // 3. The companion returns, but the operator renamed the output: the source cannot be proven.
    //    Hearing from the companion again starts a new round, which ends UNBOUND.
    startCompanion(outputsJson(outputName() + "x"));
    if (HasFatalFailure())
        return;
    EXPECT_EQ(refreshDesktops(ep), 1);
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_UNBOUND, 30000)) << describe(pid);
    EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_OFFLINE);
    EXPECT_EQ(client_->counter("projection_reattaches"), 1);
    pump(1500);
    EXPECT_FALSE(outputAlive(outputName() + "x")) << "an unbound projection must not attach some other desktop";
    EXPECT_EQ(projection(pid)->state(), v1::PROJECTION_STATE_UNBOUND)
        << "UNBOUND is final until the user publishes again";
    EXPECT_FALSE(projection(pid)->ready_but_inactive());
}

// Core shutdown detaches cleanly: the companion is asked to stop the projection's transport
// (not the output), instead of merely losing the tunnel.
TEST_F(CompanionTest, CoreShutdownAsksTheCompanionToDetachAndKeepsTheOutput) {
    std::string missing;
    if (!prerequisites(&missing))
        GTEST_SKIP() << missing;
    suffix_ = "d";
    ASSERT_EQ(client_->request(subscribeRequest(true)).error().code(), v1::ERROR_CODE_OK);
    v1::Endpoint ep;
    v1::VirtualDesktop desktop;
    std::string companionId;
    ASSERT_TRUE(setUpProjectionEndpoint(&ep, &desktop, &companionId));
    ASSERT_FALSE(companionId.empty());
    const std::string pid = publish(ep, desktop, "detach me");
    ASSERT_FALSE(pid.empty());
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_LIVE)) << describe(pid);
    ASSERT_TRUE(outputAlive(outputName()));

    // What the companion itself says about our projection, asked with the controller identity
    // core stored (the same store, opened read-only by this test).
    auto companionView = [&]() -> std::optional<companion_client::ProjectionInfo> {
        companion_client::CompanionStore store(fs::path(data_.toStdString()) / "companion");
        if (!store.open("test"))
            return std::nullopt;
        auto client = store.clientFor(companionId);
        if (!client)
            return std::nullopt;
        auto status = client->projectionStatus();
        if (!status)
            return std::nullopt;
        for (const auto& p : status->projections)
            if (p.projection.value.toBytes() == pid)
                return p;
        return std::nullopt;
    };
    auto before = companionView();
    ASSERT_TRUE(before.has_value());
    EXPECT_EQ(before->state, companion_client::ProjectionLifecycle::Live);
    EXPECT_GE(before->openTunnels, 1u);

    std::size_t logMark = 0;
    {
        std::lock_guard lock(g_logMutex);
        logMark = g_logs.size();
    }
    QElapsedTimer timer;
    timer.start();
    stopCore();
    EXPECT_LT(timer.elapsed(), 15000);
    {
        std::lock_guard lock(g_logMutex);
        const auto at = g_logs.find("projection.detached_at_shutdown", logMark);
        ASSERT_NE(at, std::string::npos);
        EXPECT_NE(g_logs.find("\"asked\":\"1\",\"confirmed\":\"1\"", at), std::string::npos) << g_logs.substr(at, 300);
    }
    auto after = companionView();
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->state, companion_client::ProjectionLifecycle::Stopped) << companion_client::toString(after->state);
    EXPECT_EQ(after->openTunnels, 0u);
    pump(1000);
    EXPECT_TRUE(outputAlive(outputName())) << "a shutdown detach must leave the virtual output running";

    // The next core start publishes it again without any clean-up.
    startCore();
    if (HasFatalFailure())
        return;
    EXPECT_EQ(projection(pid)->state(), v1::PROJECTION_STATE_UNAVAILABLE);
    auto again = client_->invoke("projection.publish", {{"projection", uuid(pid)}});
    ASSERT_EQ(again.error().code(), v1::ERROR_CODE_OK) << again.error().message();
    ASSERT_TRUE(waitProjection(pid, v1::PROJECTION_STATE_LIVE)) << describe(pid);

    // A companion that is gone does not hold the shutdown up beyond the configured bound.
    stopCompanion();
    timer.restart();
    stopCore();
    EXPECT_LT(timer.elapsed(), 12000);
    startCompanion(outputsJson(outputName()));  // TearDown-independent clean-up of the output
    if (HasFatalFailure())
        return;
    startCore();
    if (HasFatalFailure())
        return;
    auto destroy =
        client_->invoke("projection.stop", {{"projection", uuid(pid)}, {"destroy", "true"}, {"confirm", "true"}});
    EXPECT_EQ(destroy.error().code(), v1::ERROR_CODE_OK) << destroy.error().message();
    EXPECT_TRUE(waitFor([&] { return !outputAlive(outputName()); }, 15000));
}

// ---------------------------------------------------------------- relay -> companion store migration

// A data directory written before CompanionStore existed (<data-dir>/relay/: controller-key.pem,
// controller-cert.pem, relays.json) is migrated exactly once: same controller identity (so the
// companion still knows us), same pin, same scopes, the user's relay name kept.
TEST_F(CompanionTest, LegacyRelayStoreIsMigratedOnceKeepingIdentityPinsAndNames) {
    if (!QFile::exists(binDir() + "/remotewm-companion"))
        GTEST_SKIP() << "remotewm-companion not built";
    startCompanion({});
    if (HasFatalFailure())
        return;
    // An enrolment made with a controller identity that then only exists in the legacy layout.
    const fs::path gen = fs::path(tmp_.path().toStdString()) / "legacy-gen";
    companion_client::CompanionStore source(gen);
    ASSERT_TRUE(source.open("legacy-controller").has_value());
    companion_client::CompanionAddress address;
    address.host = "127.0.0.1";
    address.port = port_;
    auto record = source.enrolAndStore(enrolCode("health,relay.wake"), address);
    ASSERT_TRUE(record.has_value()) << record.error().message;
    const std::string controllerFingerprint = source.controllerFingerprint();
    auto slurp = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    const std::string keyPem = slurp(gen / "controller_key.pem"), certPem = slurp(gen / "controller_cert.pem");
    ASSERT_FALSE(keyPem.empty());

    stopCore();
    data_ = tmp_.path() + "/data-legacy";
    const fs::path data(data_.toStdString()), legacy = data / "relay", migrated = data / "companion";
    fs::create_directories(legacy);
    fs::permissions(data, fs::perms::owner_all);
    fs::permissions(legacy, fs::perms::owner_all);
    auto writePrivate = [](const fs::path& p, const std::string& text) {
        std::ofstream(p, std::ios::binary) << text;
        fs::permissions(p, fs::perms::owner_read | fs::perms::owner_write);
    };
    writePrivate(legacy / "controller-key.pem", keyPem);
    writePrivate(legacy / "controller-cert.pem", certPem);
    std::string scopes;
    for (auto s : record->grantedScopes)
        scopes += std::string(scopes.empty() ? "" : ",") + "\"" + companion_client::toString(s) + "\"";
    const std::string relaysJson =
        R"({"relays":[{"name":"attic relay","companion_id":")" + record->companionId + R"(","companion_name":")" +
        record->name + R"(","host":"127.0.0.1","port":)" + std::to_string(port_) + R"(,"pinned_fingerprint_sha256":")" +
        record->fingerprint + R"(","scopes":[)" + scopes +
        R"(],"enrolled_unix_ms":1700000000000},)"
        R"({"name":"no pin","companion_id":"11111111-2222-3333-4444-555555555555","host":"10.0.0.9","port":7}]})";
    writePrivate(legacy / "relays.json", relaysJson);
    ASSERT_FALSE(fs::exists(migrated));

    std::size_t logMark = 0;
    {
        std::lock_guard lock(g_logMutex);
        logMark = g_logs.size();
    }
    startCore();
    if (HasFatalFailure())
        return;
    auto relays = [&] {
        v1::ClientToCore list;
        list.mutable_list_relays();
        return client_->request(list).list_relays();
    };
    auto modeOf = [](const fs::path& p) { return static_cast<unsigned>(fs::status(p).permissions()) & 0777u; };
    std::string relayId;
    {
        const auto l = relays();
        ASSERT_EQ(l.relays_size(), 1) << "the record without a pin is not carried over";
        const auto& r = l.relays(0);
        relayId = r.id();
        EXPECT_EQ(r.name(), "attic relay") << "the user's relay name";
        EXPECT_EQ(r.companion_id(), record->companionId);
        EXPECT_EQ(r.companion_name(), record->name);
        EXPECT_EQ(r.address(), "127.0.0.1:" + std::to_string(port_));
        EXPECT_EQ(r.fingerprint_sha256(), record->fingerprint) << "the pin";
        EXPECT_EQ(r.enrolled_unix_ms(), 1700000000000);
        const std::vector<std::string> got(r.scopes().begin(), r.scopes().end());
        EXPECT_NE(std::find(got.begin(), got.end(), "relay.wake"), got.end());
        EXPECT_EQ(got.size(), record->grantedScopes.size());
        EXPECT_EQ(l.controller_fingerprint_sha256(), controllerFingerprint)
            << "the controller identity is kept, not regenerated";
    }
    // The new layout: private files, the very same key.
    EXPECT_EQ(modeOf(migrated), 0700u);
    for (const char* f : {"controller_key.pem", "controller_cert.pem", "companions.json"}) {
        ASSERT_TRUE(fs::exists(migrated / f)) << f;
        EXPECT_EQ(modeOf(migrated / f), 0600u) << f;
    }
    EXPECT_EQ(slurp(migrated / "controller_key.pem"), keyPem);
    EXPECT_TRUE(fs::exists(legacy / "relays.json")) << "the legacy directory is left alone";
    {
        std::lock_guard lock(g_logMutex);
        EXPECT_NE(g_logs.find("companion.legacy_relay_store_migrated", logMark), std::string::npos);
        EXPECT_EQ(g_logs.find(keyPem.substr(keyPem.size() / 2, 24), logMark), std::string::npos)
            << "key material must not be logged";
    }
    // The migrated enrolment is live: the real companion still accepts this controller and its
    // pinned certificate still matches (a capability query needs exactly that).
    auto ep = addEndpoint("behind-attic", {}, {}, [&](v1::Endpoint& e) { e.set_companion_id(relayId); });
    {
        v1::ClientToCore req;
        req.mutable_list_virtual_desktops()->set_endpoint_id(ep.id());
        req.mutable_list_virtual_desktops()->set_refresh(true);
        auto r = client_->request(req, 20000);
        ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        ASSERT_EQ(r.list_virtual_desktops().endpoints_size(), 1);
        const auto& summary = r.list_virtual_desktops().endpoints(0);
        EXPECT_EQ(summary.error().code(), v1::ERROR_CODE_OK) << summary.error().message();
        EXPECT_GT(summary.observed_unix_ms(), 0) << "the companion answered the migrated identity";
    }
    {
        v1::ClientToCore get;
        get.mutable_get_endpoint()->set_id(ep.id());
        const auto scopesNow = client_->request(get).get_endpoint().endpoint().status().companion_scopes();
        EXPECT_NE(std::find(scopesNow.begin(), scopesNow.end(), "relay.wake"), scopesNow.end());
    }

    // One time only: later changes to the legacy directory are ignored, and a relay the user
    // deletes afterwards does not come back from it.
    stopCore();
    std::string edited = relaysJson;
    edited.replace(edited.find("attic relay"), 11, "CHANGED name");
    writePrivate(legacy / "relays.json", edited);
    {
        std::lock_guard lock(g_logMutex);
        logMark = g_logs.size();
    }
    startCore();
    if (HasFatalFailure())
        return;
    ASSERT_EQ(relays().relays_size(), 1);
    EXPECT_EQ(relays().relays(0).name(), "attic relay");
    {
        std::lock_guard lock(g_logMutex);
        EXPECT_EQ(g_logs.find("companion.legacy_relay_store_migrated", logMark), std::string::npos) << "migrated twice";
    }
    v1::ClientToCore del;
    del.mutable_delete_relay()->set_id(relayId);
    ASSERT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_OK);
    stopCore();
    startCore();
    if (HasFatalFailure())
        return;
    EXPECT_EQ(relays().relays_size(), 0);
    EXPECT_EQ(relays().controller_fingerprint_sha256(), controllerFingerprint);
}

// ---------------------------------------------------------------- seamless: per-window streams

// A bare controller connection to an agent: reads the agent's hello and answers with a v2 hello
// (no frame channel) that asks for input or not. Stands in for "another controller" (a second core).
class RawController {
public:
    bool open(quint16 port, bool wantInput = true) {
        sock_.connectToHost(QHostAddress::LocalHost, port);
        if (!sock_.waitForConnected(2000))
            return false;
        const QByteArray hello = line("\"type\":\"hello\"");
        if (hello.isEmpty())
            return false;
        if (hello.contains("\"error\":\"busy\"")) {
            busy_ = true;
            return true;
        }
        sock_.write(QByteArray("{\"type\":\"hello\",\"req\":1,\"version\":2,\"frames\":false,\"input\":") +
                    (wantInput ? "true" : "false") + ",\"encodings\":[\"raw\"]}\n");
        sock_.flush();
        const QByteArray ack = line("\"type\":\"hello_ack\"");
        if (ack.isEmpty())
            return false;
        input_ = ack.contains("\"input\":true");
        return true;
    }
    bool busy() const { return busy_; }
    bool ownsInput() const { return input_; }
    void close() {
        sock_.disconnectFromHost();
        if (sock_.state() != QAbstractSocket::UnconnectedState)
            sock_.waitForDisconnected(1000);
    }

private:
    // The first complete line containing `needle` (the in-process core keeps running meanwhile).
    QByteArray line(const char* needle) {
        QByteArray found;
        waitFor(
            [&] {
                buffer_ += sock_.readAll();
                for (qsizetype nl; (nl = buffer_.indexOf('\n')) >= 0;) {
                    const QByteArray l = buffer_.left(nl);
                    buffer_.remove(0, nl + 1);
                    if (l.contains(needle)) {
                        found = l;
                        return true;
                    }
                }
                return false;
            },
            5000);
        return found;
    }
    QTcpSocket sock_;
    QByteArray buffer_;
    bool busy_ = false, input_ = false;
};

// Shared body: `sid` is a connected session whose endpoint has a seamless agent that offers
// per-window capture. Windows must appear with their own surfaces, pixels must change, and
// input injected into a window must be acknowledged by the agent.
class SeamlessTest : public CompanionTest {
protected:
    struct WindowSurface {
        v1::RemoteWindow window;
        v1::SurfaceInfo surface;
    };
    static std::string pixelsOf(frame::FrameRingReader& reader) {
        std::string out;
        waitFor(
            [&] {
                auto v = reader.acquireLatest(frame::AcquireMode::AllowRepeat);
                if (!v)
                    return false;
                out.assign(reinterpret_cast<const char*>(v->pixels.data()), v->pixels.size());
                reader.release();
                return true;
            },
            5000);
        return out;
    }
    // Latest announced surface per window id, from the events this client received.
    std::map<std::uint64_t, v1::SurfaceInfo> windowSurfaces(const std::string& sid) {
        std::map<std::uint64_t, v1::SurfaceInfo> out;
        for (const auto& e : client_->events()) {
            if (!e.has_surface_changed() || e.surface_changed().surface().session_id() != sid)
                continue;
            const auto& su = e.surface_changed().surface();
            if (su.shm().window_id() == 0)
                continue;
            if (e.surface_changed().removed())
                out.erase(su.shm().window_id());
            else
                out[su.shm().window_id()] = su;
        }
        return out;
    }
    static bool isTerminal(const v1::RemoteWindow& w) {
        return QString::fromStdString(w.app_id()).contains("xterm", Qt::CaseInsensitive);
    }
    static std::string seamlessLog() {
        std::lock_guard lock(g_logMutex);
        std::string out;
        std::size_t pos = 0;
        while (pos < g_logs.size()) {
            const std::size_t end = g_logs.find('\n', pos);
            const std::string line = g_logs.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            if (line.find("core.seamless") != std::string::npos)
                out += line.substr(0, 300) + "\n";
            if (end == std::string::npos)
                break;
            pos = end + 1;
        }
        return out.size() > 6000 ? out.substr(out.size() - 6000) : out;
    }
    std::string seamlessDetail(const v1::Endpoint& ep) {
        v1::ClientToCore req;
        req.mutable_get_endpoint()->set_id(ep.id());
        return client_->request(req).get_endpoint().endpoint().status().seamless_detail();
    }
    static std::string slurp(const std::string& file) {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    // Set by exercise(): false when the input part could not run on a SHARED agent (it was full,
    // or another controller owns its input). Never false with `requireInput`.
    bool inputRan_ = false;

    // `requireInput`: the agent is ours alone, so core must be its input owner; on a shared agent
    // (dockerised endpoints) another controller may legitimately hold a slot or input.
    void exercise(const std::string& sid, const v1::Endpoint& ep, ApiClient& legacy, bool expectCompanion,
                  bool requireInput) {
        inputRan_ = false;
        // Disconnect: window surfaces are withdrawn and their descriptors released.
        auto disconnect = [&] {
            const std::size_t mark = client_->events().size();
            const bool hadSurfaces = !windowSurfaces(sid).empty();
            ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(),
                      v1::ERROR_CODE_OK);
            ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
            if (hadSurfaces) {
                EXPECT_TRUE(client_->waitEvent(
                    [&](const v1::StateEvent& e) {
                        return e.has_surface_changed() && e.surface_changed().removed() &&
                               e.surface_changed().surface().shm().window_id() != 0;
                    },
                    mark));
            }
            EXPECT_TRUE(windowSurfaces(sid).empty());
            EXPECT_EQ(client_->ringFdCount(), 0u);
        };
        const bool gotWindows = waitFor([&] { return client_->session(sid)->windows_size() >= 2; }, 25000);
        if (!gotWindows) {
            ASSERT_FALSE(requireInput) << "no windows from the private agent: " << seamlessDetail(ep) << "\n"
                                       << seamlessLog();
            std::printf("[seamless] shared agent busy or absent: %s\n", seamlessDetail(ep).c_str());
            disconnect();
            return;
        }
        ASSERT_TRUE(waitFor([&] { return windowSurfaces(sid).size() >= 2; }, 20000))
            << "windows must get their own surfaces";
        // Prefer a terminal of the test desktop as the input target (xeyes / xclock refuse focus): wait for its stream.
        waitFor(
            [&] {
                const auto have = windowSurfaces(sid);
                for (const auto& w : client_->session(sid)->windows())
                    if (isTerminal(w) && have.count(w.window_id()))
                        return true;
                return false;
            },
            8000);
        ASSERT_TRUE(waitFor([&] { return client_->session(sid)->seamless_mode() == "per_window_capture"; }, 10000))
            << client_->session(sid)->seamless_mode();
        // The agents are multi-controller: exactly one connected controller owns input (the first to
        // ask). When some other controller holds it, only the input part of this test cannot run.
        const bool inputOwned = waitFor([&] { return client_->session(sid)->seamless_input(); }, 8000);
        {  // published per endpoint, too: the mode, how the agent is reached and core's input role on it
            v1::ClientToCore req;
            req.mutable_get_endpoint()->set_id(ep.id());
            const auto st = client_->request(req).get_endpoint().endpoint().status();
            EXPECT_EQ(st.seamless_mode(), "per_window_capture");
            EXPECT_NE(st.seamless_detail().find(expectCompanion ? "via companion" : "direct"), std::string::npos)
                << st.seamless_detail();
            // v2 agent: owner / observer. v3 agent (ADR 0010): every controller injects ("shared").
            const bool v3 = client_->session(sid)->seamless_protocol() >= 3;
            EXPECT_NE(st.seamless_detail().find(v3           ? "input=shared"
                                                : inputOwned ? "input=owner"
                                                             : "input=observer"),
                      std::string::npos)
                << st.seamless_detail();
        }
        for (const auto& w : client_->session(sid)->windows())
            std::printf("[seamless] window %llu app='%s' title='%s' %ux%u flags=%u surface=%d\n",
                        static_cast<unsigned long long>(w.window_id()), w.app_id().c_str(), w.title().c_str(),
                        w.rect().width(), w.rect().height(), w.state_flags(),
                        static_cast<int>(windowSurfaces(sid).count(w.window_id())));
        // Every window surface: descriptor attached, tied to its window both ways, readable.
        const auto surfaces = windowSurfaces(sid);
        std::map<std::uint64_t, v1::RemoteWindow> windows;
        for (const auto& w : client_->session(sid)->windows())
            windows[w.window_id()] = w;
        std::optional<WindowSurface> shell, any;
        for (const auto& [wid, su] : surfaces) {
            SCOPED_TRACE(wid);
            EXPECT_TRUE(su.shm().ring_fd_attached());
            EXPECT_TRUE(su.shm().shm_name().empty());
            ASSERT_TRUE(windows.count(wid)) << "surface for an unknown window";
            EXPECT_TRUE(client_->waitEvent(
                [&, wid = wid, sidBytes = su.surface_id()](const v1::StateEvent& e) {
                    const v1::RemoteWindow* w = e.has_window_added()     ? &e.window_added().window()
                                                : e.has_window_changed() ? &e.window_changed().window()
                                                                         : nullptr;
                    return w && w->window_id() == wid && w->surface_id() == sidBytes;
                },
                0, 5000))
                << "RemoteWindow.surface_id must name the window's surface";
            auto reader = client_->openRing(su);
            ASSERT_TRUE(reader.has_value()) << reader.error().message;
            EXPECT_GT(reader->geometry().width, 0u);
            WindowSurface ws{windows[wid], su};
            if (isTerminal(windows[wid]) && (!shell || windows[wid].title().rfind("remotewm@", 0) == 0))
                shell = ws;  // a window that takes keyboard focus
            if (!any)
                any = ws;
        }
        // The session's desktop surface list is unchanged by window surfaces.
        for (const auto& su : client_->session(sid)->surfaces())
            EXPECT_EQ(su.shm().window_id(), 0u);
        // A client that did not ask for window surfaces sees the windows as plain desktop crops.
        EXPECT_TRUE(legacy.waitEvent([&](const v1::StateEvent& e) { return e.has_window_added() || e.has_snapshot(); },
                                     0, 5000));
        for (const auto& e : legacy.events()) {
            if (e.has_surface_changed()) {
                EXPECT_EQ(e.surface_changed().surface().shm().window_id(), 0u);
            }
            if (e.has_window_added()) {
                EXPECT_TRUE(e.window_added().window().surface_id().empty());
            }
            if (e.has_window_changed()) {
                EXPECT_TRUE(e.window_changed().window().surface_id().empty());
            }
        }
        EXPECT_EQ(legacy.fdsSeen(), 0u);

        if (!inputOwned) {
            ASSERT_FALSE(requireInput) << "core must own input on a private agent: " << seamlessDetail(ep) << "\n"
                                       << seamlessLog();
            std::printf(
                "[seamless] another controller owns input on this shared agent (streams and surfaces verified): %s\n",
                seamlessDetail(ep).c_str());
            disconnect();
            return;
        }
        inputRan_ = true;
        // Input: only once the session is the focused, input-eligible target.
        const WindowSurface target = shell ? *shell : *any;
        auto key = [&](std::uint32_t keysym, bool pressed) {
            v1::ClientToCore in;
            auto* k = in.mutable_input()->mutable_keyboard();
            k->set_session_id(sid);
            k->set_window_id(target.window.window_id());
            k->set_keysym(keysym);
            k->set_pressed(pressed);
            client_->fire(in);
        };
        const auto droppedBefore = client_->counter("input_dropped");
        const auto injectedBefore = client_->counter("seamless_input_injected"),
                   ackedBefore = client_->counter("seamless_input_acked");
        const auto rejectedBefore = client_->counter("seamless_input_rejected");
        key('x', true);
        key('x', false);
        ASSERT_TRUE(waitFor([&] { return client_->counter("input_dropped") == droppedBefore + 2; }))
            << "unfocused session: dropped";
        EXPECT_EQ(client_->counter("seamless_input_injected"), injectedBefore);

        focus(sid);
        ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
        auto reader = client_->openRing(windowSurfaces(sid).at(target.window.window_id()));
        ASSERT_TRUE(reader.has_value()) << reader.error().message;
        const std::string before = pixelsOf(*reader);
        ASSERT_FALSE(before.empty());
        const auto workerInput = client_->session(sid)->metrics().bytes_sent();
        {  // pointer: window-local coordinates, click inside the window
            v1::ClientToCore in;
            auto* ptr = in.mutable_input()->mutable_pointer();
            ptr->set_session_id(sid);
            ptr->set_window_id(target.window.window_id());
            ptr->set_surface_id(target.surface.surface_id());
            ptr->set_x(20);
            ptr->set_y(20);
            ptr->set_buttons(v1::POINTER_BUTTON_MASK_LEFT);
            client_->fire(in);
            ptr->set_buttons(0);
            client_->fire(in);
        }
        ASSERT_TRUE(waitFor([&] { return client_->counter("seamless_input_acked") >= ackedBefore + 2; }, 10000))
            << "click not acknowledged; target='" << target.window.title() << "'\n"
            << seamlessLog();
        pump(300);  // the click focuses the window on the endpoint
        for (char ch : std::string("echo remotewm")) {
            key(static_cast<std::uint32_t>(ch), true);
            key(static_cast<std::uint32_t>(ch), false);
        }
        ASSERT_TRUE(waitFor([&] { return client_->counter("seamless_input_acked") >= ackedBefore + 18; }, 10000))
            << "injected=" << client_->counter("seamless_input_injected")
            << " acked=" << client_->counter("seamless_input_acked")
            << " rejected=" << client_->counter("seamless_input_rejected") << " target='" << target.window.title()
            << "' app='" << target.window.app_id() << "'\n"
            << seamlessLog();
        EXPECT_EQ(client_->counter("seamless_input_rejected"), rejectedBefore) << seamlessLog();
        EXPECT_GE(client_->counter("seamless_input_injected"), injectedBefore + 18);
        (void)workerInput;
        // Pixels of the window's own surface change (typed text in the shell window; the clock otherwise).
        EXPECT_TRUE(waitFor(
            [&] {
                auto cur = windowSurfaces(sid);
                auto it = cur.find(target.window.window_id());
                if (it == cur.end())
                    return false;
                auto r = client_->openRing(it->second);
                return r && pixelsOf(*r) != before;
            },
            15000))
            << "pixels of the window surface must change";
        EXPECT_TRUE(client_->waitEvent(
            [&](const v1::StateEvent& e) {
                return e.has_frame_ready() && e.frame_ready().frame().surface_id() == target.surface.surface_id();
            },
            0, 5000))
            << "frame_ready is relayed for window surfaces";

        // Per-window visibility tiers from the shell.
        v1::ClientToCore vis;
        vis.mutable_report_window_visibility()->set_session_id(sid);
        vis.mutable_report_window_visibility()->set_window_id(target.window.window_id());
        vis.mutable_report_window_visibility()->set_visibility(v1::VISIBILITY_TIER_HIDDEN_PERSISTENT);
        EXPECT_EQ(client_->request(vis).error().code(), v1::ERROR_CODE_OK);
        vis.mutable_report_window_visibility()->set_visibility(v1::VISIBILITY_TIER_FOCUSED);
        EXPECT_EQ(client_->request(vis).error().code(), v1::ERROR_CODE_OK);
        vis.mutable_report_window_visibility()->set_window_id(0xdeadbeef);
        EXPECT_EQ(client_->request(vis).error().code(), v1::ERROR_CODE_NOT_FOUND);

        // Shield: the same gate as session input.
        ASSERT_EQ(client_->invoke("security.shield").error().code(), v1::ERROR_CODE_OK);
        const auto injected = client_->counter("seamless_input_injected");
        key('y', true);
        pump(300);
        EXPECT_EQ(client_->counter("seamless_input_injected"), injected) << "no window input under the shield";
        ASSERT_EQ(client_->invoke("security.unshield").error().code(), v1::ERROR_CODE_OK);

        disconnect();
    }
};

// Direct agent (`seamless_agent=tcp:PORT`). First next to a real VNC session of the dockerised endpoint
// (needs REMOTEWM_DOCKER_ARGS="--network host"; override with REMOTEWM_SEAMLESS_VNC=host:port,
// REMOTEWM_SEAMLESS_AGENT_PORT (comma list), REMOTEWM_SEAMLESS_PASSWORD). Those agents are shared: when every one
// is full or its input belongs to another controller, the streams are still verified there and the
// input assertions run against a private Xvfb desktop with its own agent, so they never depend on who
// else is connected.
TEST_F(SeamlessTest, PerWindowStreamsAndInputWithDirectAgent) {
    const QByteArray vnc = qEnvironmentVariable("REMOTEWM_SEAMLESS_VNC", "127.0.0.1:15901").toLatin1();
    const quint16 vncPort = static_cast<quint16>(vnc.split(':').value(1).toUInt());
    // A dockerised agent whose input is free right now (the probe is a controller of its own and
    // gives the slot back when it goes out of scope).
    quint16 agentPort = 0;
    if (QFile::exists(binDir() + "/remotewm-vnc-worker") && portOpen(vncPort))
        for (const QString& p : qEnvironmentVariable("REMOTEWM_SEAMLESS_AGENT_PORT", "15951,15953,15960").split(',')) {
            RawController probe;
            if (probe.open(static_cast<quint16>(p.toUInt())) && !probe.busy() && probe.ownsInput())
                agentPort = static_cast<quint16>(p.toUInt());
            probe.close();
            if (agentPort != 0)
                break;
        }
    if (agentPort == 0 && !PrivateDesktop::available())
        GTEST_SKIP() << "no dockerised endpoint with free input (run with REMOTEWM_DOCKER_ARGS=\"--network host\") and "
                        "no private desktop: "
                     << PrivateDesktop::missing();
    ASSERT_EQ(client_->request(subscribeRequest(true, true, true)).error().code(), v1::ERROR_CODE_OK);
    auto legacy = std::make_unique<ApiClient>(core_->socketPath());
    ASSERT_TRUE(legacy->connectAndHello());
    ASSERT_EQ(legacy->request(subscribeRequest(true, false, false)).error().code(), v1::ERROR_CODE_OK);

    if (agentPort != 0) {
        v1::ClientToCore cr;
        auto* sc = cr.mutable_set_credential();
        sc->mutable_credential()->set_name("seamless-vnc");
        sc->mutable_credential()->set_kind(v1::CREDENTIAL_KIND_VNC_PASSWORD);
        sc->mutable_secret()->set_secret(qEnvironmentVariable("REMOTEWM_SEAMLESS_PASSWORD", "rwstest1").toStdString());
        sc->mutable_secret()->set_sensitive(true);
        auto cred = client_->request(cr);
        ASSERT_EQ(cred.error().code(), v1::ERROR_CODE_OK) << cred.error().message();
        auto ep = addEndpoint("linux-a", {{"seamless_agent", "tcp:" + std::to_string(agentPort)}},
                              cred.set_credential().credential().id(), [&](v1::Endpoint& e) {
                                  auto* p = e.mutable_profiles(0);
                                  p->set_protocol(v1::PROTOCOL_VNC);
                                  p->set_host(vnc.split(':').value(0).toStdString());
                                  p->set_port(vncPort);
                                  p->set_username("");
                                  p->mutable_security()->set_level(v1::SECURITY_LEVEL_ALLOW_UNENCRYPTED);
                                  p->mutable_security()->set_allow_legacy_vnc_auth(true);
                              });
        const std::string sid = connect(ep);
        ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 30000))
            << v1::SessionState_Name(client_->session(sid)->state()) << " "
            << client_->session(sid)->last_error().message();
        exercise(sid, ep, *legacy, false, false);
        if (HasFatalFailure())
            return;
        std::printf("[seamless] dockerised agent on port %u: input part %s\n", static_cast<unsigned>(agentPort),
                    inputRan_ ? "ran" : "NOT run (shared agent)");
        if (inputRan_)
            return;
        // Somebody took the slot or the input between the probe and core's connection.
        if (!PrivateDesktop::available())
            GTEST_SKIP() << "input on the shared agent is owned by another controller and there is no private desktop: "
                         << PrivateDesktop::missing();
    }
    PrivateDesktop desk;
    ASSERT_TRUE(desk.start()) << "private Xvfb desktop / agent did not start";
    desk.xterm("remotewm@private-a", "60x12+20+40", "sleep 600");
    desk.xterm("remotewm@private-b", "50x10+500+300", "sleep 600");
    auto ep = addEndpoint("linux-private", {{"seamless_agent", "tcp:" + std::to_string(desk.port())}});
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    exercise(sid, ep, *legacy, false, true);
    if (HasFatalFailure())
        return;
    EXPECT_TRUE(inputRan_);
}

// Shifted punctuation typed the way the shell sends it (keysym + HID usage + modifiers, Shift as a
// key of its own, sometimes released before the key it shifted) goes core -> agent -> xterm and
// arrives byte for byte. Private Xvfb desktop, `cat > file` in the terminal.
TEST_F(SeamlessTest, ShiftedPunctuationTypedThroughCoreArrivesByteExact) {
    if (!PrivateDesktop::available())
        GTEST_SKIP() << PrivateDesktop::missing();
    ASSERT_EQ(client_->request(subscribeRequest(true, true, true)).error().code(), v1::ERROR_CODE_OK);
    const std::string file = path("typed.txt");
    PrivateDesktop desk;
    ASSERT_TRUE(desk.start()) << "private Xvfb desktop / agent did not start";
    desk.xterm("typed", "100x12+50+50", QString::fromStdString("cat > " + file));
    auto ep = addEndpoint("typing", {{"seamless_agent", "tcp:" + std::to_string(desk.port())}});
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitFor(
        [&] {
            return client_->session(sid)->windows_size() >= 1 && !windowSurfaces(sid).empty() &&
                   client_->session(sid)->seamless_input();
        },
        25000))
        << seamlessDetail(ep) << "\n"
        << seamlessLog();
    EXPECT_NE(seamlessDetail(ep).find(client_->session(sid)->seamless_protocol() >= 3 ? "input=shared" : "input=owner"),
              std::string::npos)
        << seamlessDetail(ep);
    const auto surfaces = windowSurfaces(sid);
    const std::uint64_t window = surfaces.begin()->first;
    focus(sid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));

    std::int64_t sent = 0;  // acknowledged requests core must have sent to the agent
    auto settled = [&] {
        return waitFor(
            [&] {
                return client_->counter("seamless_input_acked") + client_->counter("seamless_input_rejected") >= sent;
            },
            10000);
    };
    {  // click into the terminal: focuses it on the endpoint
        v1::ClientToCore in;
        auto* ptr = in.mutable_input()->mutable_pointer();
        ptr->set_session_id(sid);
        ptr->set_window_id(window);
        ptr->set_surface_id(surfaces.begin()->second.surface_id());
        ptr->set_x(30);
        ptr->set_y(30);
        ptr->set_buttons(v1::POINTER_BUTTON_MASK_LEFT);
        client_->fire(in);
        ptr->set_buttons(0);
        client_->fire(in);
        sent += 2;
        ASSERT_TRUE(settled()) << seamlessLog();
        pump(300);
    }
    auto key = [&](std::uint32_t keysym, remotewm::input::Usage usage, bool pressed, std::uint32_t mods) {
        v1::ClientToCore in;
        auto* k = in.mutable_input()->mutable_keyboard();
        k->set_session_id(sid);
        k->set_window_id(window);
        k->set_keysym(keysym);
        k->set_physical_usage(usage);
        k->set_pressed(pressed);
        k->set_active_modifiers(mods);
        client_->fire(in);
        ++sent;
    };
    constexpr std::uint32_t kShiftL = 0xffe1, kControlL = 0xffe3, kReturn = 0xff0d;
    const std::string text =
        R"x(Shift: !@#$%^&*()_+{}|:"<>?~ plain: `1234567890-=[]\;',./ Mixed: a<B>c{D}e"F"g'H' x=(y+z)*2 #!/bin/sh ~/.a_b $HOME?)x";
    bool shiftDown = false;
    int shifted = 0;
    for (char c : text) {
        const remotewm::input::KeyInfo* info = nullptr;
        for (const auto& k : remotewm::input::keyTable()) {
            if (!(k.flags & remotewm::input::KeyPrintable) || (k.flags & remotewm::input::KeyKeypad))
                continue;
            if (k.base == c || k.shifted == c) {
                info = &k;
                break;
            }
        }
        ASSERT_NE(info, nullptr) << "no US key for '" << c << "'";
        const bool shift = info->base != c;
        if (shift != shiftDown) {  // Shift is a key of its own, held across a run of shifted characters
            key(kShiftL, remotewm::input::key::LeftShift, shift, shift ? v1::MODIFIER_MASK_SHIFT : 0);
            shiftDown = shift;
        }
        const std::uint32_t mods = shiftDown ? v1::MODIFIER_MASK_SHIFT : 0;
        key(static_cast<unsigned char>(c), info->usage, true, mods);
        if (shift && ++shifted % 3 == 0) {
            // A fast typist lets go of Shift first: the key's release then carries the unshifted symbol.
            key(kShiftL, remotewm::input::key::LeftShift, false, 0);
            shiftDown = false;
            key(static_cast<unsigned char>(info->base), info->usage, false, 0);
        } else {
            key(static_cast<unsigned char>(c), info->usage, false, mods);
        }
        ASSERT_TRUE(settled()) << "after '" << c << "'\n" << seamlessLog();
    }
    if (shiftDown)
        key(kShiftL, remotewm::input::key::LeftShift, false, 0);
    key(kReturn, remotewm::input::key::Enter, true, 0);
    key(kReturn, remotewm::input::key::Enter, false, 0);
    ASSERT_TRUE(settled()) << seamlessLog();
    EXPECT_EQ(client_->counter("seamless_input_rejected"), 0) << seamlessLog();
    EXPECT_EQ(client_->counter("seamless_input_send_failures"), 0);
    waitFor([&] { return slurp(file) == text + "\n"; }, 10000);
    EXPECT_EQ(slurp(file), text + "\n") << "typed text must arrive byte for byte";

    // Ctrl+D (Control as a key, 'd' with the Control modifier) is end of input, not a character:
    // cat exits, the terminal closes, the file is unchanged.
    key(kControlL, remotewm::input::key::LeftCtrl, true, v1::MODIFIER_MASK_CONTROL);
    key('d', remotewm::input::key::D, true, v1::MODIFIER_MASK_CONTROL);
    key('d', remotewm::input::key::D, false, v1::MODIFIER_MASK_CONTROL);
    key(kControlL, remotewm::input::key::LeftCtrl, false, 0);
    EXPECT_TRUE(waitFor(
        [&] {
            for (const auto& w : client_->session(sid)->windows())
                if (w.window_id() == window)
                    return false;
            return true;
        },
        10000))
        << "Ctrl+D must end cat and close the terminal\n"
        << seamlessLog();
    EXPECT_EQ(slurp(file), text + "\n");
}

// Several controllers on one agent: a full agent refuses core ("busy") and core keeps retrying;
// once in, core is an observer while another controller owns input - published as such, window
// input dropped with ONE notification - and becomes the owner when that controller leaves.
TEST_F(SeamlessTest, BusyAgentIsRetriedAndObserverInputIsDroppedUntilPromoted) {
    if (!PrivateDesktop::available())
        GTEST_SKIP() << PrivateDesktop::missing();
    ASSERT_EQ(client_->request(subscribeRequest(true, true, true)).error().code(), v1::ERROR_CODE_OK);
    PrivateDesktop desk;
    ASSERT_TRUE(desk.start()) << "private Xvfb desktop / agent did not start";
    desk.xterm("observed", "60x12+50+50", "sleep 600");
    // Four controllers fill the agent; the first one owns input, the others only watch (they do not
    // queue for input, so core is the one promoted later).
    RawController others[4];
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(others[i].open(desk.port(), i == 0));
        ASSERT_FALSE(others[i].busy());
    }
    ASSERT_TRUE(others[0].ownsInput());
    {  // what core is about to be told
        RawController fifth;
        ASSERT_TRUE(fifth.open(desk.port()));
        EXPECT_TRUE(fifth.busy());
    }

    // The single-input-owner roles are protocol v2: pin it (a v3 core shares input, see core_desktop_test.cpp).
    auto ep =
        addEndpoint("crowded", {{"seamless_agent", "tcp:" + std::to_string(desk.port())}, {"seamless_protocol", "2"}});
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    // Fifth controller: refused, reported, retried.
    ASSERT_TRUE(waitFor([&] { return client_->counter("seamless_agent_busy") >= 2; }, 15000))
        << "core must keep retrying a busy agent\n"
        << seamlessLog();
    EXPECT_NE(seamlessDetail(ep).find("busy"), std::string::npos) << seamlessDetail(ep);
    EXPECT_NE(seamlessDetail(ep).find("input=unavailable"), std::string::npos) << seamlessDetail(ep);
    EXPECT_EQ(client_->session(sid)->seamless_mode(), "unsupported");
    EXPECT_FALSE(client_->session(sid)->seamless_input());

    // A slot frees up: core gets in by itself, as an observer (others[0] still owns input).
    others[3].close();
    ASSERT_TRUE(waitFor([&] { return seamlessDetail(ep).find("input=observer") != std::string::npos; }, 15000))
        << seamlessDetail(ep) << "\n"
        << seamlessLog();
    ASSERT_TRUE(
        waitFor([&] { return client_->session(sid)->windows_size() >= 1 && !windowSurfaces(sid).empty(); }, 20000))
        << "an observer still streams";
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->seamless_mode() == "per_window_capture"; }, 10000));
    EXPECT_FALSE(client_->session(sid)->seamless_input());
    EXPECT_NE(seamlessDetail(ep).find("input=observer"), std::string::npos) << seamlessDetail(ep);
    const std::uint64_t window = windowSurfaces(sid).begin()->first;
    focus(sid);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
    auto key = [&](bool pressed) {
        v1::ClientToCore in;
        auto* k = in.mutable_input()->mutable_keyboard();
        k->set_session_id(sid);
        k->set_window_id(window);
        k->set_keysym('q');
        k->set_physical_usage(remotewm::input::key::Q);
        k->set_pressed(pressed);
        client_->fire(in);
    };
    auto notices = [&](const char* needle) {
        int n = 0;
        for (const auto& e : client_->events())
            n += e.has_notification() && e.notification().text().find(needle) != std::string::npos ? 1 : 0;
        return n;
    };
    const auto forwarded = client_->counter("input_forwarded");
    for (int i = 0; i < 3; ++i) {
        key(true);
        key(false);
    }
    ASSERT_TRUE(waitFor([&] { return client_->counter("seamless_input_dropped_observer") == 6; })) << seamlessLog();
    pump(200);
    EXPECT_EQ(notices("is an observer"), 1) << "one notification, not one per key";
    EXPECT_EQ(client_->counter("seamless_input_injected"), 0);
    EXPECT_EQ(client_->counter("input_forwarded"), forwarded) << "nothing goes to the desktop session instead";

    // The owner leaves: the agent promotes core, core says so and input flows.
    others[0].close();
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->seamless_input(); }, 10000)) << seamlessDetail(ep) << "\n"
                                                                                         << seamlessLog();
    EXPECT_NE(seamlessDetail(ep).find("input=owner"), std::string::npos) << seamlessDetail(ep);
    EXPECT_TRUE(waitFor([&] { return notices("available again") == 1; }, 3000));
    key(true);
    key(false);
    ASSERT_TRUE(waitFor([&] { return client_->counter("seamless_input_acked") >= 2; }, 10000)) << seamlessLog();
    EXPECT_EQ(client_->counter("seamless_input_rejected"), 0) << seamlessLog();
    EXPECT_EQ(client_->counter("seamless_input_injected"), 2);
    EXPECT_EQ(client_->counter("seamless_input_dropped_observer"), 6);
}

// The same through the endpoint's companion: openTunnel(seamlessAgent) of the real remotewm-companion,
// configured to reach the dockerised agent. The session itself is a mock session: the agent
// path does not depend on the desktop protocol.
TEST_F(SeamlessTest, PerWindowStreamsAndInputThroughCompanionTunnel) {
    if (!QFile::exists(binDir() + "/remotewm-companion"))
        GTEST_SKIP() << "remotewm-companion not built";
    // The companion carries whatever agent it is configured with: a private one when possible (core is
    // then certain to own input), else the shared dockerised agent (REMOTEWM_SEAMLESS_COMPANION_AGENT_PORT).
    PrivateDesktop desk;
    const bool privateAgent = PrivateDesktop::available();
    quint16 agentPort =
        static_cast<quint16>(qEnvironmentVariable("REMOTEWM_SEAMLESS_COMPANION_AGENT_PORT", "15952").toUInt());
    if (privateAgent) {
        ASSERT_TRUE(desk.start()) << "private Xvfb desktop / agent did not start";
        desk.xterm("remotewm@tunnel-a", "60x12+20+40", "sleep 600");
        desk.xterm("remotewm@tunnel-b", "50x10+500+300", "sleep 600");
        agentPort = desk.port();
    } else if (!portOpen(agentPort)) {
        GTEST_SKIP() << "dockerised seamless agent not reachable (run with REMOTEWM_DOCKER_ARGS=\"--network host\")";
    }
    ASSERT_EQ(client_->request(subscribeRequest(true, true, true)).error().code(), v1::ERROR_CODE_OK);
    auto legacy = std::make_unique<ApiClient>(core_->socketPath());
    ASSERT_TRUE(legacy->connectAndHello());
    ASSERT_EQ(legacy->request(subscribeRequest(true, false, false)).error().code(), v1::ERROR_CODE_OK);
    startCompanion(R"("seamless":{"agent_tcp_port":)" + std::to_string(agentPort) + "}");
    if (HasFatalFailure())
        return;

    // Without the scope: honest, and no tunnel is attempted.
    const std::string noScope = enrol("health", {});
    auto ep = addEndpoint("linux-b", {}, {}, [&](v1::Endpoint& e) { e.set_companion_id(noScope); });
    std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_EQ(client_->session(sid)->seamless_mode(), "unsupported");
    EXPECT_EQ(client_->counter("seamless_tunnels_opened"), 0);
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "linux-b"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));

    // Re-enrol with the seamless scope (same companion, same id).
    const std::string withScope = enrol("health,seamless", {"seamless"});
    EXPECT_EQ(withScope, noScope);
    sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitFor(
        [&] {
            return client_->counter("seamless_tunnels_opened") >= 1 ||
                   client_->counter("seamless_tunnel_failures") >= 1;
        },
        15000));
    exercise(sid, ep, *legacy, true, privateAgent);
    if (HasFatalFailure() || privateAgent)
        return;
    if (!inputRan_)
        GTEST_SKIP() << "the shared agent was full or another controller owns its input (streams verified where "
                        "possible; input part not run)";
}

// ADR 0011 tier 1 without a desktop session: an endpoint whose companion granted `seamless` and whose profile is
// RDP is served by the companion's seamless tunnel ALONE (no worker: on client Windows an RDP login would take over
// the console remotewm-host captures). Windows, pixels and input arrive through the tunnel; losing the companion is a
// transport loss with the usual reconnect; `session.connect desktop=true` opens the desktop session too, with a
// warning.
TEST_F(SeamlessTest, TierOneHostWithoutDesktopSessionUsesOnlyTheSeamlessTunnel) {
    if (!QFile::exists(binDir() + "/remotewm-companion"))
        GTEST_SKIP() << "remotewm-companion not built";
    if (!PrivateDesktop::available())
        GTEST_SKIP() << "private Xvfb desktop / agent not available";
    PrivateDesktop desk;
    ASSERT_TRUE(desk.start()) << "private Xvfb desktop / agent did not start";
    desk.xterm("remotewm@tier1-a", "60x12+20+40", "sleep 600");
    desk.xterm("remotewm@tier1-b", "50x10+500+300", "sleep 600");
    ASSERT_EQ(client_->request(subscribeRequest(true, true, true)).error().code(), v1::ERROR_CODE_OK);
    auto legacy = std::make_unique<ApiClient>(core_->socketPath());
    ASSERT_TRUE(legacy->connectAndHello());
    ASSERT_EQ(legacy->request(subscribeRequest(true, false, false)).error().code(), v1::ERROR_CODE_OK);
    startCompanion(R"("seamless":{"agent_tcp_port":)" + std::to_string(desk.port()) + "}");
    if (HasFatalFailure())
        return;
    const std::string comp = enrol("health,seamless", {"seamless"});
    // The mock worker stands in for RDP (mock.caps_protocol=rdp): by default it must NOT be launched.
    auto ep = addEndpoint("win-host", {{"mock.caps_protocol", "rdp"}}, {},
                          [&](v1::Endpoint& e) { e.set_companion_id(comp); });
    const auto workersBefore = client_->counter("workers_launched");
    std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 30000)) << seamlessDetail(ep) << "\n"
                                                                                        << seamlessLog();
    EXPECT_EQ(client_->counter("workers_launched"), workersBefore) << "no RDP/VNC worker for a tier-1 host by default";
    EXPECT_GE(client_->counter("agent_only_connected"), 1);
    {
        v1::ClientToCore req;
        req.mutable_get_endpoint()->set_id(ep.id());
        const auto st = client_->request(req).get_endpoint().endpoint().status();
        EXPECT_EQ(st.tier(), "remotewm_host");
        EXPECT_EQ(st.seamless_source(), "agent");
        EXPECT_NE(st.seamless_detail().find("no desktop session"), std::string::npos) << st.seamless_detail();
    }
    EXPECT_EQ(client_->session(sid)->surfaces_size(), 0) << "no desktop surface without a desktop session";
    // Freshness follows the windows' frames (there is no desktop frame): live once a window was streamed.
    EXPECT_TRUE(waitFor(
        [&] {
            const auto f = client_->session(sid)->freshness();
            return f == "live" || f == "quiet_live";
        },
        20000))
        << client_->session(sid)->freshness();
    // Windows with their own surfaces, input injected through the agent; disconnect withdraws everything.
    exercise(sid, ep, *legacy, true, true);
    if (HasFatalFailure())
        return;
    EXPECT_EQ(client_->counter("workers_launched"), workersBefore);

    // Losing the companion is a transport loss: Reconnecting, then back by itself when it returns.
    sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 30000)) << seamlessLog();
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->windows_size() >= 2; }, 20000));
    stopCompanion();
    ASSERT_TRUE(waitFor(
        [&] {
            auto s = client_->session(sid);
            return s && (s->state() == v1::SESSION_STATE_RECONNECTING || s->state() == v1::SESSION_STATE_PROBING);
        },
        15000))
        << v1::SessionState_Name(client_->session(sid)->state());
    startCompanion(R"("seamless":{"agent_tcp_port":)" + std::to_string(desk.port()) + "}");
    if (HasFatalFailure())
        return;
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 60000)) << seamlessLog();
    EXPECT_TRUE(waitFor([&] { return client_->session(sid)->windows_size() >= 2; }, 20000));
    EXPECT_EQ(client_->counter("workers_launched"), workersBefore);
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));

    // Explicit request: the desktop session is opened too, with a warning about the console.
    const std::size_t mark = client_->events().size();
    auto r = client_->invoke("session.connect", {{"endpoint", uuid(ep.id())}, {"desktop", "true"}});
    ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 30000));
    EXPECT_EQ(client_->counter("workers_launched"), workersBefore + 1);
    EXPECT_TRUE(client_->waitEvent(
        [](const v1::StateEvent& e) {
            return e.has_notification() && e.notification().text().find("takes over the") != std::string::npos;
        },
        mark, 5000));
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
}

// Linux VM finding 6: a connected agent offering per-window capture on a desktop with no window yet is "pending",
// not region_carved (nothing could have been streamed); the first window's first frame makes it per_window_capture.
TEST_F(SeamlessTest, SeamlessModeIsPendingUntilAWindowWasStreamed) {
    if (!PrivateDesktop::available())
        GTEST_SKIP() << "private Xvfb desktop / agent not available";
    PrivateDesktop desk;
    ASSERT_TRUE(desk.start());
    ASSERT_EQ(client_->request(subscribeRequest(true, true, true)).error().code(), v1::ERROR_CODE_OK);
    auto ep = addEndpoint("empty-desk", {{"seamless_agent", "tcp:" + std::to_string(desk.port())}});
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->seamless_protocol() >= 2; }, 15000)) << seamlessLog();
    pump(500);
    ASSERT_EQ(client_->session(sid)->windows_size(), 0) << "openbox alone maps no window";
    {
        EXPECT_EQ(client_->session(sid)->seamless_mode(), "pending");
        v1::ClientToCore req;
        req.mutable_get_endpoint()->set_id(ep.id());
        EXPECT_EQ(client_->request(req).get_endpoint().endpoint().status().seamless_mode(), "pending");
    }
    desk.xterm("remotewm@first", "40x8+30+30", "sleep 600");
    EXPECT_TRUE(waitFor([&] { return client_->session(sid)->seamless_mode() == "per_window_capture"; }, 20000))
        << client_->session(sid)->seamless_mode();
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(), v1::ERROR_CODE_OK);
}

// An endpoint with no connection profile at all is usable through its tier-1 companion.
TEST_F(SeamlessTest, TierOneHostWithoutAnyConnectionProfile) {
    if (!QFile::exists(binDir() + "/remotewm-companion"))
        GTEST_SKIP() << "remotewm-companion not built";
    if (!PrivateDesktop::available())
        GTEST_SKIP() << "private Xvfb desktop / agent not available";
    PrivateDesktop desk;
    ASSERT_TRUE(desk.start());
    desk.xterm("remotewm@noprofile", "60x12+20+40", "sleep 600");
    ASSERT_EQ(client_->request(subscribeRequest(true, true, true)).error().code(), v1::ERROR_CODE_OK);
    startCompanion(R"("seamless":{"agent_tcp_port":)" + std::to_string(desk.port()) + "}");
    if (HasFatalFailure())
        return;
    const std::string comp = enrol("health,seamless", {"seamless"});
    auto ep = addEndpoint("host-only", {}, {}, [&](v1::Endpoint& e) {
        e.clear_profiles();
        e.set_companion_id(comp);
    });
    const std::string sid = connect(ep);
    ASSERT_FALSE(sid.empty());
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND, 30000)) << seamlessLog();
    EXPECT_TRUE(waitFor([&] { return client_->session(sid)->windows_size() >= 1; }, 20000));
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", uuid(ep.id())}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
}

}  // namespace
