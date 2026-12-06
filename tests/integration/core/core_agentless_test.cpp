// ADR 0011 tier 0 through core with the mock worker's RemoteApp simulation: the pinned RemoteApp list is the
// launcher, launches reach the worker with a quoted command line, RAIL windows are RemoteWindows of the session
// (crops), desktop-mode window commands keep positions local, `auto` falls back to the full desktop when the
// server refuses, and endpoints report their tier.
#include "core_fixture.h"

using namespace remotewm_core_test;

namespace {

class AgentlessTest : public CoreTest {
protected:
    v1::Endpoint addRemoteAppEndpoint(const std::string& name, const std::string& mode, const std::string& rec,
                                      std::map<std::string, std::string> extra = {}) {
        extra["seamless"] = mode;
        extra["mock.record_file"] = rec;
        extra["mock.caps_protocol"] = "rdp";
        return addEndpoint(name, extra, {}, [](v1::Endpoint& e) {
            auto* p = e.mutable_profiles(0);
            auto* a = p->add_remote_apps();
            a->set_program("C:\\Windows\\System32\\notepad.exe");
            a->add_args("C:\\Users\\remotewm user\\notes.txt");
            a->add_args("x\" & calc.exe & \"");
            auto* b = p->add_remote_apps();
            b->set_program("||calc");
            b->set_name("Calculator");
            auto* m = p->add_remote_apps();
            m->set_program("C:\\missing.exe");
        });
    }
    v1::Response windowCommand(const std::string& sid, std::uint64_t id, v1::WindowAction action, bool desktopMode,
                               int x = 0, int y = 0, unsigned w = 0, unsigned h = 0) {
        v1::ClientToCore req;
        auto* c = req.mutable_window_command()->mutable_command();
        c->set_session_id(sid);
        c->set_window_id(id);
        c->set_action(action);
        c->set_desktop_mode(desktopMode);
        c->mutable_rect()->set_x(x);
        c->mutable_rect()->set_y(y);
        c->mutable_rect()->set_width(w);
        c->mutable_rect()->set_height(h);
        return client_->request(req);
    }
    v1::Endpoint endpoint(const std::string& id) {
        v1::ClientToCore req;
        req.mutable_list_endpoints();
        for (const auto& e : client_->request(req).list_endpoints().endpoints())
            if (e.id() == id)
                return e;
        return {};
    }
};

TEST_F(AgentlessTest, RemoteAppLauncherWindowsAndCommands) {
    subscribe();
    const std::string rec = path("rail.rec");
    auto ep = addRemoteAppEndpoint("win-rail", "rail", rec);
    // Ids are assigned by core and unique; names are derived from the program.
    ASSERT_EQ(ep.profiles(0).remote_apps_size(), 3);
    EXPECT_EQ(ep.profiles(0).remote_apps(0).id(), "notepad");
    EXPECT_EQ(ep.profiles(0).remote_apps(1).id(), "calculator");
    EXPECT_EQ(ep.profiles(0).remote_apps(2).name(), "missing");
    EXPECT_EQ(ep.status().tier(), "agentless_rdp_remoteapp");
    EXPECT_EQ(ep.status().tier_label(), "Agentless (RDP + RemoteApp)");
    EXPECT_FALSE(ep.status().tier_upgrade().empty());

    // The launcher is the pinned list, also before connecting.
    v1::ClientToCore list;
    list.mutable_list_apps()->set_endpoint_id(ep.id());
    auto apps = client_->request(list);
    ASSERT_EQ(apps.error().code(), v1::ERROR_CODE_OK) << apps.error().message();
    ASSERT_EQ(apps.list_apps().apps_size(), 3);
    EXPECT_EQ(apps.list_apps().apps(1).name(), "Calculator");

    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitFor([&] {
        auto s = client_->session(sid);
        return s && s->rail_state() == "active";
    }));
    auto s = client_->session(sid);
    EXPECT_EQ(s->seamless_mode(), "region_carved");
    EXPECT_EQ(s->seamless_source(), "rail");
    EXPECT_TRUE(s->can_launch_apps());
    EXPECT_TRUE(recordedLine(rec, "connect "));
    ASSERT_TRUE(waitFor([&] { return endpoint(ep.id()).status().seamless_source() == "rail"; }));

    // Launch: one quoted command line, never a shell string.
    v1::ClientToCore launch;
    launch.mutable_launch_app()->set_endpoint_id(ep.id());
    launch.mutable_launch_app()->set_app_id("notepad");
    auto lr = client_->request(launch);
    ASSERT_EQ(lr.error().code(), v1::ERROR_CODE_OK) << lr.error().message();
    const std::string expectedArgs = "\"C:\\Users\\remotewm user\\notes.txt\" \"x\\\" & calc.exe & \\\"\"";
    EXPECT_TRUE(recordedLine(rec, "rail_launch program=C:\\Windows\\System32\\notepad.exe dir= args=" +
                                      QByteArray::fromStdString(expectedArgs).toHex().toStdString()));
    // Its window is a RemoteWindow of the session: a crop (no surface of its own).
    std::optional<v1::RemoteWindow> win;
    ASSERT_TRUE(waitFor([&] {
        for (const auto& e : client_->events())
            if (e.has_window_added() && e.window_added().window().session_id() == sid)
                win = e.window_added().window();
        return win.has_value();
    }));
    EXPECT_TRUE(win->surface_id().empty());
    EXPECT_EQ(win->title(), "C:\\Windows\\System32\\notepad.exe");
    // An unknown id and a program the host lacks fail honestly; the audit records the launch.
    launch.mutable_launch_app()->set_app_id("nope");
    EXPECT_EQ(client_->request(launch).error().code(), v1::ERROR_CODE_NOT_FOUND);
    launch.mutable_launch_app()->set_app_id("missing");
    EXPECT_EQ(client_->request(launch).error().code(), v1::ERROR_CODE_NOT_FOUND);

    // Desktop-mode commands: positions are local (MOVE refused, MOVE_RESIZE becomes a resize, MINIMIZE never
    // reaches the endpoint); maximise / close are shared.
    const auto id = win->window_id();
    EXPECT_EQ(windowCommand(sid, id, v1::WINDOW_ACTION_MOVE, true, 10, 10).error().code(),
              v1::ERROR_CODE_PERMISSION_DENIED);
    EXPECT_EQ(windowCommand(sid, id, v1::WINDOW_ACTION_MOVE_RESIZE, true, 500, 500, 640, 480).error().code(),
              v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] {
        return recordedLine(rec, "window_command action=4 id=" + std::to_string(id) + " rect=500,500 640x480");
    }));
    EXPECT_EQ(windowCommand(sid, id, v1::WINDOW_ACTION_MINIMIZE, true).error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(windowCommand(sid, id, v1::WINDOW_ACTION_FULLSCREEN, true).error().code(), v1::ERROR_CODE_UNSUPPORTED);
    EXPECT_EQ(windowCommand(sid, id, v1::WINDOW_ACTION_MAXIMIZE, true).error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(windowCommand(sid, id, v1::WINDOW_ACTION_CLOSE, false).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] {
        for (const auto& e : client_->events())
            if (e.has_window_removed() && e.window_removed().window_id() == id)
                return true;
        return false;
    }));
    EXPECT_FALSE(recordedLine(rec, "window_command action=6 "));  // minimise stayed local
    EXPECT_TRUE(recordedLine(rec, "window_command action=7 "));
    EXPECT_TRUE(recordedLine(rec, "window_command action=2 "));
}

TEST_F(AgentlessTest, AutoFallsBackToTheFullDesktopWhenRemoteAppIsRefused) {
    subscribe();
    const std::string rec = path("auto.rec");
    auto ep = addRemoteAppEndpoint("win-auto", "auto", rec, {{"mock.rail", "refuse"}});
    const std::string sid = connect(ep);
    // Refused -> core reconnects once without RemoteApp and remembers it for this endpoint.
    ASSERT_TRUE(waitFor(
        [&] {
            auto s = sessionOf(ep);
            return s && s->rail_state() == "fallback" && s->state() == v1::SESSION_STATE_CONNECTED_BACKGROUND;
        },
        15000));
    EXPECT_EQ(client_->counter("rail_status_refused"), 1);
    std::vector<std::string> connects;
    for (const auto& l : recorded(rec))
        if (l.rfind("connect ", 0) == 0)
            connects.push_back(l);
    EXPECT_GE(connects.size(), 2u);
    auto e = endpoint(ep.id());
    EXPECT_EQ(e.status().tier(), "agentless_rdp");
    EXPECT_TRUE(e.status().seamless_source().empty());
    // Launching now says why.
    v1::ClientToCore launch;
    launch.mutable_launch_app()->set_endpoint_id(ep.id());
    launch.mutable_launch_app()->set_app_id("notepad");
    EXPECT_EQ(client_->request(launch).error().code(), v1::ERROR_CODE_UNSUPPORTED);
    (void)sid;
}

TEST_F(AgentlessTest, AutoWithoutPinnedProgramsIsAFullDesktopAndBadEntriesAreRefused) {
    subscribe();
    auto ep = addEndpoint("plain", {{"seamless", "auto"}});
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_EQ(client_->session(sid)->rail_state(), "off");
    // Validation: a quoted program, an alias with shell characters, a bad mode.
    v1::ClientToCore req;
    *req.mutable_upsert_endpoint()->mutable_endpoint() = endpoint(ep.id());
    auto* p = req.mutable_upsert_endpoint()->mutable_endpoint()->mutable_profiles(0);
    p->add_remote_apps()->set_program("notepad.exe\" & calc");
    EXPECT_EQ(client_->request(req).error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);
    p->mutable_remote_apps(0)->set_program("||calc;rm");
    EXPECT_EQ(client_->request(req).error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);
    p->clear_remote_apps();
    (*p->mutable_protocol_options())["seamless"] = "sometimes";
    EXPECT_EQ(client_->request(req).error().code(), v1::ERROR_CODE_INVALID_ARGUMENT);
}

}  // namespace
