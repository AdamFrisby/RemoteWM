// CoreBackend against a scripted stand-in for rws-core (a real rws::ipc::Server on a private socket): ring
// descriptors, surface replacement and removal, projections as rows, per-window surfaces and window-targeted
// input, freshness / audio honesty, the clipboard confirmation and the local clipboard bridge.
#include <gtest/gtest.h>

#include <QClipboard>
#include <QDir>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <dirent.h>
#include <fstream>

#include "core_api.pb.h"
#include "core_backend.h"
#include "fake_backend.h"
#include "rws/base/ids.h"
#include "rws/frame/frame_ring.h"
#include "rws/ipc/framing.h"
#include "rws/ipc/server.h"
#include "rws/layout/json.h"
#include "rws/render/frame_source_registry.h"
#include "qt_input.h"
#include "shell_controller.h"
#include "shell_settings.h"
#include "window_manager.h"
#include "workspace_controller.h"

namespace v1 = rws::v1;

namespace {

int openFdCount() {
    int n = 0;
    if (DIR* d = ::opendir("/proc/self/fd")) {
        while (::readdir(d))
            ++n;
        ::closedir(d);
    }
    return n;
}
// Mappings of sealed ring memfds in this process (one ring = several lines; only growth matters).
int memfdMappings() {
    std::ifstream maps("/proc/self/maps");
    std::string line;
    int n = 0;
    while (std::getline(maps, line))
        n += line.find("/memfd:") != std::string::npos ? 1 : 0;
    return n;
}
template <typename F>
bool waitFor(F cond, int ms = 3000) {
    QElapsedTimer t;
    t.start();
    while (!cond() && t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    return cond();
}
std::string uuidBytes(const std::string& seed) {
    return rws::layout::deterministicUuid(seed).toBytes();
}
QString hex(const std::string& bytes) {
    return QString::fromStdString(rws::Uuid::fromBytes(bytes)->toString());
}

// Plays rws-core: answers Hello / Subscribe, sends whatever the test asks for, records what the shell sent.
class FakeCore : public QObject {
public:
    FakeCore() {
        path = dir.path() + "/core.sock";
        EXPECT_TRUE(server.listen(path));
        connect(&server, &rws::ipc::Server::newConnection, this, [this](rws::ipc::Connection* c) {
            conn = c;
            connect(c, &rws::ipc::Connection::messageReceived, this, [this](const QByteArray& payload) {
                auto msg = rws::ipc::parseMessage<v1::ClientToCore>(payload);
                if (!msg)
                    return;
                received.push_back(*msg);
                v1::CoreToClient out;
                auto* r = out.mutable_response();
                r->set_request_id(msg->request_id());
                std::vector<v1::StateEvent> after;
                if (script)
                    script(*msg, &after);
                struct SendAfter {
                    FakeCore* core;
                    std::vector<v1::StateEvent>* events;
                    ~SendAfter() {
                        for (const auto& ev : *events)
                            core->event(ev);
                    }
                } sendAfter{this, &after};
                if (msg->has_hello()) {
                    r->mutable_hello()->set_schema_version(1);
                } else if (msg->has_subscribe()) {
                    subscribe = msg->subscribe();
                    r->mutable_ok();
                    (void)conn->send(out);
                    v1::CoreToClient snap;
                    *snap.mutable_event()->mutable_snapshot() = snapshot;
                    (void)conn->send(snap);
                    subscribed = true;
                    return;
                } else if (msg->has_invoke_command()) {
                    r->mutable_invoke_command()->set_accepted(true);
                    for (const auto& [k, v] : commandResult[msg->invoke_command().command_id()])
                        (*r->mutable_invoke_command()->mutable_result())[k] = v;
                } else if (msg->has_list_relays()) {
                    r->mutable_list_relays();
                } else if (msg->has_clipboard_request()) {
                    r->mutable_clipboard_data()->set_data(clipboardForController);
                } else {
                    r->mutable_ok();
                }
                if (msg->request_id() != 0)
                    (void)conn->send(out);
            });
        });
    }
    void event(const v1::StateEvent& ev, int fd = -1) {
        v1::CoreToClient out;
        *out.mutable_event() = ev;
        if (fd >= 0) {
            const int fds[1] = {fd};
            ASSERT_TRUE(conn->sendWithFds(out, fds));
        } else
            ASSERT_TRUE(conn->send(out));
    }
    void surface(const std::string& surfaceId, const std::string& session, const rws::frame::FrameRingWriter& ring,
                 quint64 generation, bool attach = true, quint64 window = 0, const std::string& projection = {}) {
        v1::StateEvent ev;
        auto* s = ev.mutable_surface_changed()->mutable_surface();
        s->set_surface_id(surfaceId);
        s->set_session_id(session);
        s->set_projection_id(projection);
        s->mutable_shm()->set_surface_id(surfaceId);
        s->mutable_shm()->set_width(ring.width());
        s->mutable_shm()->set_height(ring.height());
        s->mutable_shm()->set_generation(generation);
        s->mutable_shm()->set_window_id(window);
        s->mutable_shm()->set_ring_fd_attached(true);
        event(ev, attach ? ring.fd() : -1);
    }
    template <typename Pred>
    int count(Pred p) const {
        return static_cast<int>(std::count_if(received.begin(), received.end(), p));
    }
    const v1::ClientToCore* last(v1::ClientToCore::RequestCase which) const {
        for (auto it = received.rbegin(); it != received.rend(); ++it)
            if (it->request_case() == which)
                return &*it;
        return nullptr;
    }
    int commands(const std::string& id) const {
        return count([&](const v1::ClientToCore& m) { return m.has_invoke_command() && m.invoke_command().command_id() == id; });
    }
    const v1::InvokeCommandRequest* command(const std::string& id) const {
        for (auto it = received.rbegin(); it != received.rend(); ++it)
            if (it->has_invoke_command() && it->invoke_command().command_id() == id)
                return &it->invoke_command();
        return nullptr;
    }

    QTemporaryDir dir;
    QString path;
    rws::ipc::Server server;
    rws::ipc::Connection* conn = nullptr;
    v1::Snapshot snapshot;
    v1::SubscribeRequest subscribe;
    bool subscribed = false;
    std::vector<v1::ClientToCore> received;
    std::map<std::string, std::map<std::string, std::string>> commandResult;
    std::string clipboardForController;
    // Optional behaviour on top of the canned answers: sees every request, may queue events sent after the reply.
    std::function<void(const v1::ClientToCore&, std::vector<v1::StateEvent>*)> script;
};

// rws-core's workspace families, as its README states them: upserts are stored and echoed, a variant has slot 0,
// `workspace.activate` picks the family member for the active topology (unless exact=true) and reports it, and
// the active family switches by itself when the active topology changes or a variant for it is saved.
struct WorkspaceScript {
    FakeCore& core;
    std::map<std::string, v1::Workspace> workspaces;
    std::map<std::string, v1::TopologyProfile> topologies;
    std::string active, activeTopology;

    explicit WorkspaceScript(FakeCore& c) : core(c) {
        core.script = [this](const v1::ClientToCore& m, std::vector<v1::StateEvent>* out) { handle(m, out); };
    }
    static std::string uuidText(const std::string& bytes) { return rws::Uuid::fromBytes(bytes)->toString(); }
    std::string baseOf(const std::string& id) const {
        const auto it = workspaces.find(id);
        return it == workspaces.end() || it->second.variant_of().empty() ? id : it->second.variant_of();
    }
    std::string memberFor(const std::string& base) const {
        for (const auto& [id, w] : workspaces)
            if (w.variant_of() == base && !activeTopology.empty() && w.topology_profile_id() == activeTopology)
                return id;
        return base;
    }
    int variants() const {
        return static_cast<int>(std::count_if(workspaces.begin(), workspaces.end(),
                                              [](const auto& kv) { return !kv.second.variant_of().empty(); }));
    }
    void activate(const std::string& id, std::vector<v1::StateEvent>* out) {
        if (!workspaces.count(id) || id == active)
            return;
        active = id;
        v1::StateEvent ev;
        *ev.mutable_workspace_changed()->mutable_workspace() = workspaces[id];
        ev.mutable_workspace_changed()->mutable_workspace()->set_active(true);
        ev.mutable_workspace_changed()->set_activated(true);
        out->push_back(ev);
    }
    // The shell reported a display arrangement core matched to `profile`: the unsolicited switch.
    void topologyBecame(const std::string& profile) {
        activeTopology = profile;
        std::vector<v1::StateEvent> out;
        if (!active.empty())
            activate(memberFor(baseOf(active)), &out);
        for (const auto& ev : out)
            core.event(ev);
    }
    void handle(const v1::ClientToCore& m, std::vector<v1::StateEvent>* out) {
        if (m.has_upsert_topology()) {
            topologies[m.upsert_topology().topology().id()] = m.upsert_topology().topology();
            v1::StateEvent ev;
            *ev.mutable_topology_changed()->mutable_topology() = m.upsert_topology().topology();
            out->push_back(ev);
        } else if (m.has_upsert_workspace()) {
            v1::Workspace w = m.upsert_workspace().workspace();
            if (!w.variant_of().empty()) {
                w.set_slot(0);
                if (w.name().empty())
                    w.set_name(workspaces[w.variant_of()].name() + " @ " + topologies[w.topology_profile_id()].name());
            }
            workspaces[w.id()] = w;
            v1::StateEvent ev;
            *ev.mutable_workspace_changed()->mutable_workspace() = w;
            out->push_back(ev);
            if (!active.empty() && baseOf(active) == baseOf(w.id()))
                activate(memberFor(baseOf(active)), out);
        } else if (m.has_delete_workspace()) {
            const std::string id = m.delete_workspace().id(), base = baseOf(id);
            v1::StateEvent ev;
            *ev.mutable_workspace_changed()->mutable_workspace() = workspaces[id];
            ev.mutable_workspace_changed()->set_removed(true);
            workspaces.erase(id);
            out->push_back(ev);
            if (active == id) {
                active.clear();
                activate(base, out);
            }
        } else if (m.has_invoke_command() && m.invoke_command().command_id() == "workspace.activate") {
            const auto& a = m.invoke_command().args();
            std::string named;
            for (const auto& [id, w] : workspaces)
                if ((a.count("slot") && w.slot() > 0 && std::to_string(w.slot()) == a.at("slot")) ||
                    (a.count("name") && w.name() == a.at("name")))
                    named = id;
            if (named.empty())
                return;
            const bool exact = a.count("exact") && a.at("exact") == "true";
            const std::string chosen = exact ? named : memberFor(baseOf(named));
            core.commandResult["workspace.activate"] = {
                {"workspace", workspaces[chosen].name()},
                {"workspace_id", uuidText(chosen)},
                {"base_workspace_id", uuidText(baseOf(chosen))},
                {"variant", chosen != baseOf(chosen) ? "true" : "false"},
                {"topology_profile_id",
                 workspaces[chosen].topology_profile_id().empty() ? "" : uuidText(workspaces[chosen].topology_profile_id())}};
            activate(chosen, out);
        }
    }
};

struct Fixture {
    std::string ep = uuidBytes("ep"), sess = uuidBytes("sess"), surf = uuidBytes("surf");
    FakeCore core;
    std::unique_ptr<CoreBackend> backend;

    Fixture() {
        auto* e = core.snapshot.add_endpoints();
        e->set_id(ep);
        e->set_display_name("linux-a");
        e->set_alias("linux-a");
        e->set_slot(1);
        e->set_colour("#4FC3F7");
        auto* p = e->add_profiles();
        p->set_protocol(v1::PROTOCOL_VNC);
        p->set_is_default(true);
        auto* s = core.snapshot.add_sessions();
        s->set_id(sess);
        s->set_endpoint_id(ep);
        s->set_state(v1::SESSION_STATE_CONNECTED_BACKGROUND);
        s->set_freshness("live");
        // The snapshot's copy of an fd surface: metadata only.
        auto* su = s->add_surfaces();
        su->set_surface_id(surf);
        su->set_session_id(sess);
        su->mutable_shm()->set_generation(1);
    }
    void start() {
        backend = std::make_unique<CoreBackend>(core.path);
        ASSERT_TRUE(waitFor([&] { return core.subscribed && backend->endpoints()->count() >= 1; }));
        spin(30);
    }
    QVariantMap row(const std::string& id) { return backend->endpoint(hex(id)); }
    std::shared_ptr<rws::render::IFrameSource> source(const std::string& surfaceId) {
        return rws::render::FrameSourceRegistry::instance()->find("surface:" + hex(surfaceId));
    }
    v1::StateEvent sessionEvent(const std::function<void(v1::Session&)>& edit) {
        v1::StateEvent ev;
        auto* s = ev.mutable_session_changed()->mutable_session();
        *s = core.snapshot.sessions(0);
        edit(*s);
        return ev;
    }
};

rws::frame::FrameRingWriter ring(std::uint32_t w, std::uint32_t h) {
    auto r = rws::frame::FrameRingWriter::createMemfd(w, h);
    EXPECT_TRUE(r.has_value());
    auto px = r->beginFrame(rws::frame::BeginMode::Discard);
    std::fill(px.begin(), px.end(), std::byte{0x40});
    EXPECT_TRUE(r->publish({}, true));
    return std::move(*r);
}

}  // namespace

TEST(CoreBackendRings, SubscribesAsRingReaderAndOpensTheDescriptorThatFollowsTheSnapshot) {
    Fixture f;
    f.start();
    EXPECT_TRUE(f.core.subscribe.accepts_fd_rings());
    EXPECT_TRUE(f.core.subscribe.window_surfaces());
    EXPECT_TRUE(f.core.subscribe.frame_notifications());
    // Metadata only so far: nothing is mapped and the tile shows no pixels.
    EXPECT_EQ(f.backend->openSurfaceCount(), 0);
    EXPECT_EQ(f.row(f.ep).value("surfaceId").toString(), QString());
    EXPECT_EQ(f.row(f.ep).value("freshness").toString(), QString("none"));

    auto r1 = ring(320, 200);
    f.core.surface(f.surf, f.sess, r1, 1);  // the post-snapshot burst
    ASSERT_TRUE(waitFor([&] { return f.backend->openSurfaceCount() == 1; }));
    spin(20);
    EXPECT_EQ(f.backend->ringsOpenedFromFd(), 1u);
    ASSERT_TRUE(f.source(f.surf));
    auto view = f.source(f.surf)->acquireLatest();
    ASSERT_TRUE(view);
    EXPECT_EQ(view->width, 320u);
    EXPECT_EQ(f.row(f.ep).value("freshness").toString(), QString("live"));
    EXPECT_EQ(f.row(f.ep).value("remoteWidth").toInt(), 320);

    // A session_changed copy of the same generation (no descriptor) keeps the ring.
    f.core.event(f.sessionEvent([](v1::Session&) {}));
    spin(50);
    EXPECT_EQ(f.backend->openSurfaceCount(), 1);
    EXPECT_EQ(f.backend->ringsOpenedFromFd(), 1u);
    // A duplicate announcement of the same generation is ignored and its descriptor closed.
    const int before = openFdCount();
    f.core.surface(f.surf, f.sess, r1, 1);
    spin(50);
    EXPECT_EQ(f.backend->ringsOpenedFromFd(), 1u);
    EXPECT_EQ(openFdCount(), before);

    // removed: the ring goes, the tile has no pixels.
    v1::StateEvent gone;
    gone.mutable_surface_changed()->mutable_surface()->set_surface_id(f.surf);
    gone.mutable_surface_changed()->mutable_surface()->set_session_id(f.sess);
    gone.mutable_surface_changed()->set_removed(true);
    f.core.event(gone);
    ASSERT_TRUE(waitFor([&] { return f.backend->openSurfaceCount() == 0; }));
    spin(20);
    EXPECT_FALSE(f.source(f.surf));
    EXPECT_EQ(f.row(f.ep).value("surfaceId").toString(), QString());
}

TEST(CoreBackendRings, FiftySurfaceReplacementsLeakNoDescriptorsOrMappings) {
    Fixture f;
    f.start();
    {
        auto warm = ring(64, 64);
        f.core.surface(f.surf, f.sess, warm, 1);
        ASSERT_TRUE(waitFor([&] { return f.backend->openSurfaceCount() == 1; }));
        spin(30);
    }
    const int fdsBefore = openFdCount(), mapsBefore = memfdMappings();
    for (quint64 gen = 2; gen < 52; ++gen) {
        // Resize: a new ring under the same surface id with a higher generation. Every third time the worker
        // "restarts" instead: removed, then a new surface.
        auto next = ring(64 + static_cast<std::uint32_t>(gen) * 4, 48 + static_cast<std::uint32_t>(gen) * 2);
        if (gen % 3 == 0) {
            v1::StateEvent gone;
            gone.mutable_surface_changed()->mutable_surface()->set_surface_id(f.surf);
            gone.mutable_surface_changed()->mutable_surface()->set_session_id(f.sess);
            gone.mutable_surface_changed()->set_removed(true);
            f.core.event(gone);
        }
        f.core.surface(f.surf, f.sess, next, gen);
        ASSERT_TRUE(waitFor([&] { return f.backend->ringsOpenedFromFd() == gen; })) << gen;
        auto src = f.source(f.surf);
        ASSERT_TRUE(src);
        auto view = src->acquireLatest();
        ASSERT_TRUE(view) << gen;
        EXPECT_EQ(view->width, 64 + gen * 4);
        EXPECT_EQ(f.backend->openSurfaceCount(), 1);
    }  // each writer (and its own fd) dies here; only the shell's mapping of the last ring remains
    spin(50);
    EXPECT_EQ(f.backend->ringsOpenedFromFd(), 51u);
    EXPECT_EQ(openFdCount(), fdsBefore) << "descriptors leaked across 50 surface replacements";
    EXPECT_LE(memfdMappings(), mapsBefore) << "ring mappings leaked across 50 surface replacements";
}

TEST(CoreBackendRings, RejectsAnAnnouncementWithoutItsDescriptorAndFallsBackToANamedRing) {
    Fixture f;
    f.start();
    auto r1 = ring(160, 100);
    const int before = openFdCount();
    f.core.surface(f.surf, f.sess, r1, 1, /*attach=*/false);  // claims a descriptor, carries none
    spin(80);
    EXPECT_EQ(f.backend->openSurfaceCount(), 0);
    EXPECT_EQ(openFdCount(), before);
    // The same generation, announced properly afterwards, is still accepted.
    f.core.surface(f.surf, f.sess, r1, 1);
    ASSERT_TRUE(waitFor([&] { return f.backend->openSurfaceCount() == 1; }));

    // Legacy peer: shm_name instead of a descriptor.
    const std::string name = rws::frame::makeRingName(rws::SessionId::generate(), 7);
    auto named = rws::frame::FrameRingWriter::create(name, 200, 120);
    ASSERT_TRUE(named.has_value());
    (void)named->beginFrame(rws::frame::BeginMode::Discard);
    ASSERT_TRUE(named->publish({}, true));
    v1::StateEvent ev;
    auto* s = ev.mutable_surface_changed()->mutable_surface();
    s->set_surface_id(f.surf);
    s->set_session_id(f.sess);
    s->mutable_shm()->set_shm_name(name);
    s->mutable_shm()->set_generation(2);
    f.core.event(ev);
    ASSERT_TRUE(waitFor([&] { return f.row(f.ep).value("remoteWidth").toInt() == 200; }));
    EXPECT_EQ(f.backend->ringsOpenedFromFd(), 1u);

    // Losing core drops every ring; nothing may look live.
    f.core.conn->abort();
    ASSERT_TRUE(waitFor([&] { return f.backend->coreState() == "lost"; }));
    spin(30);
    EXPECT_EQ(f.backend->openSurfaceCount(), 0);
    EXPECT_NE(f.row(f.ep).value("freshness").toString(), QString("live"));
}

TEST(CoreBackendState, StaleFreshnessAudioAndResizeFollowCore) {
    Fixture f;
    f.start();
    auto r1 = ring(320, 200);
    f.core.surface(f.surf, f.sess, r1, 1);
    ASSERT_TRUE(waitFor([&] { return f.row(f.ep).value("freshness").toString() == "live"; }));

    // Connected but core says the pixels are stale: never presented as live.
    f.core.event(f.sessionEvent([&](v1::Session& s) {
        s.set_stale(true);
        s.set_last_frame_age_ms(42000);
        s.mutable_audio()->set_action("unavailable");
        s.mutable_audio()->set_support("unsupported");
        s.mutable_audio()->set_reason("unsupported");
        s.mutable_audio()->set_detail("Audio unavailable in this connection mode.");
    }));
    ASSERT_TRUE(waitFor([&] { return f.row(f.ep).value("freshness").toString() == "stale"; }));
    EXPECT_TRUE(f.row(f.ep).value("stale").toBool());
    EXPECT_EQ(f.row(f.ep).value("frameAgeSec").toInt(), 42);
    EXPECT_GT(f.row(f.ep).value("lastFrameAt").toLongLong(), 0);
    EXPECT_EQ(f.row(f.ep).value("state").toString(), QString("Live"));  // the transport is up; the image is not fresh
    EXPECT_EQ(f.row(f.ep).value("audioSupport").toString(), QString("unsupported"));

    // Pinning audio on it is refused locally with the reason; core is not asked to pretend.
    Spy notes(static_cast<ShellBackend*>(f.backend.get()), &ShellBackend::notification);
    EXPECT_FALSE(f.backend->invokeCommand("audio.pin.toggle", {{"endpointId", hex(f.ep)}}));
    EXPECT_EQ(f.core.commands("audio.pin.toggle"), 0);
    ASSERT_FALSE(notes.isEmpty());
    EXPECT_TRUE(notes.last().at(2).toString().contains("Audio unavailable"));

    // quiet_live stays live; mute all is core's mode.
    f.core.event(f.sessionEvent([](v1::Session& s) { s.set_freshness("quiet_live"); }));
    ASSERT_TRUE(waitFor([&] { return f.row(f.ep).value("freshness").toString() == "quiet"; }));
    f.core.commandResult["audio.mute_all"] = {{"mode", "mute_all"}, {"muted", "true"}};
    EXPECT_TRUE(f.backend->invokeCommand("audio.mute_all"));
    ASSERT_TRUE(waitFor([&] { return f.backend->audio().value("mutedAll").toBool(); }));

    // The one-off resize uses the command core implements, and its outcome is the display_request_result.
    EXPECT_TRUE(f.backend->requestRemoteResize(rws::SessionId{*rws::Uuid::fromBytes(f.sess)}, QSize(1600, 900)));
    ASSERT_TRUE(waitFor([&] { return f.core.commands("session.resize") == 1; }));
    EXPECT_EQ(f.core.commands("session.display.resize"), 0);
    EXPECT_EQ(f.core.command("session.resize")->args().at("width"), "1600");
    v1::StateEvent dr;
    dr.mutable_display_request_result()->set_session_id(f.sess);
    dr.mutable_display_request_result()->mutable_result()->set_applied(false);
    dr.mutable_display_request_result()->mutable_result()->mutable_error()->set_code(v1::ERROR_CODE_UNSUPPORTED);
    dr.mutable_display_request_result()->mutable_result()->mutable_error()->set_message("server refused");
    f.core.event(dr);
    ASSERT_TRUE(waitFor([&] { return f.row(f.ep).value("displayResult").toString().startsWith("not applied"); }));
    v1::StateEvent ml;
    ml.mutable_monitor_layout_changed()->set_session_id(f.sess);
    auto* m = ml.mutable_monitor_layout_changed()->mutable_layout()->add_monitors();
    m->mutable_rect()->set_width(1920);
    m->mutable_rect()->set_height(1080);
    m->set_primary(true);
    f.core.event(ml);
    ASSERT_TRUE(waitFor([&] { return f.row(f.ep).value("monitors").toList().size() == 1; }));
}

TEST(CoreBackendProjection, AProjectionIsARowWithItsOwnSurfaceAndHonestStates) {
    Fixture f;
    const std::string proj = uuidBytes("proj"), psess = uuidBytes("psess"), psurf = uuidBytes("psurf");
    auto* p = f.core.snapshot.add_projections();
    p->set_id(proj);
    p->set_endpoint_id(f.ep);
    p->set_source_name("build");
    p->set_state(v1::PROJECTION_STATE_STARTING);
    f.start();
    QVariantMap row = f.row(proj);
    EXPECT_EQ(row.value("kind").toString(), QString("projection"));
    EXPECT_EQ(row.value("name").toString(), QString("linux-a / build"));  // endpoint and source (§11.10)
    EXPECT_EQ(row.value("sourceEndpointId").toString(), hex(f.ep));
    EXPECT_EQ(row.value("state").toString(), QString("Starting"));
    EXPECT_EQ(row.value("slot").toInt(), 2);  // first slot the endpoints left free
    EXPECT_TRUE(row.value("autoTile").toBool());
    EXPECT_FALSE(row.value("acceptsInput").toBool());

    // The endpoint's own desktop surface is live; the projection must not borrow it.
    auto own = ring(320, 200);
    f.core.surface(f.surf, f.sess, own, 1);
    ASSERT_TRUE(waitFor([&] { return !f.row(f.ep).value("surfaceId").toString().isEmpty(); }));
    EXPECT_EQ(f.row(proj).value("surfaceId").toString(), QString());

    // Live: its transport session + its own surface.
    v1::StateEvent se;
    auto* s = se.mutable_session_changed()->mutable_session();
    s->set_id(psess);
    s->set_endpoint_id(f.ep);
    s->set_projection_id(proj);
    s->set_state(v1::SESSION_STATE_CONNECTED_BACKGROUND);
    s->set_freshness("live");
    f.core.event(se);
    auto pring = ring(800, 600);
    f.core.surface(psurf, psess, pring, 1, true, 0, proj);
    v1::StateEvent pe;
    *pe.mutable_projection_changed()->mutable_projection() = *p;
    pe.mutable_projection_changed()->mutable_projection()->set_state(v1::PROJECTION_STATE_LIVE);
    pe.mutable_projection_changed()->mutable_projection()->set_session_id(psess);
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("freshness").toString() == "live"; }));
    row = f.row(proj);
    EXPECT_EQ(row.value("surfaceId").toString(), "surface:" + hex(psurf));
    EXPECT_NE(row.value("surfaceId"), f.row(f.ep).value("surfaceId"));
    EXPECT_EQ(row.value("remoteWidth").toInt(), 800);
    EXPECT_TRUE(row.value("acceptsInput").toBool());
    // The projection's session is not the endpoint's session.
    EXPECT_EQ(f.row(f.ep).value("sessionId").toString(), hex(f.sess));

    // A tile for it is reported to core by its transport session, never by the endpoint id.
    f.backend->reportTileGeometry(TileReport{"t", hex(proj), false, QSize(800, 600), rws::layout::VisibilityTier::Visible, 1.0});
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kReportTileGeometry) != nullptr; }));
    EXPECT_EQ(f.core.last(v1::ClientToCore::kReportTileGeometry)->report_tile_geometry().tile_id(), psess);

    // Unbound: pixels are withdrawn; the endpoint's console surface does not take their place.
    pe.mutable_projection_changed()->mutable_projection()->set_state(v1::PROJECTION_STATE_UNBOUND);
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("state").toString() == "Unbound"; }));
    EXPECT_EQ(f.row(proj).value("freshness").toString(), QString("blocked"));
    EXPECT_TRUE(f.row(proj).value("overlayText").toString().contains("not replaced"));
    EXPECT_FALSE(f.row(proj).value("acceptsInput").toBool());
    // Stale: last frame only. Stopped / permission required: labelled as such.
    pe.mutable_projection_changed()->mutable_projection()->set_state(v1::PROJECTION_STATE_STALE);
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("freshness").toString() == "stale"; }));
    pe.mutable_projection_changed()->mutable_projection()->set_state(v1::PROJECTION_STATE_PERMISSION_REQUIRED);
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("state").toString() == "Permission required"; }));
    pe.mutable_projection_changed()->mutable_projection()->set_state(v1::PROJECTION_STATE_STOPPED);
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("state").toString() == "Stopped"; }));
    EXPECT_FALSE(f.row(proj).value("autoTile").toBool());

    // Publish asks core with the explicit confirmation only when the caller confirmed; stop never destroys.
    f.backend->invokeCommand("projection.publish",
                             {{"endpointId", hex(f.ep)}, {"desktopId", "d1"}, {"name", "x"}, {"width", 1280}, {"height", 720}});
    ASSERT_TRUE(waitFor([&] { return f.core.commands("projection.publish") == 1; }));
    EXPECT_EQ(f.core.command("projection.publish")->args().count("confirm"), 0u);
    EXPECT_EQ(f.core.command("projection.publish")->args().at("width"), "1280");
    f.backend->invokeCommand("projection.stop", {{"endpointId", hex(proj)}});
    ASSERT_TRUE(waitFor([&] { return f.core.commands("projection.stop") == 1; }));
    EXPECT_EQ(f.core.command("projection.stop")->args().count("destroy"), 0u);

    // In the automatic layout the published projection is a tile of its own.
    pe.mutable_projection_changed()->mutable_projection()->set_state(v1::PROJECTION_STATE_LIVE);
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("state").toString() == "Live"; }));
    ShellSettings settings;
    WorkspaceController ws(f.backend.get(), &settings);
    ws.setInitialTopology(*rws::layout::standardTopology("ultrawide-only"));
    ws.setStageRect(0, 0, 0, 3440, 1400);
    spin(50);
    ASSERT_EQ(ws.tiles()->count(), 2);
    EXPECT_EQ(ws.tiles()->get(1).value("endpointId").toString(), hex(proj));
    EXPECT_EQ(ws.tiles()->get(1).value("surfaceId").toString(), "surface:" + hex(psurf));
    EXPECT_TRUE(ws.focusSlot(2));
    EXPECT_EQ(ws.focusedEndpoint().value("id").toString(), hex(proj));
    EXPECT_EQ(ws.sessionForTile(ws.focusedTileId()), hex(psess));
}

TEST(CoreBackendProjection, ReattachProgressIsShownAndReadyButInactiveNeedsAnExplicitConfirmation) {
    Fixture f;
    const std::string proj = uuidBytes("proj"), psess = uuidBytes("psess"), psurf = uuidBytes("psurf");
    auto* p = f.core.snapshot.add_projections();
    p->set_id(proj);
    p->set_endpoint_id(f.ep);
    p->set_source_name("build");
    p->set_changes_physical_console(true);
    p->set_state(v1::PROJECTION_STATE_LIVE);
    p->set_session_id(psess);
    auto* s = f.core.snapshot.add_sessions();
    s->set_id(psess);
    s->set_endpoint_id(f.ep);
    s->set_projection_id(proj);
    s->set_state(v1::SESSION_STATE_CONNECTED_BACKGROUND);
    s->set_freshness("live");
    f.start();
    auto pring = ring(800, 600);
    f.core.surface(psurf, psess, pring, 1, true, 0, proj);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("freshness").toString() == "live"; }));
    EXPECT_FALSE(f.row(proj).value("stale").toBool());
    EXPECT_EQ(f.row(proj).value("reattachAttempt").toInt(), 0);

    // Transport lost, core is re-attaching: the last frame stays mapped but is never presented as live.
    v1::StateEvent pe;
    auto* pp = pe.mutable_projection_changed()->mutable_projection();
    *pp = *p;
    pp->set_state(v1::PROJECTION_STATE_STALE);
    pp->set_reattach_attempt(2);
    pp->set_reattach_max_attempts(5);
    f.core.event(pe);  // the session still claims "live": the projection's state wins
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("state").toString() == "Stale"; }));
    QVariantMap row = f.row(proj);
    EXPECT_EQ(row.value("freshness").toString(), QString("stale"));
    EXPECT_TRUE(row.value("stale").toBool());
    EXPECT_FALSE(row.value("acceptsInput").toBool());
    EXPECT_EQ(row.value("reattachAttempt").toInt(), 2);
    EXPECT_EQ(row.value("reattachMax").toInt(), 5);
    EXPECT_TRUE(row.value("overlayText").toString().contains("attempt 2 of 5")) << row.value("overlayText").toString().toStdString();
    EXPECT_TRUE(row.value("overlayText").toString().contains("last frame only"));
    pp->set_reattach_attempt(0);  // the round is over without success
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("overlayText").toString().contains("gave up"); }));
    EXPECT_EQ(f.row(proj).value("freshness").toString(), QString("stale"));

    // A projection core calls LIVE whose transport session is not: still not live.
    pp->set_state(v1::PROJECTION_STATE_LIVE);
    f.core.event(pe);
    v1::StateEvent se;
    *se.mutable_session_changed()->mutable_session() = *s;
    se.mutable_session_changed()->mutable_session()->set_state(v1::SESSION_STATE_RECONNECTING);
    se.mutable_session_changed()->mutable_session()->set_freshness("live");
    f.core.event(se);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("freshness").toString() == "stale"; }));
    EXPECT_FALSE(f.row(proj).value("acceptsInput").toBool());

    // Source proven again, but attaching changes the endpoint's console: READY + ready_but_inactive.
    pp->set_state(v1::PROJECTION_STATE_READY);
    pp->set_ready_but_inactive(true);
    pp->set_state_detail("ready_but_inactive: awaiting explicit activation");
    pp->clear_session_id();
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("needsConfirmation").toBool(); }));
    row = f.row(proj);
    EXPECT_EQ(row.value("state").toString(), QString("Needs confirmation"));
    EXPECT_EQ(row.value("stateDetail").toString(), QString("awaiting explicit activation"));
    EXPECT_EQ(row.value("freshness").toString(), QString("blocked"));  // no pixels at all
    EXPECT_EQ(row.value("surfaceId").toString(), QString());
    EXPECT_FALSE(row.value("acceptsInput").toBool());
    EXPECT_TRUE(row.value("autoTile").toBool());  // the tile stays, so the question can be answered
    EXPECT_TRUE(row.value("overlayText").toString().contains("until you confirm"));
    // Reconnect / publish again without the confirmation: refused here, nothing reaches core.
    int warnings = 0;
    QObject::connect(f.backend.get(), &ShellBackend::notification, f.backend.get(),
                     [&](const QString& level, const QString& title, const QString&) {
                         warnings += level == "warn" && title == "Confirmation needed" ? 1 : 0;
                     });
    EXPECT_FALSE(f.backend->invokeCommand("session.reconnect", {{"endpointId", hex(proj)}}));
    EXPECT_FALSE(f.backend->invokeCommand("projection.publish", {{"projectionId", hex(proj)}}));
    spin(60);
    EXPECT_EQ(warnings, 2);
    EXPECT_EQ(f.core.commands("projection.publish"), 0);
    // The explicit confirmation carries confirm=true.
    EXPECT_TRUE(f.backend->invokeCommand("projection.publish", {{"projectionId", hex(proj)}, {"confirmed", true}}));
    ASSERT_TRUE(waitFor([&] { return f.core.commands("projection.publish") == 1; }));
    EXPECT_EQ(f.core.command("projection.publish")->args().at("confirm"), "true");
    EXPECT_EQ(f.core.command("projection.publish")->args().at("projection"), hex(proj).toStdString());
    // An ordinary READY projection (never published, or stopped by the user) needs no confirmation of this kind.
    pp->set_ready_but_inactive(false);
    pp->clear_state_detail();
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return !f.row(proj).value("needsConfirmation").toBool(); }));
    EXPECT_TRUE(f.backend->invokeCommand("projection.publish", {{"projectionId", hex(proj)}}));
    ASSERT_TRUE(waitFor([&] { return f.core.commands("projection.publish") == 2; }));
    EXPECT_EQ(f.core.command("projection.publish")->args().count("confirm"), 0u);
}

TEST(CoreBackendSeamless, WindowWithItsOwnSurfaceGetsSurfaceLocalInputAndVisibilityTiers) {
    Fixture f;
    f.start();
    const std::string wsurf = uuidBytes("wsurf");
    auto desktop = ring(640, 400);
    f.core.surface(f.surf, f.sess, desktop, 1);
    f.core.event(f.sessionEvent([](v1::Session& s) {
        s.set_seamless_input(true);
        s.set_seamless_mode("per_window_capture");
        s.set_state(v1::SESSION_STATE_CONNECTED_FOCUSED);
    }));
    v1::StateEvent wa;
    auto* w = wa.mutable_window_added()->mutable_window();
    w->set_window_id(7);
    w->set_session_id(f.sess);
    w->set_title("xterm");
    w->mutable_rect()->set_x(100);
    w->mutable_rect()->set_y(50);
    w->mutable_rect()->set_width(300);
    w->mutable_rect()->set_height(200);
    w->set_state_flags(v1::WINDOW_STATE_FLAG_VISIBLE);
    f.core.event(wa);
    const QString id = hex(f.sess) + ":7";
    ASSERT_TRUE(waitFor([&] { return f.backend->remoteWindows()->count() == 1; }));
    // No surface yet: a crop of the desktop surface.
    EXPECT_EQ(f.backend->remoteWindows()->byId(id).value("pixelSource").toString(), QString("crop"));
    EXPECT_EQ(f.backend->remoteWindows()->byId(id).value("sx").toInt(), 100);

    // The surface announcement alone binds it (a late subscriber gets no window_changed for it).
    auto wring = ring(300, 200);
    f.core.surface(wsurf, f.sess, wring, 1, true, 7);
    ASSERT_TRUE(waitFor([&] { return f.backend->remoteWindows()->byId(id).value("pixelSource").toString() == "surface"; }));
    w->set_surface_id(wsurf);
    v1::StateEvent wc;
    *wc.mutable_window_changed()->mutable_window() = *w;
    f.core.event(wc);
    spin(30);
    QVariantMap row = f.backend->remoteWindows()->byId(id);
    EXPECT_EQ(row.value("surfaceId").toString(), "surface:" + hex(wsurf));
    EXPECT_EQ(row.value("sx").toInt(), 0);
    // The window surface never becomes the endpoint's tile surface.
    EXPECT_EQ(f.row(f.ep).value("surfaceId").toString(), "surface:" + hex(f.surf));

    // Seamless mode off: the stream is reported hidden (paused). On: visible, then focused / hidden per window.
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kReportWindowVisibility) != nullptr; }));
    EXPECT_EQ(f.core.last(v1::ClientToCore::kReportWindowVisibility)->report_window_visibility().visibility(),
              v1::VISIBILITY_TIER_HIDDEN_PERSISTENT);
    f.backend->setSeamlessActive(true);
    f.backend->reportWindowVisibility(id, "focused");
    ASSERT_TRUE(waitFor([&] {
        return f.core.last(v1::ClientToCore::kReportWindowVisibility)->report_window_visibility().visibility() ==
               v1::VISIBILITY_TIER_FOCUSED;
    }));
    EXPECT_EQ(f.core.last(v1::ClientToCore::kReportWindowVisibility)->report_window_visibility().window_id(), 7u);
    f.backend->reportWindowVisibility(id, "hidden");
    ASSERT_TRUE(waitFor([&] {
        return f.core.last(v1::ClientToCore::kReportWindowVisibility)->report_window_visibility().visibility() ==
               v1::VISIBILITY_TIER_HIDDEN_PERSISTENT;
    }));

    // Window-targeted input: window id + surface id + surface-local coordinates, stamped with CLOCK_MONOTONIC.
    const rws::SessionId session{*rws::Uuid::fromBytes(f.sess)};
    rws::input::PointerEvent pe;
    pe.kind = rws::input::PointerEvent::Kind::Move;
    pe.x = 12;
    pe.y = 34;
    const std::uint64_t t0 = rws::frame::monotonicNowNs();
    f.backend->sendPointer(session, pe, 0, 7, row.value("surfaceId").toString());
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kInput) != nullptr; }));
    const auto ptr = f.core.last(v1::ClientToCore::kInput)->input().pointer();
    EXPECT_EQ(ptr.window_id(), 7u);
    EXPECT_EQ(ptr.surface_id(), wsurf);
    EXPECT_EQ(ptr.x(), 12);
    EXPECT_EQ(ptr.y(), 34);
    EXPECT_GE(ptr.monotonic_time_ns(), t0);
    EXPECT_LE(ptr.monotonic_time_ns(), rws::frame::monotonicNowNs());
    EXPECT_EQ(f.backend->remoteWindows()->byId(id).value("inputRole").toString(), QString());
    EXPECT_FALSE(f.backend->remoteWindows()->byId(id).value("viewOnly").toBool());
    // A modifier is its own key event for a window, exactly as for a tile: usage, press, no text.
    rws::input::KeyEvent shift;
    shift.usage = rws::input::key::LeftShift;
    shift.pressed = true;
    shift.unicode = U'A';  // whatever a platform attaches to it is not forwarded
    shift.modifiers = rws::input::ModShift;
    for (const quint64 target : {quint64{0}, quint64{7}}) {
        f.backend->sendKey(session, shift, target);
        ASSERT_TRUE(waitFor([&] {
            const auto& in = f.core.last(v1::ClientToCore::kInput)->input();
            return in.has_keyboard() && in.keyboard().physical_usage() == rws::input::key::LeftShift &&
                   in.keyboard().window_id() == target;
        }));
        const auto mk = f.core.last(v1::ClientToCore::kInput)->input().keyboard();
        EXPECT_TRUE(mk.pressed());
        EXPECT_EQ(mk.unicode_scalar(), 0u);
        EXPECT_EQ(mk.active_modifiers(), static_cast<std::uint32_t>(rws::input::ModShift));
        EXPECT_EQ(mk.preference(), v1::INPUT_ENCODING_PREFERENCE_PHYSICAL);
        if (target != 0)
            EXPECT_EQ(mk.keysym(), 0xffe1u);  // Shift_L
    }
    rws::input::KeyEvent ke;
    ke.usage = rws::input::key::A;
    ke.pressed = true;
    ke.unicode = U'A';  // Shift held: the agent is told the symbol, and the release names the same keysym
    ke.platformScancode = 38;
    ke.modifiers = rws::input::ModShift;
    // The same key for the desktop tile first: the reference envelope.
    f.backend->sendKey(session, ke, 0);
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kInput)->input().keyboard().physical_usage() == rws::input::key::A; }));
    const auto tileKey = f.core.last(v1::ClientToCore::kInput)->input().keyboard();
    EXPECT_EQ(tileKey.window_id(), 0u);
    EXPECT_EQ(tileKey.physical_usage(), rws::input::key::A);
    f.backend->sendKey(session, ke, 7);
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kInput)->input().keyboard().window_id() == 7; }));
    const auto key = f.core.last(v1::ClientToCore::kInput)->input().keyboard();
    EXPECT_EQ(key.window_id(), 7u);
    EXPECT_EQ(key.keysym(), static_cast<std::uint32_t>('A'));
    // The physical key travels with the symbol, exactly as for a tile: core derives the agent's keycode from it.
    EXPECT_EQ(key.physical_usage(), rws::input::key::A);
    EXPECT_EQ(key.physical_usage(), tileKey.physical_usage());
    EXPECT_EQ(key.platform_scancode(), 38u);
    EXPECT_EQ(key.platform_scancode(), tileKey.platform_scancode());
    EXPECT_EQ(key.unicode_scalar(), tileKey.unicode_scalar());
    EXPECT_EQ(key.unicode_scalar(), static_cast<std::uint32_t>('A'));
    EXPECT_EQ(key.active_modifiers(), tileKey.active_modifiers());
    EXPECT_EQ(key.preference(), v1::INPUT_ENCODING_PREFERENCE_PHYSICAL);
    EXPECT_EQ(key.preference(), tileKey.preference());
    EXPECT_TRUE(key.pressed());
    EXPECT_GE(key.monotonic_time_ns(), t0);
    ke.pressed = false;
    ke.unicode = 0;  // Qt gives a release no text, and Shift may be up by now
    f.backend->sendKey(session, ke, 7);
    ASSERT_TRUE(waitFor([&] { return !f.core.last(v1::ClientToCore::kInput)->input().keyboard().pressed(); }));
    EXPECT_EQ(f.core.last(v1::ClientToCore::kInput)->input().keyboard().keysym(), static_cast<std::uint32_t>('A'));
    EXPECT_EQ(f.core.last(v1::ClientToCore::kInput)->input().keyboard().physical_usage(), rws::input::key::A);
    EXPECT_EQ(f.core.last(v1::ClientToCore::kInput)->input().keyboard().platform_scancode(), 38u);

    EXPECT_EQ(key.active_modifiers(), static_cast<std::uint32_t>(rws::input::ModShift));

    // Another controller owns the endpoint's seamless input: core says so in seamless_detail. The window is
    // marked view only, and its input still goes out window-targeted and surface-local: core drops it; the
    // shell never turns it into desktop input for the session.
    v1::StateEvent ee;
    *ee.mutable_endpoint_changed()->mutable_endpoint() = f.core.snapshot.endpoints(0);
    ee.mutable_endpoint_changed()->mutable_endpoint()->mutable_status()->set_seamless_mode("per_window_capture");
    ee.mutable_endpoint_changed()->mutable_endpoint()->mutable_status()->set_seamless_detail(
        "agent 1.2 via companion; input=observer: controller desk-2 owns input");
    f.core.event(ee);
    f.core.event(f.sessionEvent([](v1::Session& s) {
        s.set_seamless_mode("per_window_capture");
        s.set_seamless_input(false);
    }));
    ASSERT_TRUE(waitFor([&] { return f.backend->remoteWindows()->byId(id).value("viewOnly").toBool(); }));
    EXPECT_EQ(f.backend->remoteWindows()->byId(id).value("inputRole").toString(), QString("observer"));
    EXPECT_EQ(f.row(f.ep).value("seamlessInput").toString(), QString("observer"));
    EXPECT_EQ(f.row(f.ep).value("seamlessInputReason").toString(), QString("controller desk-2 owns input"));
    EXPECT_EQ(f.row(f.ep).value("seamlessDetail").toString(), QString("agent 1.2 via companion"));
    pe.x = 40;
    pe.y = 50;
    f.backend->sendPointer(session, pe, 0, 7, f.backend->remoteWindows()->byId(id).value("surfaceId").toString());
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kInput)->input().has_pointer(); }));
    const auto observed = f.core.last(v1::ClientToCore::kInput)->input().pointer();
    EXPECT_EQ(observed.window_id(), 7u);
    EXPECT_EQ(observed.surface_id(), wsurf);
    EXPECT_EQ(observed.x(), 40);  // not window rect + offset: no desktop-coordinate fallback
    EXPECT_EQ(observed.y(), 50);
    ee.mutable_endpoint_changed()->mutable_endpoint()->mutable_status()->set_seamless_detail("agent 1.2; input=owner");
    f.core.event(ee);
    ASSERT_TRUE(waitFor([&] { return f.backend->remoteWindows()->byId(id).value("inputRole").toString() == "owner"; }));
    EXPECT_FALSE(f.backend->remoteWindows()->byId(id).value("viewOnly").toBool());
    ee.mutable_endpoint_changed()->mutable_endpoint()->mutable_status()->set_seamless_detail("agent; input=whatever");
    f.core.event(ee);
    ASSERT_TRUE(waitFor([&] { return f.row(f.ep).value("seamlessDetail").toString() == "agent; input=whatever"; }));
    EXPECT_EQ(f.row(f.ep).value("seamlessInput").toString(), QString());

    // A popup with its own surface is positioned relative to the window it overlaps.
    const std::string msurf = uuidBytes("msurf");
    auto mring = ring(120, 160);
    f.core.surface(msurf, f.sess, mring, 1, true, 9);
    v1::StateEvent ma;
    auto* menu = ma.mutable_window_added()->mutable_window();
    menu->set_window_id(9);
    menu->set_session_id(f.sess);
    menu->mutable_rect()->set_x(150);
    menu->mutable_rect()->set_y(80);
    menu->mutable_rect()->set_width(120);
    menu->mutable_rect()->set_height(160);
    menu->set_state_flags(v1::WINDOW_STATE_FLAG_VISIBLE | v1::WINDOW_STATE_FLAG_POPUP);
    menu->set_surface_id(msurf);
    f.core.event(ma);
    const QString menuId = hex(f.sess) + ":9";
    ASSERT_TRUE(waitFor([&] { return f.backend->remoteWindows()->count() == 2; }));
    EXPECT_TRUE(f.backend->remoteWindows()->byId(menuId).value("popup").toBool());
    EXPECT_EQ(f.backend->remoteWindows()->byId(menuId).value("parentId").toString(), id);

    // The surface goes away (removed + window_changed without a surface): a crop again.
    v1::StateEvent gone;
    gone.mutable_surface_changed()->mutable_surface()->set_surface_id(wsurf);
    gone.mutable_surface_changed()->mutable_surface()->set_session_id(f.sess);
    gone.mutable_surface_changed()->mutable_surface()->mutable_shm()->set_window_id(7);
    gone.mutable_surface_changed()->set_removed(true);
    f.core.event(gone);
    ASSERT_TRUE(waitFor([&] { return f.backend->remoteWindows()->byId(id).value("pixelSource").toString() == "crop"; }));
    EXPECT_EQ(f.backend->remoteWindows()->byId(id).value("surfaceId").toString(), "surface:" + hex(f.surf));
    // The session ends: its per-window rings (never listed in Session.surfaces) go with it.
    v1::StateEvent end = f.sessionEvent([](v1::Session&) {});
    end.mutable_session_changed()->set_removed(true);
    f.core.event(end);
    ASSERT_TRUE(waitFor([&] { return f.backend->openSurfaceCount() == 0; }));
}

TEST(CoreBackendClipboard, LocalTextLeavesOnlyOnExplicitPasteAndCrossZoneNeedsConfirmation) {
    Fixture f;
    f.start();
    QClipboard* cb = QGuiApplication::clipboard();
    cb->setText("local secret text");
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kClipboardOffer) != nullptr; }));
    const auto offer = f.core.last(v1::ClientToCore::kClipboardOffer)->clipboard_offer();
    ASSERT_FALSE(offer.offer_id().empty());
    EXPECT_EQ(offer.total_size_bytes(), 17u);  // size only
    for (const auto& m : f.core.received)
        EXPECT_EQ(m.SerializeAsString().find("local secret text"), std::string::npos);

    // Core asks for the text. Nothing is sent until the user pastes.
    v1::StateEvent ask;
    ask.mutable_clipboard_request()->set_offer_id(offer.offer_id());
    f.core.event(ask);
    v1::StateEvent current;  // the broker's newest item is the controller's
    current.mutable_clipboard_offer()->set_offer_id("e1");
    current.mutable_clipboard_offer()->set_trust_zone_name("controller");
    f.core.event(current);
    spin(150);
    EXPECT_EQ(f.core.last(v1::ClientToCore::kClipboardData), nullptr);

    f.core.commandResult["clipboard.paste"] = {{"status", "needs_confirmation"}, {"request", "5"}};
    EXPECT_TRUE(f.backend->invokeCommand("clipboard.paste"));
    ASSERT_TRUE(waitFor([&] { return f.core.commands("clipboard.paste") == 1; }));
    const auto* data = f.core.last(v1::ClientToCore::kClipboardData);
    ASSERT_NE(data, nullptr);  // handed to the broker first, then the paste
    EXPECT_EQ(data->clipboard_data().offer_id(), offer.offer_id());
    EXPECT_EQ(data->clipboard_data().data(), "local secret text");

    // Cross-zone: core raises a confirmation; the shell shows it and answers with clipboard.confirm.
    v1::StateEvent conf;
    auto* c = conf.mutable_clipboard_confirmation();
    c->set_request_id(5);
    c->set_target_session_id(f.sess);
    c->set_target_endpoint_id(f.ep);
    c->set_origin_zone("personal");
    c->set_target_zone("production");
    c->set_size_bytes(17);
    c->set_expires_in_ms(60000);
    f.core.event(conf);
    ASSERT_TRUE(waitFor([&] { return f.backend->clipboardOffer().value("active").toBool(); }));
    EXPECT_EQ(f.backend->clipboardOffer().value("targetName").toString(), QString("linux-a"));
    EXPECT_EQ(f.backend->clipboardOffer().value("targetZone").toString(), QString("production"));
    EXPECT_EQ(f.backend->clipboardOffer().value("originName").toString(), QString("This computer"));
    EXPECT_EQ(f.core.commands("clipboard.confirm"), 0);  // never automatic
    EXPECT_TRUE(f.backend->invokeCommand("clipboard.offer.reject"));
    ASSERT_TRUE(waitFor([&] { return f.core.commands("clipboard.confirm") == 1; }));
    EXPECT_EQ(f.core.command("clipboard.confirm")->args().at("request"), "5");
    EXPECT_EQ(f.core.command("clipboard.confirm")->args().at("allow"), "false");
    EXPECT_FALSE(f.backend->clipboardOffer().value("active").toBool());

    // Remote -> this computer only on request; what arrives is not offered back.
    const int offers = f.core.count([](const v1::ClientToCore& m) { return m.has_clipboard_offer(); });
    f.core.clipboardForController = "from remote";
    EXPECT_TRUE(f.backend->invokeCommand("clipboard.copy_to_local"));
    ASSERT_TRUE(waitFor([&] { return cb->text() == "from remote"; }));
    spin(100);
    EXPECT_EQ(f.core.count([](const v1::ClientToCore& m) { return m.has_clipboard_offer(); }), offers);

    // Policy off: local copies are not announced at all.
    f.backend->setLocalClipboardOffers(false);
    cb->setText("another local copy");
    spin(150);
    EXPECT_EQ(f.core.count([](const v1::ClientToCore& m) { return m.has_clipboard_offer(); }), offers);
}

TEST(CoreBackendEndpoints, EditKeepsTheEndpointAndCarriesGatewayAndDriveFields) {
    Fixture f;
    f.core.snapshot.mutable_endpoints(0)->mutable_profiles(0)->set_protocol(v1::PROTOCOL_RDP);
    f.core.snapshot.mutable_endpoints(0)->mutable_profiles(0)->set_host("10.0.0.5");
    f.core.snapshot.mutable_endpoints(0)->mutable_profiles(0)->set_port(3389);
    f.core.snapshot.mutable_endpoints(0)->mutable_profiles(0)->set_credential_id("cred-1");
    f.start();
    QVariantMap spec = f.backend->endpointSpec(hex(f.ep));
    EXPECT_EQ(spec.value("host").toString(), QString("10.0.0.5"));
    EXPECT_EQ(spec.value("driveRedirection").toString(), QString("off"));
    spec["gatewayHost"] = "rdgw.example.com";
    spec["gatewayUsername"] = "gwuser";
    spec["driveRedirection"] = "rw";
    const QString req = f.backend->addEndpoint(spec);
    ASSERT_FALSE(req.isEmpty());
    f.backend->submitSecret(req, QString());  // empty: keep the stored credential
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kUpsertEndpoint) != nullptr; }));
    const auto& e = f.core.last(v1::ClientToCore::kUpsertEndpoint)->upsert_endpoint().endpoint();
    EXPECT_EQ(e.id(), f.ep);
    EXPECT_EQ(e.slot(), 1u);
    ASSERT_EQ(e.profiles_size(), 1);
    EXPECT_EQ(e.profiles(0).gateway_host(), "rdgw.example.com");
    EXPECT_EQ(e.profiles(0).gateway_port(), 443u);
    EXPECT_EQ(e.profiles(0).gateway_username(), "gwuser");
    EXPECT_EQ(e.profiles(0).drive_redirection(), v1::DRIVE_REDIRECTION_MODE_READ_WRITE);
    EXPECT_EQ(e.profiles(0).credential_id(), "cred-1");
    spin(50);
    EXPECT_EQ(f.core.last(v1::ClientToCore::kSetCredential), nullptr);

    // Gateway / drive on a VNC endpoint is refused before anything is sent.
    spec["protocol"] = "VNC";
    EXPECT_TRUE(f.backend->addEndpoint(spec).isEmpty());

    // Enrolment: the code is in the one request and nowhere in the backend's published state.
    f.backend->enrolCompanion({{"name", "c"}, {"address", "127.0.0.1:47810"}, {"scopes", QStringList{"health", "projection"}}},
                              "ONE-TIME-CODE");
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kRelayEnrol) != nullptr; }));
    const auto& en = f.core.last(v1::ClientToCore::kRelayEnrol)->relay_enrol();
    EXPECT_EQ(en.code().secret(), "ONE-TIME-CODE");
    EXPECT_TRUE(en.code().sensitive());
    EXPECT_EQ(en.scopes_size(), 2);
    for (const QVariant& v : f.backend->enrolState().values())
        EXPECT_FALSE(v.toString().contains("ONE-TIME-CODE"));
}

// rws-core activates a workspace with the focus at none; the shell must not put it back on its own.
TEST(CoreBackendFocus, WorkspaceActivationLeavesFocusAtNone) {
    struct NoAutoFocus : FakeBackend {
        bool focusOnActivate() const override { return false; }
    } b;
    b.add("a", 1);
    b.add("b", 2);
    ShellSettings settings;
    WorkspaceController ws(&b, &settings);
    ws.setInitialTopology(*rws::layout::standardTopology("ultrawide-only"));
    ws.setStageRect(0, 0, 0, 3440, 1400);
    spin(40);
    ASSERT_EQ(ws.tiles()->count(), 2);
    EXPECT_EQ(ws.focusedTileId(), QString());  // start: nothing focused
    EXPECT_TRUE(ws.focusSlot(2));              // an explicit choice still focuses
    EXPECT_FALSE(ws.focusedTileId().isEmpty());
    // Two saved workspaces; switching between them never restores or invents a focus.
    auto layout = ws.effectiveLayout();
    WorkspaceInfo one, two;
    one.layout = layout;
    one.layout.id = rws::WorkspaceId::generate();
    one.layout.name = "one";
    two.layout = layout;
    two.layout.id = rws::WorkspaceId::generate();
    two.layout.name = "two";
    b.setLayouts({one, two}, rws::shell::idString(one.layout.id));
    spin(40);
    EXPECT_EQ(ws.focusedTileId(), QString());
    EXPECT_TRUE(ws.focusSlot(1));
    b.setLayouts({one, two}, rws::shell::idString(two.layout.id));
    spin(40);
    EXPECT_EQ(ws.focusedTileId(), QString());
    b.setLayouts({one, two}, rws::shell::idString(one.layout.id));
    spin(40);
    EXPECT_EQ(ws.focusedTileId(), QString()) << "the focus remembered for a workspace must not come back on activation";
}

namespace {
namespace L = rws::layout;
const L::DebounceConfig kFastDebounce{std::chrono::milliseconds(20), std::chrono::milliseconds(200)};

QRectF tileRect(WorkspaceController& ws, const QString& endpointId) {
    for (const QVariantMap& t : ws.tiles()->rows())
        if (t.value("endpointId").toString() == endpointId)
            return QRectF(t.value("x").toDouble(), t.value("y").toDouble(), t.value("w").toDouble(), t.value("h").toDouble());
    return {};
}
std::string geometryOf(v1::Workspace w) {  // what must not change: zones and tiles as stored
    w.clear_active();
    return w.SerializeAsString();
}

// A shell on the desk (dual 4K) with one saved workspace in the scripted core, and what it takes to dock/undock:
// the display change, then core's own answer to the reported topology.
struct VariantRig {
    Fixture f;
    WorkspaceScript core{f.core};
    ShellSettings settings;
    std::unique_ptr<WorkspaceController> ws;
    const L::Topology desk = *L::standardTopology("dual-4k"), laptop = *L::standardTopology("laptop");
    std::string base, deskProfile, laptopProfile;

    void start() {
        f.start();
        ws = std::make_unique<WorkspaceController>(f.backend.get(), &settings);
        ws->setDebounce(kFastDebounce);
        ws->setInitialTopology(desk);
        stage(desk);
        ASSERT_TRUE(waitFor([&] { return core.topologies.size() == 1 && f.backend->topologyProfiles().size() == 1; }));
        deskProfile = ws->profile().id.value.toBytes();
        core.topologyBecame(deskProfile);
        ASSERT_TRUE(ws->layoutIsAutomatic());
        ASSERT_TRUE(ws->saveLayout());  // the desk layout: created and activated in core
        ASSERT_TRUE(waitFor([&] { return core.workspaces.size() == 1 && !core.active.empty() && !ws->layoutIsAutomatic(); }));
        spin(40);
        base = core.active;
        ASSERT_EQ(core.workspaces[base].topology_profile_id(), deskProfile);
    }
    // Display change as the window system reports it; core has not answered yet.
    void displays(const L::Topology& t) {
        ws->onDisplayChange(t);
        spin(150);
        stage(t);
        spin(30);
    }
    void stage(const L::Topology& t) {
        for (std::size_t i = 0; i < t.displays.size(); ++i)
            ws->setStageRect(static_cast<int>(i), 0, 0, t.displays[i].logical.w, t.displays[i].logical.h);
    }
    void undock() {
        displays(laptop);
        ASSERT_TRUE(waitFor([&] { return core.topologies.size() == 2; }));
        laptopProfile = ws->profile().id.value.toBytes();
        ASSERT_NE(laptopProfile, deskProfile);
        core.topologyBecame(laptopProfile);
        spin(60);
    }
    void redock() {
        displays(desk);
        core.topologyBecame(deskProfile);
        spin(60);
    }
    std::string variant() const {
        for (const auto& [id, w] : core.workspaces)
            if (w.variant_of() == base)
                return id;
        return {};
    }
};
}  // namespace

TEST(CoreBackendVariants, DeskAndLaptopLayoutsAreSeparateWorkspacesInCoreAndSurviveUndockRedock) {
    QTemporaryDir cfg;
    const QString settingsPath = cfg.path() + "/shell.json";
    VariantRig r;
    r.start();
    if (::testing::Test::HasFatalFailure())
        return;
    ShellSettings fileSettings(settingsPath);  // a second, file-backed settings object watches what gets written
    fileSettings.setHoverFocus(true);
    auto& ws = *r.ws;
    const QString ep = hex(r.f.ep);
    const QRectF deskRect = tileRect(ws, ep);
    ASSERT_FALSE(deskRect.isEmpty());
    const std::string deskStored = geometryOf(r.core.workspaces[r.base]);
    EXPECT_EQ(ws.effectiveWorkspaceId(), hex(r.base));

    // Undock: no variant yet, the desk layout is shown remapped and core keeps the base active.
    r.undock();
    if (::testing::Test::HasFatalFailure())
        return;
    EXPECT_TRUE(ws.remapped());
    EXPECT_FALSE(ws.layoutIsVariant());
    EXPECT_EQ(r.core.active, r.base);
    // Editing here upserts a variant: variant_of = base, the laptop's topology profile, never the base itself.
    ASSERT_TRUE(ws.editBegin(0));
    ASSERT_TRUE(ws.editApplyTemplate("50/50"));
    ASSERT_TRUE(ws.editApply());
    ASSERT_TRUE(waitFor([&] { return r.core.variants() == 1 && r.f.backend->activeWorkspaceId() == hex(r.variant()); }));
    spin(40);
    const std::string variant = r.variant();
    const v1::Workspace stored = r.core.workspaces[variant];
    EXPECT_EQ(stored.variant_of(), r.base);
    EXPECT_EQ(stored.topology_profile_id(), r.laptopProfile);
    EXPECT_EQ(stored.slot(), 0u);
    EXPECT_NE(stored.id(), r.base);
    for (const auto& t : stored.tiles())  // primary keys in core's store: never shared with the base
        for (const auto& b : r.core.workspaces[r.base].tiles())
            EXPECT_NE(t.id(), b.id());
    EXPECT_EQ(geometryOf(r.core.workspaces[r.base]), deskStored) << "the desk layout was overwritten (DISP-006)";
    EXPECT_TRUE(ws.layoutIsVariant());
    EXPECT_FALSE(ws.remapped());
    EXPECT_EQ(ws.effectiveWorkspaceId(), hex(variant));  // focus reports name the workspace core has active
    const QRectF laptopRect = tileRect(ws, ep);
    EXPECT_NEAR(laptopRect.width(), r.laptop.displays[0].logical.w / 2.0, 1.0);
    // One row per family in the switcher, marked as showing its variant.
    ASSERT_EQ(ws.workspaces()->count(), 1);
    EXPECT_EQ(ws.workspaces()->get(0).value("id").toString(), hex(r.base));
    EXPECT_TRUE(ws.workspaces()->get(0).value("active").toBool());
    EXPECT_TRUE(ws.workspaces()->get(0).value("templateName").toString().contains("variant for"));
    // A second edit updates the same variant (one per base and topology).
    ASSERT_TRUE(ws.focusSlot(1));
    ASSERT_TRUE(ws.cycleFit());
    ASSERT_TRUE(waitFor([&] {
        return r.core.workspaces[variant].tiles_size() == 1 && r.core.workspaces[variant].tiles(0).fit_mode() != stored.tiles(0).fit_mode();
    }));
    EXPECT_EQ(r.core.variants(), 1);
    EXPECT_EQ(r.core.workspaces[variant].variant_of(), r.base);
    EXPECT_EQ(r.core.workspaces[variant].name(), stored.name());  // "<base> @ <topology>", not renamed to the base
    EXPECT_EQ(geometryOf(r.core.workspaces[r.base]), deskStored);
    const std::string laptopStored = geometryOf(r.core.workspaces[variant]);

    // Redock. Before core has said anything the shell already shows the desk layout, not the laptop variant
    // stretched over the desk; then core's unsolicited workspace_changed{activated} names the base.
    r.displays(r.desk);
    EXPECT_FALSE(ws.layoutIsVariant());
    EXPECT_FALSE(ws.remapped());
    EXPECT_EQ(r.f.backend->activeWorkspaceId(), hex(variant));  // core has not answered yet
    r.core.topologyBecame(r.deskProfile);
    ASSERT_TRUE(waitFor([&] { return r.f.backend->activeWorkspaceId() == hex(r.base); }));
    spin(40);
    EXPECT_FALSE(ws.layoutIsVariant());
    EXPECT_FALSE(ws.remapped());
    EXPECT_EQ(ws.effectiveWorkspaceId(), hex(r.base));
    EXPECT_EQ(tileRect(ws, ep), deskRect) << "the desk layout did not survive the undock / redock cycle";
    EXPECT_EQ(geometryOf(r.core.workspaces[r.base]), deskStored);
    // Editing at the desk writes the base only.
    ASSERT_TRUE(ws.focusSlot(1));
    ASSERT_TRUE(ws.cycleFit());
    ASSERT_TRUE(waitFor([&] { return geometryOf(r.core.workspaces[r.base]) != deskStored; }));
    EXPECT_EQ(geometryOf(r.core.workspaces[variant]), laptopStored);
    EXPECT_TRUE(r.core.workspaces[r.base].variant_of().empty());
    EXPECT_EQ(r.core.workspaces[r.base].slot(), 1u);

    // Undock again: the variant is back, by core's event.
    r.undock();
    ASSERT_TRUE(waitFor([&] { return r.f.backend->activeWorkspaceId() == hex(variant); }));
    spin(40);
    EXPECT_TRUE(ws.layoutIsVariant());
    EXPECT_NEAR(tileRect(ws, ep).width(), laptopRect.width(), 0.5);
    EXPECT_EQ(geometryOf(r.core.workspaces[variant]), laptopStored);

    // workspace.activate: core answers with the member it chose; exact=true is passed through untouched.
    const int before = r.f.core.commands("workspace.activate");
    ASSERT_TRUE(r.f.backend->invokeCommand("workspace.activate", {{"slot", 1}}));
    ASSERT_TRUE(waitFor([&] { return r.f.core.commands("workspace.activate") == before + 1; }));
    EXPECT_EQ(r.f.core.command("workspace.activate")->args().count("exact"), 0u);
    spin(40);
    EXPECT_EQ(r.f.backend->activeWorkspaceId(), hex(variant));
    ASSERT_TRUE(r.f.backend->invokeCommand("workspace.activate", {{"id", hex(r.base)}, {"exact", true}}));
    ASSERT_TRUE(waitFor([&] { return r.f.core.commands("workspace.activate") == before + 2; }));
    EXPECT_EQ(r.f.core.command("workspace.activate")->args().at("exact"), "true");
    ASSERT_TRUE(waitFor([&] { return r.f.backend->activeWorkspaceId() == hex(r.base); }));
    // The activation result alone (no event yet) is followed too.
    r.core.active = variant;  // scripted: core switched without the shell having seen the event
    r.f.core.commandResult["workspace.activate"].clear();
    r.f.core.script = nullptr;
    r.f.core.commandResult["workspace.activate"] = {{"workspace_id", WorkspaceScript::uuidText(variant)},
                                                    {"base_workspace_id", WorkspaceScript::uuidText(r.base)},
                                                    {"variant", "true"}};
    ASSERT_TRUE(r.f.backend->invokeCommand("workspace.activate", {{"slot", 1}}));
    ASSERT_TRUE(waitFor([&] { return r.f.backend->activeWorkspaceId() == hex(variant); }));
    r.f.core.script = [&](const v1::ClientToCore& m, std::vector<v1::StateEvent>* out) { r.core.handle(m, out); };

    // Revert on the laptop deletes the variant in core; the base (remapped) is shown again.
    ASSERT_TRUE(ws.layoutIsVariant());
    ASSERT_TRUE(ws.revertLayout());
    ASSERT_TRUE(waitFor([&] { return r.core.variants() == 0 && r.f.backend->activeWorkspaceId() == hex(r.base); }));
    spin(40);
    ASSERT_NE(r.f.core.last(v1::ClientToCore::kDeleteWorkspace), nullptr);
    EXPECT_EQ(r.f.core.last(v1::ClientToCore::kDeleteWorkspace)->delete_workspace().id(), variant);
    EXPECT_FALSE(ws.layoutIsVariant());
    EXPECT_TRUE(ws.remapped());

    // Nothing of this went to shell.json.
    fileSettings.setHoverFocus(false);
    QFile file(settingsPath);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    EXPECT_FALSE(file.readAll().contains("workspace_variants"));
}

TEST(CoreBackendVariants, ShellJsonVariantsAreImportedIntoCoreOnceAndLeaveTheFile) {
    QTemporaryDir cfg;
    const QString path = cfg.path() + "/shell.json";
    VariantRig r;
    r.start();
    if (::testing::Test::HasFatalFailure())
        return;
    r.undock();
    if (::testing::Test::HasFatalFailure())
        return;
    auto& ws = *r.ws;
    ASSERT_TRUE(ws.remapped());
    // What an older shell wrote: "<workspace>|<profile>" -> layout carrying the base workspace's id and tile ids.
    L::WorkspaceLayout legacy = ws.effectiveLayout();
    ASSERT_FALSE(legacy.tiles.empty());
    legacy.tiles[0].fit = L::FitMode::Stretch;
    const QString key = hex(r.base) + "|" + hex(r.laptopProfile);
    const QString orphanKey = hex(uuidBytes("gone")) + "|" + hex(r.laptopProfile);
    const auto layoutJson = [&] { return QString::fromStdString(L::workspaceToJson(legacy, -1)); };
    {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(QStringLiteral("{\"input\":{\"hover_focus\":true},\"workspace_variants\":{\"%1\":%2,\"%3\":%2}}")
                    .arg(key, layoutJson(), orphanKey)
                    .toUtf8());
    }
    const auto fileText = [&] {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    };
    {
        ShellSettings old(path);
        ASSERT_EQ(old.legacyVariantKeys().size(), 2);
        EXPECT_TRUE(old.hoverFocus());
        // The shell starts with that file: the variant goes to core, by itself.
        WorkspaceController importer(r.f.backend.get(), &old);
        ASSERT_TRUE(waitFor([&] { return r.core.variants() == 1 && old.legacyVariantKeys().size() == 1; }));
        const v1::Workspace v = r.core.workspaces[r.variant()];
        EXPECT_EQ(v.variant_of(), r.base);
        EXPECT_EQ(v.topology_profile_id(), r.laptopProfile);
        ASSERT_EQ(v.tiles_size(), 1);
        EXPECT_EQ(v.tiles(0).fit_mode(), v1::FIT_MODE_STRETCH);
        EXPECT_NE(v.tiles(0).id(), r.core.workspaces[r.base].tiles(0).id());
        EXPECT_NE(v.id(), r.base);
        // Imported entries leave the file; one whose workspace core does not know is kept, not dropped.
        EXPECT_FALSE(fileText().contains(key.toUtf8()));
        EXPECT_TRUE(fileText().contains(orphanKey.toUtf8()));
        EXPECT_TRUE(fileText().contains("hover_focus"));
        EXPECT_TRUE(old.hoverFocus());
    }
    // The running shell (on the laptop) now shows it as its variant.
    ASSERT_TRUE(waitFor([&] { return ws.layoutIsVariant(); }));
    // Next start: nothing is imported twice.
    const int upserts = r.f.core.count([](const v1::ClientToCore& m) { return m.has_upsert_workspace(); });
    {
        ShellSettings again(path);
        EXPECT_EQ(again.legacyVariantKeys(), QStringList{orphanKey});
        WorkspaceController importer(r.f.backend.get(), &again);
        spin(120);
    }
    EXPECT_EQ(r.f.core.count([](const v1::ClientToCore& m) { return m.has_upsert_workspace(); }), upserts);
    EXPECT_EQ(r.core.variants(), 1);
    // A file whose entry core already has (imported by an earlier run that died before rewriting it): core wins.
    {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(QStringLiteral("{\"workspace_variants\":{\"%1\":%2}}").arg(key, layoutJson()).toUtf8());
    }
    {
        ShellSettings dup(path);
        WorkspaceController importer(r.f.backend.get(), &dup);
        spin(120);
        EXPECT_TRUE(dup.legacyVariantKeys().isEmpty());
    }
    EXPECT_EQ(r.f.core.count([](const v1::ClientToCore& m) { return m.has_upsert_workspace(); }), upserts);
    EXPECT_FALSE(fileText().contains("workspace_variants"));
}

// The real QML over the real CoreBackend: what the user sees of a projection that lost its transport.
// RWS_SHELL_SHOT_DIR=<dir> also writes core-projection-reattach.png / core-projection-confirm.png there
// (apps/shell/docs/screenshots).
TEST(CoreBackendProjection, StaleTileShowsReattachProgressAndTheInspectorAsksBeforeAttaching) {
    Fixture f;
    const std::string proj = uuidBytes("proj"), psess = uuidBytes("psess"), psurf = uuidBytes("psurf");
    auto* p = f.core.snapshot.add_projections();
    p->set_id(proj);
    p->set_endpoint_id(f.ep);
    p->set_source_name("build");
    p->set_provider("xvnc-virtual-output");
    p->set_changes_physical_console(true);
    p->set_state(v1::PROJECTION_STATE_LIVE);
    p->set_session_id(psess);
    auto* s = f.core.snapshot.add_sessions();
    s->set_id(psess);
    s->set_endpoint_id(f.ep);
    s->set_projection_id(proj);
    s->set_state(v1::SESSION_STATE_CONNECTED_BACKGROUND);
    s->set_freshness("live");
    f.start();
    auto own = ring(640, 400);
    f.core.surface(f.surf, f.sess, own, 1);
    auto pring = ring(800, 600);
    f.core.surface(psurf, psess, pring, 1, true, 0, proj);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("freshness").toString() == "live"; }));

    ShellSettings settings;
    WorkspaceController workspace(f.backend.get(), &settings);
    ShellController shell(f.backend.get(), &workspace, &settings);
    qApp->installEventFilter(&shell);  // as main() does: keys reach local UI through the controller only
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("backend", f.backend.get());
    engine.rootContext()->setContextProperty("workspace", &workspace);
    engine.rootContext()->setContextProperty("shell", &shell);
    engine.rootContext()->setContextProperty("settings", &settings);
    engine.rootContext()->setContextProperty("headless", true);
    WindowManager windows(&engine, &workspace, &shell, WindowManager::Options{});
    rws::layout::Topology one = *rws::layout::standardTopology("ultrawide-only");
    ASSERT_TRUE(windows.start(one)) << windows.lastError().toStdString();
    spin(150);
    QQuickWindow* window = windows.windowForDisplay(0);
    ASSERT_TRUE(window);
    ASSERT_EQ(workspace.tiles()->count(), 2);
    const QString shots = qEnvironmentVariable("RWS_SHELL_SHOT_DIR");
    // Visual tree (delegates are not QObject children of the window's content item).
    const std::function<QQuickItem*(QQuickItem*, const QString&)> find = [&](QQuickItem* root, const QString& name) -> QQuickItem* {
        if (root->objectName() == name && root->isVisible())
            return root;
        for (QQuickItem* child : root->childItems())
            if (QQuickItem* hit = find(child, name))
                return hit;
        return nullptr;
    };
    const auto visibleProgress = [&] { return find(window->contentItem(), "reattachProgress"); };
    EXPECT_EQ(visibleProgress(), nullptr);  // live: no overlay at all

    // Stale, second of five automatic attempts.
    v1::StateEvent pe;
    auto* pp = pe.mutable_projection_changed()->mutable_projection();
    *pp = *p;
    pp->set_state(v1::PROJECTION_STATE_STALE);
    pp->set_reattach_attempt(2);
    pp->set_reattach_max_attempts(5);
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return visibleProgress() != nullptr; }));
    EXPECT_EQ(visibleProgress()->property("attempt").toInt(), 2);
    EXPECT_EQ(visibleProgress()->property("max").toInt(), 5);
    spin(300);
    if (!shots.isEmpty())
        EXPECT_TRUE(windows.grabAll().save(shots + "/core-projection-reattach.png"));

    // Ready but inactive: the inspector's "publish again" only asks; Y confirms, anything else cancels.
    pp->set_state(v1::PROJECTION_STATE_READY);
    pp->set_reattach_attempt(0);
    pp->set_ready_but_inactive(true);
    pp->set_state_detail("ready_but_inactive: awaiting explicit activation");
    pp->clear_session_id();
    f.core.event(pe);
    ASSERT_TRUE(waitFor([&] { return f.row(proj).value("needsConfirmation").toBool(); }));
    EXPECT_EQ(visibleProgress(), nullptr);
    ASSERT_TRUE(shell.invoke("session.inspect", {{"endpointId", hex(proj)}}));
    spin(150);
    ASSERT_TRUE(shell.inspectorOpen());
    ASSERT_EQ(shell.inspectorEndpointId(), hex(proj));
    QQuickItem* panel = find(window->contentItem(), "inspectorPanel");
    ASSERT_TRUE(panel);
    const auto key = [&](Qt::Key k, const QString& text) {
        // The native scancode a Linux platform plugin delivers: the production path (scancode -> HID usage).
        const quint32 scancode =
            rws::input::usageToQtNativeScancodeLinux(rws::shell::qtKeyToUsage(k)).value_or(0);
        QKeyEvent press(QEvent::KeyPress, k, Qt::NoModifier, scancode, 0, 0, text);
        QCoreApplication::sendEvent(window, &press);
        QKeyEvent release(QEvent::KeyRelease, k, Qt::NoModifier, scancode, 0, 0);
        QCoreApplication::sendEvent(window, &release);
        spin(80);
    };
    key(Qt::Key_R, "r");
    EXPECT_TRUE(panel->property("attachConfirming").toBool());
    EXPECT_EQ(f.core.commands("projection.publish"), 0);
    spin(200);
    if (!shots.isEmpty())
        EXPECT_TRUE(windows.grabAll().save(shots + "/core-projection-confirm.png"));
    key(Qt::Key_N, "n");  // any other key: cancelled, nothing sent
    EXPECT_FALSE(panel->property("attachConfirming").toBool());
    EXPECT_TRUE(shell.inspectorOpen());
    EXPECT_EQ(f.core.commands("projection.publish"), 0);
    key(Qt::Key_R, "r");
    ASSERT_TRUE(panel->property("attachConfirming").toBool());
    key(Qt::Key_Y, "y");
    EXPECT_FALSE(panel->property("attachConfirming").toBool());
    ASSERT_TRUE(waitFor([&] { return f.core.commands("projection.publish") == 1; }));
    EXPECT_EQ(f.core.command("projection.publish")->args().at("confirm"), "true");
    EXPECT_EQ(f.core.command("projection.publish")->args().at("projection"), hex(proj).toStdString());
}
