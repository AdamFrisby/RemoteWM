// Desktop mode (ADR 0010) through remotewm-core:
//   - the local store (client identity, placement history, per-topology desktop state),
//   - what an old (protocol v2) agent keeps doing and honestly cannot do,
//   - TWO cores (= two clients, separate state directories; one in this process, one a real
//     `remotewm-core` child process) attached to the SAME real remotewm-seamless-agent on a private Xvfb
//     desktop: presence, per-client placements, shared size / maximise, focus ownership, shared
//     input, launch by id, icons and host statistics.
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>

#include "core_fixture.h"
#include "fake_seamless_agent.h"  // before any Qt header
#include "private_desktop.h"
#include "remotewm/input/keymap.h"

using namespace remotewm_core_test;

namespace {

std::string uuidText(const std::string& bytes) {
    return Uuid::fromBytes(bytes)->toString();
}

v1::Endpoint addEndpointOn(ApiClient& api, const std::string& name, const std::map<std::string, std::string>& options) {
    v1::ClientToCore req;
    auto* e = req.mutable_upsert_endpoint()->mutable_endpoint();
    e->set_display_name(name);
    e->set_alias(name);
    e->set_trust_zone(v1::TRUST_ZONE_WORK);
    e->add_addresses("127.0.0.1");
    auto* p = e->add_profiles();
    p->set_name("default");
    p->set_protocol(v1::PROTOCOL_FAKE);
    p->set_is_default(true);
    p->set_username("tester");
    for (const auto& [k, v] : options)
        (*p->mutable_protocol_options())[k] = v;
    auto r = api.request(req);
    EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
    return r.upsert_endpoint().endpoint();
}
std::string connectOn(ApiClient& api, const v1::Endpoint& e) {
    auto r = api.invoke("session.connect", {{"endpoint", uuidText(e.id())}});
    EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
    auto it = r.invoke_command().result().find("session");
    if (it == r.invoke_command().result().end())
        return {};
    return Uuid::parse(it->second)->toBytes();
}
v1::ClientIdentity identityOf(ApiClient& api) {
    v1::ClientToCore req;
    req.mutable_get_client_identity();
    return api.request(req).client_identity().identity();
}
v1::Response setIdentity(ApiClient& api, const std::string& name, const std::string& color) {
    v1::ClientToCore req;
    req.mutable_set_client_identity()->set_name(name);
    req.mutable_set_client_identity()->set_color(color);
    return api.request(req);
}
std::optional<v1::RemoteWindow> windowOf(ApiClient& api, const std::string& sid, std::uint64_t id) {
    auto s = api.session(sid);
    if (!s)
        return std::nullopt;
    for (const auto& w : s->windows())
        if (w.window_id() == id)
            return w;
    return std::nullopt;
}
std::optional<v1::RemoteWindow> windowTitled(ApiClient& api, const std::string& sid, const std::string& title) {
    auto s = api.session(sid);
    if (!s)
        return std::nullopt;
    for (const auto& w : s->windows())
        if (w.title() == title && !(w.state_flags() & v1::WINDOW_STATE_FLAG_POPUP))
            return w;
    return std::nullopt;
}
v1::Response windowCommand(ApiClient& api, const std::string& sid, std::uint64_t window, v1::WindowAction action,
                           bool desktop = true, std::uint32_t w = 0, std::uint32_t h = 0, std::int32_t x = 0,
                           std::int32_t y = 0) {
    v1::ClientToCore req;
    auto* c = req.mutable_window_command()->mutable_command();
    c->set_session_id(sid);
    c->set_window_id(window);
    c->set_action(action);
    c->set_desktop_mode(desktop);
    c->mutable_rect()->set_x(x);
    c->mutable_rect()->set_y(y);
    c->mutable_rect()->set_width(w);
    c->mutable_rect()->set_height(h);
    return api.request(req);
}
v1::WindowPlacement placement(const std::string& endpoint, const std::string& app, const std::string& title,
                              const std::string& topology, int x, int y, unsigned w, unsigned h) {
    v1::WindowPlacement p;
    p.set_endpoint_id(endpoint);
    p.set_app_key(app);
    p.set_title_key(title);
    p.set_topology(topology);
    p.set_display_id("DP-1");
    p.set_x(x);
    p.set_y(y);
    p.set_width(w);
    p.set_height(h);
    return p;
}
v1::Response putPlacement(ApiClient& api, const v1::WindowPlacement& p) {
    v1::ClientToCore req;
    *req.mutable_put_window_placement()->mutable_placement() = p;
    return api.request(req);
}
std::vector<v1::WindowPlacement> placements(ApiClient& api, const std::string& topology = {}) {
    v1::ClientToCore req;
    req.mutable_list_window_placements()->set_topology_fingerprint(topology);
    auto r = api.request(req);
    return {r.list_window_placements().placements().begin(), r.list_window_placements().placements().end()};
}
std::vector<v1::PresenceClient> presenceOf(ApiClient& api, const std::string& endpoint) {
    v1::ClientToCore req;
    req.mutable_list_presence()->set_endpoint_id(endpoint);
    auto r = api.request(req);
    if (r.list_presence().endpoints_size() != 1)
        return {};
    return {r.list_presence().endpoints(0).clients().begin(), r.list_presence().endpoints(0).clients().end()};
}
std::optional<v1::HostStats> hostStatsOf(ApiClient& api, const std::string& endpoint) {
    v1::ClientToCore req;
    req.mutable_get_host_stats();
    auto r = api.request(req);
    for (const auto& h : r.get_host_stats().hosts())
        if (h.endpoint_id() == endpoint)
            return h;
    return std::nullopt;
}

// A second controller: a real `remotewm-core` process with its own runtime and state directories.
class SecondCore {
public:
    ~SecondCore() { stop(); }
    static bool available() { return QFile::exists(QCoreApplication::applicationDirPath() + "/remotewm-core"); }
    bool start(const QString& root) {
        const QString runtime = root + "/run", data = root + "/data";
        QDir().mkpath(runtime);
        QFile::setPermissions(runtime, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        socket_ = runtime + "/core.sock";
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("REMOTEWM_RUNTIME_DIR", runtime);
        env.remove("REMOTEWM_CORE_SOCKET");
        proc_.setProcessEnvironment(env);
        proc_.setStandardOutputFile(QProcess::nullDevice());
        proc_.setStandardErrorFile(root + "/core.log");
        QStringList args{"--data-dir",        data,          "--socket", socket_, "--vault-sealer",
                         "insecure-dev-file", "--log-level", "info"};
        // The legacy-transport run gives every mock worker inline credentials (REMOTEWM_MOCK_WORKER_FLAGS is
        // inherited).
        if (legacyTransport())
            args << "--allow-inline-worker-credentials";
        proc_.start(QCoreApplication::applicationDirPath() + "/remotewm-core", args);
        if (!proc_.waitForStarted(5000))
            return false;
        if (!waitFor([&] { return QFile::exists(socket_); }, 10000))
            return false;
        api_ = std::make_unique<ApiClient>(socket_);
        return api_->connectAndHello();
    }
    void stop() {
        api_.reset();
        if (proc_.state() == QProcess::NotRunning)
            return;
        proc_.terminate();
        if (!proc_.waitForFinished(8000))
            proc_.kill();
        proc_.waitForFinished(2000);
    }
    ApiClient& api() { return *api_; }
    QString socket() const { return socket_; }

private:
    QProcess proc_;
    QString socket_;
    std::unique_ptr<ApiClient> api_;
};

class DesktopTest : public CoreTest {
protected:
    static v1::ClientToCore subscribeDesktop(bool hostStats) {
        auto req = subscribeRequest(true, true, true);
        req.mutable_subscribe()->set_host_stats(hostStats);
        return req;
    }
    int auditCount(const std::string& action, const std::string& needle = {}) {
        int n = 0;
        for (const auto& e : client_->events())
            n += e.has_audit() && e.audit().action() == action && e.audit().detail().find(needle) != std::string::npos
                     ? 1
                     : 0;
        return n;
    }
};

}  // namespace

// ---------------------------------------------------------------- local store

TEST_F(DesktopTest, ClientIdentityIsGeneratedOnceDefaultsToTheHostAndIsEditable) {
    const auto first = identityOf(*client_);
    ASSERT_TRUE(Uuid::parse(first.id()).has_value()) << first.id();
    EXPECT_FALSE(first.name().empty());
    EXPECT_EQ(first.name(), QSysInfo::machineHostName().left(64).toStdString());
    ASSERT_EQ(first.color().size(), 7u) << first.color();
    EXPECT_EQ(first.color()[0], '#');
    EXPECT_EQ(status().client().id(), first.id());
    EXPECT_EQ(status().client().name(), first.name());

    subscribe();
    const auto mark = client_->events().size();
    auto r = setIdentity(*client_, "laptop", "#0072B2");
    ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
    EXPECT_EQ(r.client_identity().identity().id(), first.id()) << "the id never changes";
    EXPECT_EQ(r.client_identity().identity().name(), "laptop");
    EXPECT_EQ(r.client_identity().identity().color(), "#0072b2");
    auto changed = client_->waitEvent([](const v1::StateEvent& e) { return e.has_client_identity_changed(); }, mark);
    ASSERT_TRUE(changed.has_value());
    EXPECT_EQ(changed->client_identity_changed().name(), "laptop");
    EXPECT_EQ(auditCount("client.identity_changed", "laptop"), 1);

    // Validation: a bad colour or name changes nothing.
    EXPECT_EQ(setIdentity(*client_, "", "blue").error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(setIdentity(*client_, std::string("evil\x01name"), "").error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(setIdentity(*client_, std::string(65, 'x'), "").error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(identityOf(*client_).name(), "laptop");
    EXPECT_EQ(identityOf(*client_).color(), "#0072b2");

    // Persisted: the same identity after a restart; "default" returns to the derived colour.
    stopCore();
    startCore();
    EXPECT_EQ(identityOf(*client_).id(), first.id());
    EXPECT_EQ(identityOf(*client_).name(), "laptop");
    EXPECT_EQ(identityOf(*client_).color(), "#0072b2");
    EXPECT_EQ(setIdentity(*client_, "", "default").client_identity().identity().color(), first.color());

    ASSERT_EQ(setIdentity(*client_, "", "#0072b2").error().code(), v1::ERROR_CODE_OK);
    v1::ClientToCore exportReq;
    exportReq.mutable_export_data();
    const std::string exported = client_->request(exportReq).export_data().json();
    ASSERT_NE(exported.find("client.id"), std::string::npos) << "the export carries the settings table";

    // Another state directory is another client...
    stopCore();
    data_ = tmp_.path() + "/data-other";
    startCore();
    const auto second = identityOf(*client_);
    EXPECT_NE(second.id(), first.id());
    // ...and stays one when it imports the first controller's export: a clone would be two clients with one id.
    v1::ClientToCore importReq;
    importReq.mutable_import_data()->set_json(exported);
    importReq.mutable_import_data()->set_overwrite(true);
    ASSERT_EQ(client_->request(importReq).error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(identityOf(*client_).id(), second.id());
    EXPECT_EQ(identityOf(*client_).name(), second.name());
    EXPECT_EQ(identityOf(*client_).color(), second.color());
    stopCore();
    startCore();
    EXPECT_EQ(identityOf(*client_).id(), second.id());
    EXPECT_EQ(identityOf(*client_).name(), second.name());
}

TEST_F(DesktopTest, PlacementHistoryAndDesktopStateAreStoredPerControllerAndAnnouncedToOtherClients) {
    auto ep = addEndpoint("host-a", {});
    auto other = addEndpoint("host-b", {});
    subscribe();
    auto second = std::make_unique<ApiClient>(core_->socketPath());
    ASSERT_TRUE(second->connectAndHello(v1::CLIENT_KIND_CLI));
    ASSERT_EQ(second->request(subscribeRequest(false, false, false)).error().code(), v1::ERROR_CODE_OK);

    EXPECT_TRUE(placements(*client_).empty());
    const auto mineMark = client_->events().size(), theirsMark = second->events().size();
    auto p = placement(ep.id(), "firefox", "browser", "topo-desk", 100, 50, 1280, 900);
    p.set_desktop(2);
    p.set_snap("left");
    p.set_maximised(true);
    auto stored = putPlacement(*client_, p);
    ASSERT_EQ(stored.error().code(), v1::ERROR_CODE_OK) << stored.error().message();
    const auto row = stored.put_window_placement().placement();
    ASSERT_EQ(row.id().size(), 16u);
    EXPECT_GT(row.last_used_unix_ms(), 0);
    EXPECT_EQ(row.snap(), "left");
    EXPECT_EQ(row.desktop(), 2);
    EXPECT_TRUE(row.maximised());
    // The other client of this core hears about it; the writer does not get its own echo.
    EXPECT_TRUE(second->waitEvent([](const v1::StateEvent& e) { return e.has_window_placements_changed(); }, theirsMark)
                    .has_value());
    pump(100);
    for (std::size_t i = mineMark; i < client_->events().size(); ++i)
        EXPECT_FALSE(client_->events()[i].has_window_placements_changed());

    // Natural key (endpoint, app, title, ordinal, topology): replace in place; any component makes a new row.
    p.set_x(333);
    auto again = putPlacement(*client_, p);
    EXPECT_EQ(again.put_window_placement().placement().id(), row.id());
    auto laptop = p;
    laptop.set_topology("topo-laptop");
    laptop.set_x(10);
    ASSERT_EQ(putPlacement(*client_, laptop).error().code(), v1::ERROR_CODE_OK);
    auto secondWindow = p;
    secondWindow.set_ordinal(1);
    ASSERT_EQ(putPlacement(*client_, secondWindow).error().code(), v1::ERROR_CODE_OK);
    ASSERT_EQ(
        putPlacement(*client_, placement(other.id(), "firefox", "browser", "topo-desk", 1, 2, 3, 4)).error().code(),
        v1::ERROR_CODE_OK);
    EXPECT_EQ(placements(*client_).size(), 4u);
    const auto desk = placements(*client_, "topo-desk");
    ASSERT_EQ(desk.size(), 3u);
    int found = 0;
    for (const auto& d : desk)
        if (d.id() == row.id()) {
            ++found;
            EXPECT_EQ(d.x(), 333);
            EXPECT_EQ(d.width(), 1280u);
        }
    EXPECT_EQ(found, 1);
    {
        v1::ClientToCore req;
        req.mutable_list_window_placements()->set_endpoint_id(other.id());
        EXPECT_EQ(client_->request(req).list_window_placements().placements_size(), 1);
    }

    // Refusals.
    EXPECT_EQ(putPlacement(*client_, placement(Uuid::generate().toBytes(), "a", "", "t", 0, 0, 1, 1)).error().code(),
              v1::ERROR_CODE_NOT_FOUND);
    EXPECT_EQ(putPlacement(*client_, placement(ep.id(), "", "", "t", 0, 0, 1, 1)).error().code(),
              v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(putPlacement(*client_, placement(ep.id(), "a", "", "", 0, 0, 1, 1)).error().code(),
              v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(putPlacement(*client_, placement(ep.id(), "a", "", "t", 0, 0, 70000, 1)).error().code(),
              v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(placements(*client_).size(), 4u);

    // Desktop state: one JSON object per topology.
    auto putState = [&](const std::string& topo, const std::string& json) {
        v1::ClientToCore req;
        req.mutable_put_desktop_state()->set_topology_fingerprint(topo);
        req.mutable_put_desktop_state()->set_json(json);
        return client_->request(req).error().code();
    };
    auto getState = [&](const std::string& topo) {
        v1::ClientToCore req;
        req.mutable_get_desktop_state()->set_topology_fingerprint(topo);
        return client_->request(req).get_desktop_state();
    };
    EXPECT_EQ(getState("topo-desk").json(), "");
    EXPECT_EQ(putState("topo-desk", R"({"desktops":4,"pinned":["firefox.desktop"]})"), v1::ERROR_CODE_OK);
    EXPECT_EQ(putState("topo-laptop", R"({"desktops":2})"), v1::ERROR_CODE_OK);
    EXPECT_EQ(putState("topo-desk", "[1,2,3]"), v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(putState("topo-desk", "not json"), v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(putState("", "{}"), v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(putState("topo-desk", "{\"x\":\"" + std::string(300 * 1024, 'a') + "\"}"),
              v1::ERROR_CODE_RESOURCE_EXHAUSTED);
    EXPECT_EQ(getState("topo-desk").json(), R"({"desktops":4,"pinned":["firefox.desktop"]})");
    EXPECT_EQ(getState("").all_size(), 2);

    // Everything survives a restart of core; deleting an endpoint takes its placements along.
    second.reset();
    stopCore();
    startCore();
    EXPECT_EQ(placements(*client_).size(), 4u);
    EXPECT_EQ(getState("topo-laptop").json(), R"({"desktops":2})");
    {
        v1::ClientToCore del;
        del.mutable_delete_endpoint()->set_id(other.id());
        ASSERT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_OK);
    }
    EXPECT_EQ(placements(*client_).size(), 3u);
    // Delete one, then clear by filter, then everything.
    {
        v1::ClientToCore del;
        del.mutable_delete_window_placement()->set_id(row.id());
        auto r = client_->request(del);
        ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK);
        EXPECT_EQ(r.delete_window_placement().deleted(), 1u);
        EXPECT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_NOT_FOUND);
    }
    {
        v1::ClientToCore del;
        del.mutable_delete_window_placement()->set_clear(true);
        del.mutable_delete_window_placement()->set_topology_fingerprint("topo-laptop");
        EXPECT_EQ(client_->request(del).delete_window_placement().deleted(), 1u);
        del.mutable_delete_window_placement()->clear_topology_fingerprint();
        del.mutable_delete_window_placement()->set_endpoint_id(ep.id());
        EXPECT_EQ(client_->request(del).delete_window_placement().deleted(), 1u);
    }
    EXPECT_TRUE(placements(*client_).empty());
}

// ---------------------------------------------------------------- a protocol v2 agent

TEST_F(DesktopTest, OldAgentKeepsV2BehaviourAndTheNewSurfaceIsHonestlyUnsupported) {
    using seamless::Request;
    FakeSeamlessAgent agent(path("agent.sock"));  // offers max_version 2
    ASSERT_TRUE(agent.ok());
    auto ep = addEndpoint("old-agent", {{"seamless_agent", "unix:" + agent.path()}});
    ASSERT_EQ(client_->request(subscribeDesktop(true)).error().code(), v1::ERROR_CODE_OK);
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitFor(
        [&] { return client_->session(sid)->windows_size() == 2 && client_->session(sid)->seamless_input(); }, 15000));
    const auto s = *client_->session(sid);
    EXPECT_EQ(s.seamless_protocol(), 2u);
    EXPECT_FALSE(s.seamless_multi_input());
    EXPECT_FALSE(s.can_launch_apps());
    for (const auto& w : s.windows()) {
        EXPECT_FALSE(w.meta_v3());
        EXPECT_EQ(w.focus_client_id(), "");
        EXPECT_FALSE(w.focused_by_other());
    }
    {  // the single-owner input role of v2, unchanged
        v1::ClientToCore req;
        req.mutable_get_endpoint()->set_id(ep.id());
        const auto detail = client_->request(req).get_endpoint().endpoint().status().seamless_detail();
        EXPECT_NE(detail.find("input=owner"), std::string::npos) << detail;
    }
    // The controller hello stayed v2: no client identity on the wire.
    // (The fake records requests after the hello; a v3 request would be answered ok by it, so core
    // must not have sent any.)

    // Shared-state commands need v3.
    EXPECT_EQ(windowCommand(*client_, sid, 5, v1::WINDOW_ACTION_MAXIMIZE, true, 800, 600).error().code(),
              v1::ERROR_CODE_UNSUPPORTED);
    EXPECT_EQ(windowCommand(*client_, sid, 5, v1::WINDOW_ACTION_RESTORE).error().code(), v1::ERROR_CODE_UNSUPPORTED);
    EXPECT_EQ(windowCommand(*client_, sid, 5, v1::WINDOW_ACTION_FULLSCREEN).error().code(), v1::ERROR_CODE_UNSUPPORTED);
    // The old seamless-mode commands are exactly what they were: minimise minimises on the endpoint,
    // move moves, resize is a move_resize at the current position.
    ASSERT_EQ(windowCommand(*client_, sid, 5, v1::WINDOW_ACTION_MINIMIZE, false).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] { return agent.count(Request::Kind::Minimise, 5) == 1; }));
    ASSERT_EQ(windowCommand(*client_, sid, 5, v1::WINDOW_ACTION_MOVE, false, 0, 0, 77, 88).error().code(),
              v1::ERROR_CODE_OK);
    ASSERT_EQ(windowCommand(*client_, sid, 6, v1::WINDOW_ACTION_RESIZE, false, 300, 200).error().code(),
              v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] {
        return agent.count(Request::Kind::MoveResize, 5) == 1 && agent.count(Request::Kind::MoveResize, 6) == 1;
    }));
    for (const auto& r : agent.requests()) {
        if (r.kind != Request::Kind::MoveResize)
            continue;
        if (r.window == 5) {
            EXPECT_EQ(r.rect.x, 77);
            EXPECT_EQ(r.rect.y, 88);
        } else {
            EXPECT_EQ(r.rect.x, 60) << "resize keeps the window where it is";
            EXPECT_EQ(r.rect.y, 20);
            EXPECT_EQ(r.rect.w, 300);
            EXPECT_EQ(r.rect.h, 200);
        }
    }
    // A desktop-mode client: minimise is local (the stream is paused, the endpoint is not asked to
    // minimise), a move is refused, move_resize loses its position.
    ASSERT_TRUE(waitFor([&] { return agent.lastTier(6).has_value(); }));
    ASSERT_EQ(windowCommand(*client_, sid, 6, v1::WINDOW_ACTION_MINIMIZE, true).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] { return agent.lastTier(6) == seamless::StreamTier::Paused; }))
        << "local minimise pauses the stream";
    EXPECT_EQ(agent.count(Request::Kind::Minimise, 6), 0);
    EXPECT_EQ(client_->counter("desktop_local_minimise"), 1);
    {  // shown again by the shell: the usual visibility report
        v1::ClientToCore vis;
        vis.mutable_report_window_visibility()->set_session_id(sid);
        vis.mutable_report_window_visibility()->set_window_id(6);
        vis.mutable_report_window_visibility()->set_visibility(v1::VISIBILITY_TIER_VISIBLE);
        ASSERT_EQ(client_->request(vis).error().code(), v1::ERROR_CODE_OK);
        ASSERT_TRUE(waitFor([&] { return agent.lastTier(6) == seamless::StreamTier::Visible; }));
    }
    EXPECT_EQ(windowCommand(*client_, sid, 6, v1::WINDOW_ACTION_MOVE, true, 0, 0, 1, 2).error().code(),
              v1::ERROR_CODE_PERMISSION_DENIED);
    ASSERT_EQ(windowCommand(*client_, sid, 6, v1::WINDOW_ACTION_MOVE_RESIZE, true, 320, 240, 500, 400).error().code(),
              v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] { return agent.count(Request::Kind::MoveResize, 6) == 2; }));
    EXPECT_EQ(agent.requests().back().rect.x, 60) << "a desktop-mode client never moves a remote window";
    EXPECT_EQ(agent.requests().back().rect.y, 20);
    EXPECT_EQ(agent.requests().back().rect.w, 320);

    // Launcher, icons, statistics: absent, and said so.
    {
        v1::ClientToCore req;
        req.mutable_list_apps()->set_endpoint_id(ep.id());
        EXPECT_EQ(client_->request(req).error().code(), v1::ERROR_CODE_UNSUPPORTED);
        v1::ClientToCore launch;
        launch.mutable_launch_app()->set_endpoint_id(ep.id());
        launch.mutable_launch_app()->set_app_id("xterm.desktop");
        EXPECT_EQ(client_->request(launch).error().code(), v1::ERROR_CODE_UNSUPPORTED);
        EXPECT_EQ(auditCount("app.launch"), 0) << "nothing was launched, nothing is audited as launched";
        v1::ClientToCore icon;
        icon.mutable_get_window_icon()->set_session_id(sid);
        icon.mutable_get_window_icon()->set_window_id(5);
        auto ir = client_->request(icon);
        EXPECT_EQ(ir.error().code(), v1::ERROR_CODE_OK);
        EXPECT_EQ(ir.get_window_icon().serial(), 0u) << "no icon serial from a v2 agent: the window has no icon";
        icon.mutable_get_window_icon()->set_window_id(999);
        EXPECT_EQ(client_->request(icon).error().code(), v1::ERROR_CODE_NOT_FOUND);
    }
    auto stats = hostStatsOf(*client_, ep.id());
    ASSERT_TRUE(stats.has_value());
    EXPECT_FALSE(stats->online());
    EXPECT_FALSE(stats->can_launch());
    EXPECT_EQ(stats->agent_protocol(), 2u);
    EXPECT_EQ(stats->sampled_unix_ms(), 0);
    EXPECT_TRUE(presenceOf(*client_, ep.id()).empty());
    EXPECT_EQ(client_->counter("host_stats_subscriptions"), 0);
}

// ---------------------------------------------------------------- two clients, one agent

TEST_F(DesktopTest, TwoCoresShareOneAgentPresenceFocusSizeLaunchAndStats) {
    if (!PrivateDesktop::available())
        GTEST_SKIP() << PrivateDesktop::missing();
    if (!SecondCore::available())
        GTEST_SKIP() << "remotewm-core binary not next to the test binary";

    // The endpoint: a private X desktop with one terminal and a launcher entry of its own.
    const QString xdg = tmp_.path() + "/endpoint-xdg";
    QDir().mkpath(xdg + "/applications");
    const std::string typed = path("typed.txt");
    {
        std::ofstream entry((xdg + "/applications/remotewm-test-term.desktop").toStdString());
        entry << "[Desktop Entry]\nType=Application\nName=RemoteWM Test "
                 "Terminal\nGenericName=Terminal\nComment=launched by the desktop test\n"
                 "Categories=System;TerminalEmulator;\nExec=xterm -T launched-by-remotewm -geometry 40x8+600+400 -e "
                 "sleep 600 %U\n";
    }
    PrivateDesktop desk;
    desk.setEnv("XDG_DATA_HOME", xdg);
    ASSERT_TRUE(desk.start()) << "private Xvfb desktop / agent did not start";
    desk.xterm("shared-term", "80x20+40+60", QString::fromStdString("cat > " + typed));
    const std::string agentAt = "tcp:" + std::to_string(desk.port());

    // Client A: this process. Client B: a real remotewm-core process with its own state directory.
    ASSERT_EQ(setIdentity(*client_, "laptop", "#0072b2").error().code(), v1::ERROR_CODE_OK);
    SecondCore coreB;
    ASSERT_TRUE(coreB.start(tmp_.path() + "/second")) << "second remotewm-core did not start";
    ApiClient& a = *client_;
    ApiClient& b = coreB.api();
    ASSERT_EQ(setIdentity(b, "home-desktop", "#d55e00").error().code(), v1::ERROR_CODE_OK);
    const auto idA = identityOf(a), idB = identityOf(b);
    ASSERT_NE(idA.id(), idB.id()) << "separate state directories are separate clients";

    ASSERT_EQ(a.request(subscribeDesktop(false)).error().code(), v1::ERROR_CODE_OK);
    ASSERT_EQ(b.request(subscribeDesktop(true)).error().code(), v1::ERROR_CODE_OK);
    const auto epA = addEndpointOn(a, "shared-host", {{"seamless_agent", agentAt}});
    const auto epB = addEndpointOn(b, "shared-host", {{"seamless_agent", agentAt}});
    const std::string sidA = connectOn(a, epA), sidB = connectOn(b, epB);
    ASSERT_TRUE(a.waitState(sidA, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(b.waitState(sidB, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(
        waitFor([&] { return windowTitled(a, sidA, "shared-term") && windowTitled(b, sidB, "shared-term"); }, 25000))
        << "both clients must see the endpoint's window";
    ASSERT_TRUE(waitFor(
        [&] { return a.session(sidA)->seamless_protocol() >= 3 && b.session(sidB)->seamless_protocol() >= 3; }, 10000))
        << "the agent must speak protocol v3 (or newer) to both (A: " << a.session(sidA)->seamless_protocol()
        << ", B: " << b.session(sidB)->seamless_protocol() << ")";
    const std::uint64_t win = windowTitled(a, sidA, "shared-term")->window_id();
    ASSERT_EQ(windowTitled(b, sidB, "shared-term")->window_id(), win);

    // ---- multi-client input: nobody is an observer.
    ASSERT_TRUE(waitFor([&] { return a.session(sidA)->seamless_input() && b.session(sidB)->seamless_input(); }, 15000));
    EXPECT_TRUE(a.session(sidA)->seamless_multi_input());
    EXPECT_TRUE(b.session(sidB)->seamless_multi_input());
    for (auto* api : {&a, &b}) {
        v1::ClientToCore req;
        req.mutable_get_endpoint()->set_alias_or_name("shared-host");
        const auto detail = api->request(req).get_endpoint().endpoint().status().seamless_detail();
        EXPECT_NE(detail.find("input=shared"), std::string::npos) << detail;
    }

    // ---- presence: each sees both, with names and colours, and knows which one it is.
    ASSERT_TRUE(
        waitFor([&] { return presenceOf(a, epA.id()).size() == 2 && presenceOf(b, epB.id()).size() == 2; }, 10000));
    for (auto [api, ep, self, other] : {std::tuple{&a, &epA, &idA, &idB}, std::tuple{&b, &epB, &idB, &idA}}) {
        int selves = 0, others = 0;
        for (const auto& c : presenceOf(*api, ep->id())) {
            if (c.self()) {
                ++selves;
                EXPECT_EQ(c.id(), self->id());
                EXPECT_EQ(c.name(), self->name());
                EXPECT_EQ(c.color(), self->color());
            } else {
                ++others;
                EXPECT_EQ(c.id(), other->id());
                EXPECT_EQ(c.name(), other->name());
                EXPECT_EQ(c.color(), other->color());
            }
            EXPECT_TRUE(c.input());
        }
        EXPECT_EQ(selves, 1);
        EXPECT_EQ(others, 1);
    }
    EXPECT_TRUE(a.waitEvent([&](const v1::StateEvent& e) {
                     return e.has_presence_changed() && e.presence_changed().presence().clients_size() == 2;
                 }).has_value());

    // ---- metadata of protocol v3.
    {
        const auto w = *windowOf(a, sidA, win);
        EXPECT_TRUE(w.meta_v3());
        EXPECT_NE(QString::fromStdString(w.wm_class()).toLower().indexOf("xterm"), -1) << w.wm_class();
        EXPECT_FALSE(w.wm_instance().empty());
        EXPECT_GT(w.inc_width(), 1u) << "a terminal resizes in character cells";
        EXPECT_GT(w.inc_height(), 1u);
        EXPECT_FALSE(w.maximised());
    }

    // ---- placement history is per client: each stores its own arrangement of the same window.
    const auto wA = *windowOf(a, sidA, win);
    ASSERT_EQ(putPlacement(a, placement(epA.id(), "xterm", "shared-term", "laptop-1x", 20, 30, wA.rect().width(),
                                        wA.rect().height()))
                  .error()
                  .code(),
              v1::ERROR_CODE_OK);
    ASSERT_EQ(putPlacement(b, placement(epB.id(), "xterm", "shared-term", "desk-3x", 2600, 400, wA.rect().width(),
                                        wA.rect().height()))
                  .error()
                  .code(),
              v1::ERROR_CODE_OK);
    ASSERT_EQ(placements(a).size(), 1u);
    ASSERT_EQ(placements(b).size(), 1u);
    EXPECT_EQ(placements(a)[0].x(), 20);
    EXPECT_EQ(placements(a)[0].topology(), "laptop-1x");
    EXPECT_EQ(placements(b)[0].x(), 2600);
    EXPECT_EQ(placements(b)[0].topology(), "desk-3x");

    // ---- size is shared: a resize by A is what both see; the remote position does not change.
    const auto before = *windowOf(b, sidB, win);
    ASSERT_EQ(windowCommand(a, sidA, win, v1::WINDOW_ACTION_RESIZE, true, 600, 300).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor(
        [&] {
            const auto x = windowOf(a, sidA, win), y = windowOf(b, sidB, win);
            return x && y && x->rect().width() != before.rect().width() && x->rect().width() == y->rect().width() &&
                   x->rect().height() == y->rect().height() && x->rect().height() != before.rect().height();
        },
        10000))
        << "A: " << windowOf(a, sidA, win)->rect().ShortDebugString()
        << " B: " << windowOf(b, sidB, win)->rect().ShortDebugString();
    const auto resized = *windowOf(b, sidB, win);
    EXPECT_LE(resized.rect().width(), 600u);
    EXPECT_GT(resized.rect().width(), 600u - 2 * before.inc_width());  // size hints: whole character cells
    EXPECT_LE(resized.rect().height(), 300u);
    EXPECT_GT(resized.rect().height(), 300u - 2 * before.inc_height());
    // A desktop-mode client can never move it.
    EXPECT_EQ(windowCommand(a, sidA, win, v1::WINDOW_ACTION_MOVE, true, 0, 0, 5, 5).error().code(),
              v1::ERROR_CODE_PERMISSION_DENIED);
    ASSERT_EQ(windowCommand(b, sidB, win, v1::WINDOW_ACTION_MOVE_RESIZE, true, 500, 280, 900, 500).error().code(),
              v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor(
        [&] {
            const auto x = windowOf(a, sidA, win);
            return x && x->rect().width() <= 500 && x->rect().width() != resized.rect().width();
        },
        10000));
    pump(300);
    EXPECT_EQ(windowOf(a, sidA, win)->rect().x(), resized.rect().x())
        << "the position of a desktop-mode move_resize is dropped";
    EXPECT_EQ(windowOf(a, sidA, win)->rect().y(), resized.rect().y());
    EXPECT_EQ(windowOf(a, sidA, win)->rect().width(), windowOf(b, sidB, win)->rect().width());

    // ---- maximise is shared state: B asks with its own work area, both follow, restore undoes it.
    const auto beforeMax = *windowOf(a, sidA, win);
    ASSERT_EQ(windowCommand(b, sidB, win, v1::WINDOW_ACTION_MAXIMIZE, true, 1000, 700).error().code(),
              v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor(
        [&] {
            const auto x = windowOf(a, sidA, win), y = windowOf(b, sidB, win);
            return x && y && x->maximised() && y->maximised() && x->rect().width() == y->rect().width();
        },
        10000))
        << "both clients must see the window maximised";
    {
        const auto x = *windowOf(a, sidA, win);
        EXPECT_GT(x.rect().width(), beforeMax.rect().width());
        EXPECT_LE(x.rect().width(), 1000u) << "never larger than the requesting client's work area";
        EXPECT_LE(x.rect().height(), 700u);
        EXPECT_TRUE(x.state_flags() & v1::WINDOW_STATE_FLAG_MAXIMIZED);
    }
    ASSERT_EQ(windowCommand(a, sidA, win, v1::WINDOW_ACTION_RESTORE).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor(
        [&] {
            const auto x = windowOf(a, sidA, win), y = windowOf(b, sidB, win);
            return x && y && !x->maximised() && !y->maximised() && y->rect().width() == beforeMax.rect().width();
        },
        10000));

    // ---- minimise by a desktop-mode client is local: nothing changes for the other client.
    ASSERT_EQ(windowCommand(a, sidA, win, v1::WINDOW_ACTION_MINIMIZE, true).error().code(), v1::ERROR_CODE_OK);
    pump(500);
    EXPECT_FALSE(windowOf(b, sidB, win)->state_flags() & v1::WINDOW_STATE_FLAG_MINIMIZED);
    EXPECT_FALSE(windowOf(a, sidA, win)->state_flags() & v1::WINDOW_STATE_FLAG_MINIMIZED);
    EXPECT_TRUE(windowOf(b, sidB, win)->state_flags() & v1::WINDOW_STATE_FLAG_VISIBLE);
    EXPECT_EQ(a.counter("desktop_local_minimise"), 1);
    {
        v1::ClientToCore vis;
        vis.mutable_report_window_visibility()->set_session_id(sidA);
        vis.mutable_report_window_visibility()->set_window_id(win);
        vis.mutable_report_window_visibility()->set_visibility(v1::VISIBILITY_TIER_VISIBLE);
        ASSERT_EQ(a.request(vis).error().code(), v1::ERROR_CODE_OK);
    }

    // ---- focus ownership: the client that focused the window, by name and colour, for the other one.
    ASSERT_EQ(windowCommand(a, sidA, win, v1::WINDOW_ACTION_FOCUS).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor(
        [&] {
            const auto y = windowOf(b, sidB, win);
            return y && y->focus_client_id() == idA.id() && y->focused_by_other();
        },
        10000))
        << "B must see that A focused the window: " << windowOf(b, sidB, win)->ShortDebugString();
    {
        const auto y = *windowOf(b, sidB, win);
        EXPECT_EQ(y.focus_client_name(), "laptop");
        EXPECT_EQ(y.focus_client_color(), "#0072b2");
        EXPECT_TRUE(y.state_flags() & v1::WINDOW_STATE_FLAG_FOCUSED);
    }
    ASSERT_TRUE(waitFor(
        [&] {
            const auto x = windowOf(a, sidA, win);
            return x && x->focus_client_id() == idA.id();
        },
        10000));
    EXPECT_FALSE(windowOf(a, sidA, win)->focused_by_other()) << "our own focus is never 'another client'";
    EXPECT_EQ(windowOf(a, sidA, win)->focus_client_name(), "laptop");
    // ...and the other way round.
    ASSERT_EQ(windowCommand(b, sidB, win, v1::WINDOW_ACTION_FOCUS).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor(
        [&] {
            const auto x = windowOf(a, sidA, win);
            return x && x->focus_client_id() == idB.id() && x->focused_by_other() &&
                   x->focus_client_name() == "home-desktop" && x->focus_client_color() == "#d55e00";
        },
        10000))
        << windowOf(a, sidA, win)->ShortDebugString();
    ASSERT_TRUE(waitFor(
        [&] {
            return !windowOf(b, sidB, win)->focused_by_other() && windowOf(b, sidB, win)->focus_client_id() == idB.id();
        },
        10000));

    // ---- both type into the same window: A "a", B "b", A Return.
    auto key = [&](ApiClient& api, const std::string& sid, std::uint32_t keysym, std::uint32_t usage) {
        for (bool pressed : {true, false}) {
            v1::ClientToCore in;
            auto* k = in.mutable_input()->mutable_keyboard();
            k->set_session_id(sid);
            k->set_window_id(win);
            k->set_keysym(keysym);
            k->set_physical_usage(usage);
            k->set_pressed(pressed);
            api.fire(in);
        }
    };
    auto focusSession = [&](ApiClient& api, const std::string& sid) {
        v1::ClientToCore req;
        req.mutable_report_focus()->mutable_focus()->set_session_id(sid);
        req.mutable_report_focus()->mutable_focus()->set_window_id(win);
        ASSERT_EQ(api.request(req).error().code(), v1::ERROR_CODE_OK);
        ASSERT_TRUE(api.waitState(sid, v1::SESSION_STATE_CONNECTED_FOCUSED));
    };
    focusSession(a, sidA);
    focusSession(b, sidB);
    if (HasFatalFailure())
        return;
    ASSERT_TRUE(waitFor([&] { return !a.events().empty(); }));
    // Window input needs the window's stream on each controller.
    auto streamReady = [&](ApiClient& api, const std::string& sid) {
        auto w = windowOf(api, sid, win);
        return w && !w->surface_id().empty();
    };
    ASSERT_TRUE(waitFor([&] { return streamReady(a, sidA) && streamReady(b, sidB); }, 20000))
        << "per-window streams on both clients";
    key(a, sidA, 'a', remotewm::input::key::A);
    ASSERT_TRUE(waitFor([&] { return a.counter("seamless_input_acked") >= 2; }, 10000));
    key(b, sidB, 'b', remotewm::input::key::B);
    ASSERT_TRUE(waitFor([&] { return b.counter("seamless_input_acked") >= 2; }, 10000));
    key(a, sidA, 0xff0d, remotewm::input::key::Enter);
    auto typedText = [&] {
        std::ifstream in(typed);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    ASSERT_TRUE(waitFor([&] { return typedText() == "ab\n"; }, 10000)) << "typed: '" << typedText() << "'";
    EXPECT_EQ(a.counter("seamless_input_dropped_observer"), 0);
    EXPECT_EQ(b.counter("seamless_input_dropped_observer"), 0);
    // The last typist is the focus owner.
    ASSERT_TRUE(waitFor([&] { return windowOf(b, sidB, win)->focus_client_id() == idA.id(); }, 10000));

    // ---- launcher: the catalogue, launch by id (audited), the new window appears for both clients.
    v1::ClientToCore list;
    list.mutable_list_apps()->set_endpoint_id(epA.id());
    auto apps = a.request(list, 20000);
    ASSERT_EQ(apps.error().code(), v1::ERROR_CODE_OK) << apps.error().message();
    bool listed = false;
    for (const auto& app : apps.list_apps().apps())
        if (app.id() == "remotewm-test-term.desktop") {
            listed = true;
            EXPECT_EQ(app.name(), "RemoteWM Test Terminal");
            EXPECT_EQ(app.generic_name(), "Terminal");
            EXPECT_EQ(app.comment(), "launched by the desktop test");
            EXPECT_GE(app.categories_size(), 1);
        }
    ASSERT_TRUE(listed) << apps.list_apps().apps_size() << " apps listed, the test entry is not among them";
    EXPECT_FALSE(apps.list_apps().from_cache());
    EXPECT_TRUE(a.request(list).list_apps().from_cache()) << "the second listing is served from core's cache";
    EXPECT_TRUE(a.session(sidA)->can_launch_apps());
    v1::ClientToCore launch;
    launch.mutable_launch_app()->set_endpoint_id(epA.id());
    // Never a command line, never an unknown id.
    launch.mutable_launch_app()->set_app_id("xterm -e sh");
    EXPECT_EQ(a.request(launch).error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);
    launch.mutable_launch_app()->set_app_id("../../bin/sh");
    EXPECT_EQ(a.request(launch).error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);
    launch.mutable_launch_app()->set_app_id("no-such-app.desktop");
    EXPECT_EQ(a.request(launch, 15000).error().code(), v1::ERROR_CODE_NOT_FOUND);
    // Not under the shield.
    ASSERT_EQ(a.invoke("security.shield").error().code(), v1::ERROR_CODE_OK);
    launch.mutable_launch_app()->set_app_id("remotewm-test-term.desktop");
    EXPECT_EQ(a.request(launch).error().code(), v1::ERROR_CODE_UNAVAILABLE);
    EXPECT_EQ(windowCommand(a, sidA, win, v1::WINDOW_ACTION_MAXIMIZE, true, 800, 600).error().code(),
              v1::ERROR_CODE_UNAVAILABLE);
    EXPECT_EQ(auditCount("app.launch", "remotewm-test-term.desktop"), 0);
    ASSERT_EQ(a.invoke("security.unshield").error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] { return !status().shield_active(); }));
    EXPECT_FALSE(windowTitled(a, sidA, "launched-by-remotewm").has_value());
    auto launched = a.request(launch, 15000);
    ASSERT_EQ(launched.error().code(), v1::ERROR_CODE_OK) << launched.error().message();
    ASSERT_TRUE(waitFor(
        [&] { return windowTitled(a, sidA, "launched-by-remotewm") && windowTitled(b, sidB, "launched-by-remotewm"); },
        20000))
        << "the launched application's window must appear on both clients";
    EXPECT_EQ(windowTitled(a, sidA, "launched-by-remotewm")->window_id(),
              windowTitled(b, sidB, "launched-by-remotewm")->window_id());
    ASSERT_TRUE(waitFor([&] { return auditCount("app.launch", "remotewm-test-term.desktop") == 1; }));
    for (const auto& e : a.events())
        if (e.has_audit() && e.audit().action() == "app.launch" &&
            e.audit().detail().find("remotewm-test-term") != std::string::npos) {
            EXPECT_EQ(e.audit().endpoint_id(), epA.id());
            const auto meta = QJsonDocument::fromJson(QByteArray::fromStdString(e.audit().detail())).object();
            EXPECT_EQ(meta.value("app").toString(), QString("remotewm-test-term.desktop"));
            EXPECT_EQ(meta.size(), 2) << "metadata only: the action and the app id";
        }
    EXPECT_EQ(a.counter("desktop_app_launch_ok"), 1);

    // ---- icons: the window gets one (2x2, opaque red / translucent blue), every client sees a new serial,
    // core fetches the pixels once per serial.
    if (PrivateDesktop::haveProgram("xprop")) {
        const std::uint32_t serialBefore = windowOf(a, sidA, win)->icon_serial();
        // _NET_WM_ICON: width, height, then ARGB pixels.
        ASSERT_EQ(desk.run("xprop", {"-id", QString::number(win), "-f", "_NET_WM_ICON", "32c", "-set", "_NET_WM_ICON",
                                     "2, 2, 4294901760, 4294901760, 2147483903, 2147483903"}),
                  0);
        ASSERT_TRUE(waitFor(
            [&] {
                const auto x = windowOf(a, sidA, win), y = windowOf(b, sidB, win);
                return x && y && x->icon_serial() != 0 && x->icon_serial() != serialBefore &&
                       y->icon_serial() == x->icon_serial();
            },
            10000))
            << "an icon change must reach both clients as a new icon serial";
        const auto w = *windowOf(a, sidA, win);
        v1::ClientToCore icon;
        icon.mutable_get_window_icon()->set_session_id(sidA);
        icon.mutable_get_window_icon()->set_window_id(win);
        auto ir = a.request(icon, 10000);
        ASSERT_EQ(ir.error().code(), v1::ERROR_CODE_OK) << ir.error().message();
        EXPECT_EQ(ir.get_window_icon().serial(), w.icon_serial());
        EXPECT_EQ(ir.get_window_icon().format(), "argb32");
        ASSERT_EQ(ir.get_window_icon().width(), 2u);
        ASSERT_EQ(ir.get_window_icon().height(), 2u);
        ASSERT_EQ(ir.get_window_icon().data().size(), 16u);
        // B,G,R,A per pixel: 0xFFFF0000 = opaque red, 0x800000FF = half-transparent blue.
        EXPECT_EQ(ir.get_window_icon().data().substr(0, 4), std::string("\x00\x00\xff\xff", 4));
        EXPECT_EQ(ir.get_window_icon().data().substr(12, 4), std::string("\xff\x00\x00\x80", 4));
        const auto asked = a.counter("desktop_icon_requests");
        EXPECT_EQ(a.request(icon).get_window_icon().data(), ir.get_window_icon().data());
        EXPECT_EQ(a.counter("desktop_icon_requests"), asked) << "the second answer comes from core's cache";
        // The other client fetches the same pixels through its own core.
        icon.mutable_get_window_icon()->set_session_id(sidB);
        auto irB = b.request(icon, 10000);
        ASSERT_EQ(irB.error().code(), v1::ERROR_CODE_OK) << irB.error().message();
        EXPECT_EQ(irB.get_window_icon().data(), ir.get_window_icon().data());
        // A window without an icon answers with serial 0, not with an error.
        const auto plain = *windowTitled(a, sidA, "launched-by-remotewm");
        if (plain.icon_serial() == 0) {
            icon.mutable_get_window_icon()->set_session_id(sidA);
            icon.mutable_get_window_icon()->set_window_id(plain.window_id());
            auto none = a.request(icon, 10000);
            EXPECT_EQ(none.error().code(), v1::ERROR_CODE_OK);
            EXPECT_EQ(none.get_window_icon().serial(), 0u);
            EXPECT_TRUE(none.get_window_icon().data().empty());
        }
    } else {
        std::printf("[desktop] xprop not available: icon transfer not exercised\n");
    }

    // ---- host statistics: on request (A, never subscribed to them) and as events (B subscribed).
    ASSERT_TRUE(waitFor(
        [&] {
            auto h = hostStatsOf(a, epA.id());
            return h && h->sampled_unix_ms() != 0;
        },
        10000))
        << "GetHostStats must make core pull statistics from the agent";
    {
        const auto h = *hostStatsOf(a, epA.id());
        EXPECT_TRUE(h.online());
        EXPECT_TRUE(h.can_launch());
        EXPECT_GE(h.agent_protocol(), 3u);  // v3 or a newer agent (v4 adds transfers)
        EXPECT_FALSE(h.hostname().empty());
        EXPECT_GE(h.cpus(), 1u);
        EXPECT_GT(h.mem_total(), 0u);
        EXPECT_LE(h.mem_available(), h.mem_total());
        EXPECT_GE(h.cpu_percent(), 0.0);
        EXPECT_LE(h.cpu_percent(), 100.0);
        EXPECT_GE(h.windows(), 2u);
        EXPECT_GT(h.uptime_s(), 0u);
    }
    for (const auto& e : a.events())
        EXPECT_FALSE(e.has_host_stats_changed()) << "only host_stats subscribers get the events";
    auto statEvent = b.waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_host_stats_changed() && e.host_stats_changed().host().sampled_unix_ms() != 0;
        },
        0, 10000);
    ASSERT_TRUE(statEvent.has_value()) << "a host_stats subscriber gets samples without asking";
    EXPECT_EQ(statEvent->host_stats_changed().host().endpoint_id(), epB.id());
    EXPECT_GE(statEvent->host_stats_changed().host().cpus(), 1u);
    const auto samples =
        static_cast<int>(std::count_if(b.events().begin(), b.events().end(), [](const v1::StateEvent& e) {
            return e.has_host_stats_changed() && e.host_stats_changed().host().sampled_unix_ms() != 0;
        }));
    ASSERT_TRUE(waitFor(
        [&] {
            return std::count_if(b.events().begin(), b.events().end(), [](const v1::StateEvent& e) {
                       return e.has_host_stats_changed() && e.host_stats_changed().host().sampled_unix_ms() != 0;
                   }) > samples;
        },
        8000))
        << "periodic";

    // ---- the CLI of client A shows the same picture.
    if (QFile::exists(QCoreApplication::applicationDirPath() + "/remotewm")) {
        auto remotewm = [&](const QStringList& args) {
            QProcess p;
            p.start(QCoreApplication::applicationDirPath() + "/remotewm",
                    QStringList{"--socket", core_->socketPath()} + args);
            p.waitForStarted(5000);
            waitFor([&] { return p.state() == QProcess::NotRunning; }, 20000);
            return std::pair<int, std::string>(p.exitCode(),
                                               (p.readAllStandardOutput() + p.readAllStandardError()).toStdString());
        };
        auto [rcList, windows] = remotewm({"window", "list"});
        EXPECT_EQ(rcList, 0) << windows;
        EXPECT_NE(windows.find("shared-host"), std::string::npos) << windows;
        EXPECT_NE(windows.find("shared-term"), std::string::npos) << windows;
        EXPECT_NE(windows.find("launched-by-remotewm"), std::string::npos) << windows;
        EXPECT_NE(windows.find("laptop (this client)"), std::string::npos) << windows;
        auto [rcPresence, presence] = remotewm({"presence", "shared-host"});
        EXPECT_EQ(rcPresence, 0) << presence;
        EXPECT_NE(presence.find("home-desktop"), std::string::npos) << presence;
        EXPECT_NE(presence.find("#d55e00"), std::string::npos) << presence;
        auto [rcStats, stats] = remotewm({"host", "stats"});
        EXPECT_EQ(rcStats, 0) << stats;
        EXPECT_NE(stats.find("shared-host"), std::string::npos) << stats;
        auto [rcApps, appList] = remotewm({"app", "list", "shared-host"});
        EXPECT_EQ(rcApps, 0) << appList;
        EXPECT_NE(appList.find("remotewm-test-term.desktop"), std::string::npos) << appList;
        auto [rcResize, resizeOut] = remotewm({"window", "resize", "shared-host", QString::number(win), "640x200"});
        EXPECT_EQ(rcResize, 0) << resizeOut;
        EXPECT_TRUE(waitFor(
            [&] {
                return windowOf(b, sidB, win)->rect().width() <= 640 && windowOf(b, sidB, win)->rect().width() > 600;
            },
            10000))
            << "a resize from the CLI of client A is seen by client B: "
            << windowOf(b, sidB, win)->rect().ShortDebugString();
        auto [rcPlacement, placementOut] = remotewm({"placement", "list"});
        EXPECT_EQ(rcPlacement, 0) << placementOut;
        EXPECT_NE(placementOut.find("laptop-1x"), std::string::npos) << placementOut;
        EXPECT_EQ(placementOut.find("desk-3x"), std::string::npos) << "client B's placements are not client A's";
        auto [rcClient, clientOut] = remotewm({"client", "show"});
        EXPECT_EQ(rcClient, 0) << clientOut;
        EXPECT_NE(clientOut.find("laptop"), std::string::npos) << clientOut;
    }

    // ---- one client leaves: the other is told, and focus ownership it held is no longer attributed.
    const auto mark = a.events().size();
    coreB.stop();
    ASSERT_TRUE(waitFor([&] { return presenceOf(a, epA.id()).size() == 1; }, 10000));
    EXPECT_TRUE(presenceOf(a, epA.id())[0].self());
    EXPECT_TRUE(a.waitEvent(
                     [&](const v1::StateEvent& e) {
                         return e.has_presence_changed() && e.presence_changed().presence().clients_size() == 1;
                     },
                     mark)
                    .has_value());
    EXPECT_TRUE(waitFor([&] { return !windowOf(a, sidA, win)->focused_by_other(); }, 5000));
}
