// Follow-ups on the fd transport and seamless work, all at mock level:
//  - a shell that subscribes after seamless windows exist learns their surfaces (snapshot
//    RemoteWindow.surface_id + one surface_changed with descriptor per window),
//  - raising a window's visibility tier asks the agent for a keyframe,
//  - workspace variants per topology profile (Workspace.variant_of).
#include "core_fixture.h"
#include "fake_seamless_agent.h"

using namespace remotewm_core_test;

namespace {

class FollowupTest : public CoreTest {
protected:
    static bool session_connected(const v1::Session& s) {
        return s.state() == v1::SESSION_STATE_CONNECTED_BACKGROUND ||
               s.state() == v1::SESSION_STATE_OUTPUT_SUPPRESSED || s.state() == v1::SESSION_STATE_CONNECTED_FOCUSED;
    }
    std::unique_ptr<ApiClient> subscriber(bool fdRings, bool windows, v1::ClientKind kind = v1::CLIENT_KIND_SHELL) {
        auto c = std::make_unique<ApiClient>(core_->socketPath());
        EXPECT_TRUE(c->connectAndHello(kind));
        EXPECT_EQ(c->request(subscribeRequest(true, fdRings, windows)).error().code(), v1::ERROR_CODE_OK);
        return c;
    }
    // Latest live window surface per window id, from the events `c` received.
    static std::map<std::uint64_t, v1::SurfaceInfo> windowSurfaces(ApiClient& c, const std::string& sid) {
        std::map<std::uint64_t, v1::SurfaceInfo> out;
        for (const auto& e : c.events()) {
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
    static std::optional<v1::Session> snapshotSession(ApiClient& c, const std::string& sid) {
        for (const auto& e : c.events()) {
            if (!e.has_snapshot())
                continue;
            for (const auto& s : e.snapshot().sessions())
                if (s.id() == sid)
                    return s;
        }
        return std::nullopt;
    }
    static std::string dump(const FakeSeamlessAgent& agent) {
        std::string out;
        for (const auto& r : agent.requests())
            out += std::string(seamless::toString(r.kind)) + "(" + std::to_string(r.window) +
                   (r.kind == seamless::Request::Kind::SetTier ? std::string(",") + seamless::toString(r.tier)
                                                               : std::string()) +
                   ") ";
        return out;
    }
    static int firstPixel(ApiClient& c, const v1::SurfaceInfo& su) {
        auto reader = c.openRing(su);
        if (!reader)
            return -1;
        int value = -1;
        waitFor(
            [&] {
                auto v = reader->acquireLatest(frame::AcquireMode::AllowRepeat);
                if (!v)
                    return false;
                value = static_cast<int>(static_cast<std::uint8_t>(v->pixels[0]));
                reader->release();
                return true;
            },
            3000);
        return value;
    }
    std::vector<v1::Workspace> workspaces() {
        v1::ClientToCore l;
        l.mutable_list_workspaces();
        const auto r = client_->request(l).list_workspaces();
        return {r.workspaces().begin(), r.workspaces().end()};
    }
    std::optional<v1::Workspace> workspace(const std::string& id) {
        for (const auto& w : workspaces())
            if (w.id() == id)
                return w;
        return std::nullopt;
    }
};

// ---------------------------------------------------------------- late subscribers and window surfaces

TEST_F(FollowupTest, SequentialSubscribersGetWindowSurfacesAndTierRaisesRequestKeyframes) {
    using seamless::Request;
    FakeSeamlessAgent agent(path("agent.sock"));
    ASSERT_TRUE(agent.ok());
    auto ep = addEndpoint("seamless-mock", {{"seamless_agent", "unix:" + agent.path()}});

    // First shell: there before the session, sees the windows and their surfaces appear.
    auto first = subscriber(true, true);
    const std::string sid = connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitFor([&] { return windowSurfaces(*first, sid).size() == 2; }, 15000))
        << "both windows must get a surface";
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->seamless_mode() == "per_window_capture"; }));
    const auto firstSurfaces = windowSurfaces(*first, sid);
    for (const auto& [wid, su] : firstSurfaces) {
        SCOPED_TRACE(wid);
        EXPECT_TRUE(su.shm().ring_fd_attached());
        EXPECT_TRUE(first->waitEvent(
            [&, wid = wid, id = su.surface_id()](const v1::StateEvent& e) {
                return e.has_window_changed() && e.window_changed().window().window_id() == wid &&
                       e.window_changed().window().surface_id() == id;
            },
            0, 5000))
            << "the live subscriber is told through window_changed";
        EXPECT_TRUE(waitFor(
            [&] { return firstPixel(*first, su) == FakeSeamlessAgent::fill(wid, agent.keyframesSent(wid)); }, 5000))
            << dump(agent);
    }
    // ListSessions follows the caller: a window_surfaces client gets the ids, anyone else does not.
    for (const auto& w : first->session(sid)->windows())
        EXPECT_EQ(w.surface_id(), firstSurfaces.at(w.window_id()).surface_id());
    for (const auto& w : client_->session(sid)->windows())
        EXPECT_TRUE(w.surface_id().empty());

    // The shell goes away: nobody presents the streams, they are paused.
    first.reset();
    ASSERT_TRUE(waitFor([&] {
        return agent.lastTier(5) == seamless::StreamTier::Paused && agent.lastTier(6) == seamless::StreamTier::Paused;
    })) << "streams nobody presents are paused";
    const int refresh5 = agent.count(Request::Kind::Refresh, 5), refresh6 = agent.count(Request::Kind::Refresh, 6);
    const auto keyframesRequested = client_->counter("seamless_keyframes_requested");

    // Second shell, after the windows exist: the snapshot names each window's surface, then one
    // surface_changed per window carries its descriptor (exactly like the desktop surfaces).
    auto second = subscriber(true, true);
    ASSERT_FALSE(second->events().empty());
    ASSERT_TRUE(second->events().front().has_snapshot());
    const auto snap = snapshotSession(*second, sid);
    ASSERT_TRUE(snap.has_value());
    ASSERT_EQ(snap->windows_size(), 2);
    for (const auto& w : snap->windows()) {
        SCOPED_TRACE(w.window_id());
        EXPECT_EQ(w.surface_id(), firstSurfaces.at(w.window_id()).surface_id()) << "snapshot RemoteWindow.surface_id";
    }
    ASSERT_TRUE(waitFor([&] { return windowSurfaces(*second, sid).size() == 2; }, 5000))
        << "per-window surface_changed burst after the snapshot";
    std::size_t snapshotIndex = 0, firstSurfaceIndex = 0;
    for (std::size_t i = 0; i < second->events().size(); ++i) {
        if (second->events()[i].has_snapshot())
            snapshotIndex = i;
        if (firstSurfaceIndex == 0 && second->events()[i].has_surface_changed() &&
            second->events()[i].surface_changed().surface().shm().window_id() != 0)
            firstSurfaceIndex = i;
    }
    EXPECT_GT(firstSurfaceIndex, snapshotIndex);
    // The newcomer made the paused streams visible again: core asks for keyframes, so it does not
    // sit on whatever the ring held when the previous shell left.
    ASSERT_TRUE(waitFor([&] {
        return agent.count(Request::Kind::Refresh, 5) > refresh5 && agent.count(Request::Kind::Refresh, 6) > refresh6;
    })) << "raising paused streams must request a keyframe per window";
    EXPECT_GE(client_->counter("seamless_keyframes_requested"), keyframesRequested + 2);
    for (const auto& [wid, su] : windowSurfaces(*second, sid)) {
        SCOPED_TRACE(wid);
        EXPECT_TRUE(su.shm().ring_fd_attached());
        EXPECT_TRUE(su.shm().shm_name().empty());
        EXPECT_EQ(su.surface_id(), firstSurfaces.at(wid).surface_id());
        ASSERT_TRUE(second->hasRingFd(su.surface_id()));
        // The descriptor is the live ring: the keyframe requested for the newcomer arrives in it.
        EXPECT_TRUE(waitFor(
            [&] {
                return firstPixel(*second, su) == FakeSeamlessAgent::fill(wid, agent.keyframesSent(wid)) &&
                       agent.keyframesSent(wid) >= 2;
            },
            5000))
            << "pixel " << firstPixel(*second, su) << " keyframes " << agent.keyframesSent(wid);
    }
    // The session's desktop surface list stays free of window surfaces.
    for (const auto& su : second->session(sid)->surfaces())
        EXPECT_EQ(su.shm().window_id(), 0u);

    // A third client that did not ask for window surfaces: plain windows, no window surfaces.
    auto plain = subscriber(false, false, v1::CLIENT_KIND_CLI);
    const auto plainSnap = snapshotSession(*plain, sid);
    ASSERT_TRUE(plainSnap.has_value());
    ASSERT_EQ(plainSnap->windows_size(), 2);
    for (const auto& w : plainSnap->windows())
        EXPECT_TRUE(w.surface_id().empty());
    pump(200);
    EXPECT_TRUE(windowSurfaces(*plain, sid).empty());
    EXPECT_EQ(plain->fdsSeen(), 0u);

    // Visibility tiers from the shell: every raise is followed by a keyframe request, a lowering is not.
    auto report = [&](std::uint64_t window, v1::VisibilityTier tier) {
        v1::ClientToCore vis;
        vis.mutable_report_window_visibility()->set_session_id(sid);
        vis.mutable_report_window_visibility()->set_window_id(window);
        vis.mutable_report_window_visibility()->set_visibility(tier);
        return second->request(vis).error().code();
    };
    ASSERT_EQ(report(5, v1::VISIBILITY_TIER_HIDDEN_PERSISTENT), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] { return agent.lastTier(5) == seamless::StreamTier::Paused; }));
    // (The agent client may add a keyframe request of its own on a raise; core's are counted by core.)
    int before = agent.count(Request::Kind::Refresh, 5);
    auto coreRequests = client_->counter("seamless_keyframes_requested");
    ASSERT_EQ(report(5, v1::VISIBILITY_TIER_THUMBNAIL), v1::ERROR_CODE_OK);  // hidden -> background: raise
    ASSERT_TRUE(waitFor([&] {
        return agent.lastTier(5) == seamless::StreamTier::Background && agent.count(Request::Kind::Refresh, 5) > before;
    })) << dump(agent);
    EXPECT_EQ(client_->counter("seamless_keyframes_requested"), coreRequests + 1);
    pump(200);
    before = agent.count(Request::Kind::Refresh, 5);
    ASSERT_EQ(report(5, v1::VISIBILITY_TIER_FOCUSED), v1::ERROR_CODE_OK);  // background -> interactive: raise
    ASSERT_TRUE(waitFor([&] {
        return agent.lastTier(5) == seamless::StreamTier::Interactive &&
               agent.count(Request::Kind::Refresh, 5) > before;
    })) << dump(agent);
    EXPECT_EQ(client_->counter("seamless_keyframes_requested"), coreRequests + 2);
    pump(200);
    before = agent.count(Request::Kind::Refresh, 5);
    const int other = agent.count(Request::Kind::Refresh, 6);
    // The keyframe request follows the tier change on the wire.
    {
        const auto reqs = agent.requests();
        std::size_t tierAt = 0, refreshAt = 0;
        for (std::size_t i = 0; i < reqs.size(); ++i) {
            if (reqs[i].window != 5)
                continue;
            if (reqs[i].kind == Request::Kind::SetTier)
                tierAt = i;
            if (reqs[i].kind == Request::Kind::Refresh)
                refreshAt = i;
        }
        EXPECT_GT(refreshAt, tierAt);
    }
    ASSERT_EQ(report(5, v1::VISIBILITY_TIER_VISIBLE), v1::ERROR_CODE_OK);  // interactive -> visible: lowered
    ASSERT_TRUE(waitFor([&] { return agent.lastTier(5) == seamless::StreamTier::Visible; }));
    ASSERT_EQ(report(5, v1::VISIBILITY_TIER_VISIBLE), v1::ERROR_CODE_OK);  // unchanged
    pump(300);
    EXPECT_EQ(agent.count(Request::Kind::Refresh, 5), before)
        << "lowering or repeating a tier requests nothing: " << dump(agent);
    EXPECT_EQ(client_->counter("seamless_keyframes_requested"), coreRequests + 2);
    EXPECT_EQ(agent.count(Request::Kind::Refresh, 6), other) << "other windows are untouched";

    // The shield pauses every stream; lifting it raises them again, with keyframes.
    before = agent.count(Request::Kind::Refresh, 6);
    ASSERT_EQ(client_->invoke("security.shield").error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] { return agent.lastTier(6) == seamless::StreamTier::Paused; }));
    ASSERT_EQ(client_->invoke("security.unshield").error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] {
        return agent.lastTier(6) != seamless::StreamTier::Paused && agent.count(Request::Kind::Refresh, 6) > before;
    })) << dump(agent);

    // A further shell is handed the rings while the streams keep their tiers (the previous shell is
    // still subscribed, nothing is raised): core asks the agent for keyframes explicitly, so the
    // newcomer does not depend on what the rings still hold.
    pump(300);
    const int had5 = agent.count(Request::Kind::Refresh, 5), had6 = agent.count(Request::Kind::Refresh, 6);
    const auto tier5 = agent.lastTier(5), tier6 = agent.lastTier(6);
    const auto forPresenter = client_->counter("seamless_keyframes_for_new_presenter");
    const int sent5 = agent.keyframesSent(5), sent6 = agent.keyframesSent(6);
    auto third = subscriber(true, true);
    ASSERT_TRUE(waitFor([&] {
        return agent.count(Request::Kind::Refresh, 5) > had5 && agent.count(Request::Kind::Refresh, 6) > had6;
    })) << "a new presenter of unchanged streams must get keyframes: "
        << dump(agent);
    EXPECT_EQ(agent.lastTier(5), tier5);
    EXPECT_EQ(agent.lastTier(6), tier6);
    EXPECT_EQ(client_->counter("seamless_keyframes_for_new_presenter"), forPresenter + 2);
    ASSERT_TRUE(waitFor([&] { return windowSurfaces(*third, sid).size() == 2; }, 5000));
    for (const auto& [wid, su] : windowSurfaces(*third, sid)) {
        SCOPED_TRACE(wid);
        EXPECT_TRUE(waitFor(
            [&] {
                return agent.keyframesSent(wid) > (wid == 5 ? sent5 : sent6) &&
                       firstPixel(*third, su) == FakeSeamlessAgent::fill(wid, agent.keyframesSent(wid));
            },
            5000))
            << "pixel " << firstPixel(*third, su) << " keyframes " << agent.keyframesSent(wid);
    }
    // A client that does not present window surfaces changes nothing.
    auto bystander = subscriber(false, false, v1::CLIENT_KIND_CLI);
    pump(200);
    EXPECT_EQ(client_->counter("seamless_keyframes_for_new_presenter"), forPresenter + 2);
}

// ---------------------------------------------------------------- workspace variants per topology

TEST_F(FollowupTest, WorkspaceVariantsFollowTheActiveTopology) {
    subscribe(false);
    auto epDesk = addEndpoint("on-desk", {});
    auto epLaptop = addEndpoint("on-laptop", {});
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
    };
    v1::DisplayTopology desk, laptop, projector;
    display(&desk, "DP-1", 0, 3440, 1440, true);
    display(&desk, "DP-2", 3440, 1920, 1080, false);
    display(&laptop, "eDP-1", 0, 1920, 1200, true);
    display(&projector, "HDMI-1", 0, 1280, 720, true);
    auto topology = [&](const char* name, const v1::DisplayTopology& t) {
        v1::ClientToCore up;
        up.mutable_upsert_topology()->mutable_topology()->set_name(name);
        *up.mutable_upsert_topology()->mutable_topology()->mutable_topology() = t;
        auto r = client_->request(up);
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        return r.upsert_topology().topology();
    };
    const auto deskProfile = topology("desk", desk), laptopProfile = topology("laptop", laptop),
               projectorProfile = topology("projector", projector);
    auto report = [&](const v1::DisplayTopology& t) {
        v1::ClientToCore r;
        *r.mutable_report_display_topology()->mutable_topology() = t;
        EXPECT_EQ(client_->request(r).error().code(), v1::ERROR_CODE_OK);
    };
    auto upsert = [&](const std::function<void(v1::Workspace&)>& fill) {
        v1::ClientToCore req;
        fill(*req.mutable_upsert_workspace()->mutable_workspace());
        return client_->request(req);
    };
    auto tile = [](v1::Workspace& w, const std::string& endpoint) {
        auto* t = w.add_tiles();
        t->set_endpoint_id(endpoint);
        t->mutable_rect()->set_width(1);
        t->mutable_rect()->set_height(1);
    };

    // The base workspace (bound to the desk) and its variant for the laptop panel.
    const auto base = addWorkspace("coding", {epDesk.id()}, [&](v1::Workspace& w) {
        w.set_slot(4);
        w.set_topology_profile_id(deskProfile.id());
        w.set_activation_policy(v1::PERSISTENCE_POLICY_MANUAL);
    });
    EXPECT_TRUE(base.variant_of().empty());
    auto created = upsert([&](v1::Workspace& w) {
        w.set_variant_of(base.id());
        w.set_topology_profile_id(laptopProfile.id());
        w.set_slot(9);  // ignored: a variant is reached through its base
        w.set_activation_policy(v1::PERSISTENCE_POLICY_MANUAL);
        tile(w, epLaptop.id());
    });
    ASSERT_EQ(created.error().code(), v1::ERROR_CODE_OK) << created.error().message();
    const auto variant = created.upsert_workspace().workspace();
    EXPECT_EQ(variant.variant_of(), base.id());
    EXPECT_EQ(variant.topology_profile_id(), laptopProfile.id());
    EXPECT_EQ(variant.name(), "coding @ laptop") << "an unnamed variant is named after its base and topology";
    EXPECT_EQ(variant.slot(), 0u);

    // Relation rules.
    EXPECT_EQ(upsert([&](v1::Workspace& w) {
                  w.set_name("no topology");
                  w.set_variant_of(base.id());
              })
                  .error()
                  .code(),
              v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(upsert([&](v1::Workspace& w) {
                  w.set_name("unknown base");
                  w.set_variant_of(std::string(16, '\x7f'));
                  w.set_topology_profile_id(laptopProfile.id());
              })
                  .error()
                  .code(),
              v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(upsert([&](v1::Workspace& w) {
                  w.set_name("nested");
                  w.set_variant_of(variant.id());
                  w.set_topology_profile_id(projectorProfile.id());
              })
                  .error()
                  .code(),
              v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(upsert([&](v1::Workspace& w) {
                  w.set_name("second laptop");
                  w.set_variant_of(base.id());
                  w.set_topology_profile_id(laptopProfile.id());
              })
                  .error()
                  .code(),
              v1::ERROR_CODE_ALREADY_EXISTS);
    EXPECT_EQ(upsert([&](v1::Workspace& w) {
                  w.set_name("same as base");
                  w.set_variant_of(base.id());
                  w.set_topology_profile_id(deskProfile.id());
              })
                  .error()
                  .code(),
              v1::ERROR_CODE_ALREADY_EXISTS);
    EXPECT_EQ(upsert([&](v1::Workspace& w) {
                  w = base;
                  w.set_variant_of(variant.id());
                  w.set_topology_profile_id(projectorProfile.id());
              })
                  .error()
                  .code(),
              v1::ERROR_CODE_INVALID_ARGUMENT)
        << "a base with variants cannot become a variant";
    ASSERT_EQ(workspaces().size(), 2u);

    // Export / import (into an empty store) and a restart keep the relation.
    v1::ClientToCore ex;
    ex.mutable_export_data();
    const std::string json = client_->request(ex).export_data().json();
    auto check = [&](const char* when) {
        SCOPED_TRACE(when);
        const auto v = workspace(variant.id());
        ASSERT_TRUE(v.has_value());
        EXPECT_EQ(v->variant_of(), base.id());
        EXPECT_EQ(v->topology_profile_id(), laptopProfile.id());
        ASSERT_EQ(v->tiles_size(), 1);
        EXPECT_EQ(v->tiles(0).endpoint_id(), epLaptop.id());
        const auto b = workspace(base.id());
        ASSERT_TRUE(b.has_value());
        EXPECT_TRUE(b->variant_of().empty());
        EXPECT_EQ(b->slot(), 4u);
    };
    check("created");
    stopCore();
    startCore();
    check("after restart");
    const QString original = data_;
    stopCore();
    data_ = tmp_.path() + "/data-imported";
    startCore();
    v1::ClientToCore im;
    im.mutable_import_data()->set_json(json);
    im.mutable_import_data()->set_overwrite(true);
    auto imported = client_->request(im);
    ASSERT_EQ(imported.error().code(), v1::ERROR_CODE_OK) << imported.error().message();
    check("after import into an empty store");
    stopCore();
    data_ = original;
    startCore();
    subscribe(false);

    // No topology reported yet: activation is exactly what was asked for.
    auto activate = [&](const std::map<std::string, std::string>& args) {
        auto r = client_->invoke("workspace.activate", args);
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        return r.invoke_command().result();
    };
    const std::string baseUuid = Uuid::fromBytes(base.id())->toString(),
                      variantUuid = Uuid::fromBytes(variant.id())->toString();
    auto res = activate({{"slot", "4"}});
    EXPECT_EQ(res.at("workspace_id"), baseUuid);
    EXPECT_EQ(res.at("variant"), "false");
    EXPECT_EQ(status().active_workspace_id(), base.id());
    const std::string deskSid = connect(epDesk), laptopSid = connect(epLaptop);
    ASSERT_TRUE(client_->waitState(deskSid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(waitFor([&] {
        auto s = client_->session(laptopSid);
        return s && session_connected(*s);
    }));

    // The laptop panel is reported: the active family switches to its laptop variant by itself.
    std::size_t mark = client_->events().size();
    report(laptop);
    ASSERT_EQ(status().active_topology_profile_id(), laptopProfile.id());
    EXPECT_EQ(status().active_workspace_id(), variant.id());
    EXPECT_TRUE(client_->waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_workspace_changed() && e.workspace_changed().activated() &&
                   e.workspace_changed().workspace().id() == variant.id() && e.workspace_changed().workspace().active();
        },
        mark, 3000));
    EXPECT_EQ(client_->counter("workspace_variant_switches"), 1);
    // Activating the family by its slot or by the base's name picks the variant for this topology.
    for (const auto& args :
         {std::map<std::string, std::string>{{"slot", "4"}}, std::map<std::string, std::string>{{"name", "coding"}}}) {
        res = activate(args);
        EXPECT_EQ(res.at("workspace_id"), variantUuid);
        EXPECT_EQ(res.at("base_workspace_id"), baseUuid);
        EXPECT_EQ(res.at("variant"), "true");
        EXPECT_EQ(res.at("workspace"), "coding @ laptop");
        EXPECT_EQ(res.at("topology_profile_id"), Uuid::fromBytes(laptopProfile.id())->toString());
        EXPECT_EQ(status().active_workspace_id(), variant.id());
    }
    // What the variant shows decides which sessions are hidden.
    ASSERT_TRUE(waitFor([&] {
        auto s = client_->session(deskSid);
        return s && s->hidden_by_workspace();
    }));
    EXPECT_FALSE(client_->session(laptopSid)->hidden_by_workspace());

    // Back at the desk: the base workspace (it is the family member bound to that topology).
    report(desk);
    ASSERT_EQ(status().active_topology_profile_id(), deskProfile.id());
    EXPECT_EQ(status().active_workspace_id(), base.id());
    ASSERT_TRUE(waitFor([&] {
        auto s = client_->session(laptopSid);
        return s && s->hidden_by_workspace();
    }));
    EXPECT_FALSE(client_->session(deskSid)->hidden_by_workspace());
    // Naming the variant still resolves through the family...
    res = activate({{"name", "coding @ laptop"}});
    EXPECT_EQ(res.at("workspace_id"), baseUuid);
    EXPECT_EQ(res.at("variant"), "false");
    // ...unless exactly that workspace is demanded.
    res = activate({{"name", "coding @ laptop"}, {"exact", "true"}});
    EXPECT_EQ(res.at("workspace_id"), variantUuid);
    EXPECT_EQ(status().active_workspace_id(), variant.id());

    // A topology without a variant: fallback to the base workspace.
    report(projector);
    ASSERT_EQ(status().active_topology_profile_id(), projectorProfile.id());
    EXPECT_EQ(status().active_workspace_id(), base.id());
    res = activate({{"slot", "4"}});
    EXPECT_EQ(res.at("workspace_id"), baseUuid);
    // Saving a variant for the topology in use switches the active family member to it at once.
    created = upsert([&](v1::Workspace& w) {
        w.set_name("coding (projector)");
        w.set_variant_of(base.id());
        w.set_topology_profile_id(projectorProfile.id());
        w.set_activation_policy(v1::PERSISTENCE_POLICY_MANUAL);
    });
    ASSERT_EQ(created.error().code(), v1::ERROR_CODE_OK) << created.error().message();
    const auto projectorVariant = created.upsert_workspace().workspace();
    EXPECT_TRUE(projectorVariant.active());
    EXPECT_EQ(status().active_workspace_id(), projectorVariant.id());

    // Deleting the active variant hands over to the base; deleting the base removes its variants.
    v1::ClientToCore del;
    del.mutable_delete_workspace()->set_id(projectorVariant.id());
    ASSERT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(status().active_workspace_id(), base.id());
    mark = client_->events().size();
    del.mutable_delete_workspace()->set_id(base.id());
    ASSERT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_OK);
    EXPECT_TRUE(workspaces().empty());
    EXPECT_TRUE(status().active_workspace_id().empty());
    for (const auto& id : {base.id(), variant.id()})
        EXPECT_TRUE(client_->waitEvent(
            [&](const v1::StateEvent& e) {
                return e.has_workspace_changed() && e.workspace_changed().removed() &&
                       e.workspace_changed().workspace().id() == id;
            },
            mark, 3000));
    EXPECT_EQ(client_->request(del).error().code(), v1::ERROR_CODE_NOT_FOUND);
}

}  // namespace
