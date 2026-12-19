// CoreBackend against a scripted stand-in for remotewm-core (a real remotewm::ipc::Server on a private socket): ring
// descriptors, surface replacement and removal, projections as rows, per-window surfaces and window-targeted
// input, freshness / audio honesty, the clipboard confirmation and the local clipboard bridge.
#include "core_backend.h"

#include <dirent.h>
#include <gtest/gtest.h>

#include <QBuffer>
#include <QClipboard>
#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <fstream>

#include "core_api.pb.h"
#include "fake_backend.h"
#include "qt_input.h"
#include "remotewm/base/ids.h"
#include "remotewm/frame/frame_ring.h"
#include "remotewm/ipc/framing.h"
#include "remotewm/ipc/server.h"
#include "remotewm/layout/json.h"
#include "remotewm/render/frame_source_registry.h"
#include "shell_controller.h"
#include "shell_settings.h"
#include "window_manager.h"
#include "workspace_controller.h"

namespace v1 = remotewm::v1;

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
    return remotewm::layout::deterministicUuid(seed).toBytes();
}
QString hex(const std::string& bytes) {
    return QString::fromStdString(remotewm::Uuid::fromBytes(bytes)->toString());
}

// Plays remotewm-core: answers Hello / Subscribe, sends whatever the test asks for, records what the shell sent.
class FakeCore : public QObject {
public:
    FakeCore() {
        path = dir.path() + "/core.sock";
        EXPECT_TRUE(server.listen(path));
        connect(&server, &remotewm::ipc::Server::newConnection, this, [this](remotewm::ipc::Connection* c) {
            conn = c;
            connect(c, &remotewm::ipc::Connection::messageReceived, this, [this](const QByteArray& payload) {
                auto msg = remotewm::ipc::parseMessage<v1::ClientToCore>(payload);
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
                    *r->mutable_list_relays() = relays;
                } else if (msg->has_clipboard_request()) {
                    r->mutable_clipboard_data()->set_format(msg->clipboard_request().format());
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
    void surface(const std::string& surfaceId, const std::string& session, const remotewm::frame::FrameRingWriter& ring,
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
        return count(
            [&](const v1::ClientToCore& m) { return m.has_invoke_command() && m.invoke_command().command_id() == id; });
    }
    const v1::InvokeCommandRequest* command(const std::string& id) const {
        for (auto it = received.rbegin(); it != received.rend(); ++it)
            if (it->has_invoke_command() && it->invoke_command().command_id() == id)
                return &it->invoke_command();
        return nullptr;
    }

    QTemporaryDir dir;
    QString path;
    remotewm::ipc::Server server;
    remotewm::ipc::Connection* conn = nullptr;
    v1::Snapshot snapshot;
    v1::SubscribeRequest subscribe;
    bool subscribed = false;
    std::vector<v1::ClientToCore> received;
    v1::ListRelaysResponse relays;
    std::map<std::string, std::map<std::string, std::string>> commandResult;
    std::string clipboardForController;
    // Optional behaviour on top of the canned answers: sees every request, may queue events sent after the reply.
    std::function<void(const v1::ClientToCore&, std::vector<v1::StateEvent>*)> script;
};

// remotewm-core's workspace families, as its README states them: upserts are stored and echoed, a variant has slot 0,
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
    static std::string uuidText(const std::string& bytes) { return remotewm::Uuid::fromBytes(bytes)->toString(); }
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
                {"topology_profile_id", workspaces[chosen].topology_profile_id().empty()
                                            ? ""
                                            : uuidText(workspaces[chosen].topology_profile_id())}};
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
    std::shared_ptr<remotewm::render::IFrameSource> source(const std::string& surfaceId) {
        return remotewm::render::FrameSourceRegistry::instance()->find("surface:" + hex(surfaceId));
    }
    v1::StateEvent sessionEvent(const std::function<void(v1::Session&)>& edit) {
        v1::StateEvent ev;
        auto* s = ev.mutable_session_changed()->mutable_session();
        *s = core.snapshot.sessions(0);
        edit(*s);
        return ev;
    }
};

remotewm::frame::FrameRingWriter ring(std::uint32_t w, std::uint32_t h) {
    auto r = remotewm::frame::FrameRingWriter::createMemfd(w, h);
    EXPECT_TRUE(r.has_value());
    auto px = r->beginFrame(remotewm::frame::BeginMode::Discard);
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
    const std::string name = remotewm::frame::makeRingName(remotewm::SessionId::generate(), 7);
    auto named = remotewm::frame::FrameRingWriter::create(name, 200, 120);
    ASSERT_TRUE(named.has_value());
    (void)named->beginFrame(remotewm::frame::BeginMode::Discard);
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
    EXPECT_TRUE(
        f.backend->requestRemoteResize(remotewm::SessionId{*remotewm::Uuid::fromBytes(f.sess)}, QSize(1600, 900)));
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
    f.backend->reportTileGeometry(
        TileReport{"t", hex(proj), false, QSize(800, 600), remotewm::layout::VisibilityTier::Visible, 1.0});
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
    f.backend->invokeCommand(
        "projection.publish",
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
    ws.setInitialTopology(*remotewm::layout::standardTopology("ultrawide-only"));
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
    EXPECT_TRUE(row.value("overlayText").toString().contains("attempt 2 of 5"))
        << row.value("overlayText").toString().toStdString();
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
    w->set_from_snapshot(true);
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
    EXPECT_TRUE(f.backend->remoteWindows()->byId(id).value("fromSnapshot").toBool());

    // The surface announcement alone binds it (a late subscriber gets no window_changed for it).
    auto wring = ring(300, 200);
    f.core.surface(wsurf, f.sess, wring, 1, true, 7);
    ASSERT_TRUE(
        waitFor([&] { return f.backend->remoteWindows()->byId(id).value("pixelSource").toString() == "surface"; }));
    w->set_surface_id(wsurf);
    v1::StateEvent wc;
    *wc.mutable_window_changed()->mutable_window() = *w;
    wc.mutable_window_changed()->mutable_window()->clear_from_snapshot();
    f.core.event(wc);
    spin(30);
    QVariantMap row = f.backend->remoteWindows()->byId(id);
    EXPECT_EQ(row.value("surfaceId").toString(), "surface:" + hex(wsurf));
    EXPECT_TRUE(row.value("fromSnapshot").toBool());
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
    const remotewm::SessionId session{*remotewm::Uuid::fromBytes(f.sess)};
    remotewm::input::PointerEvent pe;
    pe.kind = remotewm::input::PointerEvent::Kind::Move;
    pe.x = 12;
    pe.y = 34;
    const std::uint64_t t0 = remotewm::frame::monotonicNowNs();
    f.backend->sendPointer(session, pe, 0, 7, row.value("surfaceId").toString());
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kInput) != nullptr; }));
    const auto ptr = f.core.last(v1::ClientToCore::kInput)->input().pointer();
    EXPECT_EQ(ptr.window_id(), 7u);
    EXPECT_EQ(ptr.surface_id(), wsurf);
    EXPECT_EQ(ptr.x(), 12);
    EXPECT_EQ(ptr.y(), 34);
    EXPECT_GE(ptr.monotonic_time_ns(), t0);
    EXPECT_LE(ptr.monotonic_time_ns(), remotewm::frame::monotonicNowNs());
    EXPECT_EQ(f.backend->remoteWindows()->byId(id).value("inputRole").toString(), QString());
    EXPECT_FALSE(f.backend->remoteWindows()->byId(id).value("viewOnly").toBool());
    // A modifier is its own key event for a window, exactly as for a tile: usage, press, no text.
    remotewm::input::KeyEvent shift;
    shift.usage = remotewm::input::key::LeftShift;
    shift.pressed = true;
    shift.unicode = U'A';  // whatever a platform attaches to it is not forwarded
    shift.modifiers = remotewm::input::ModShift;
    for (const quint64 target : {quint64{0}, quint64{7}}) {
        f.backend->sendKey(session, shift, target);
        ASSERT_TRUE(waitFor([&] {
            const auto& in = f.core.last(v1::ClientToCore::kInput)->input();
            return in.has_keyboard() && in.keyboard().physical_usage() == remotewm::input::key::LeftShift &&
                   in.keyboard().window_id() == target;
        }));
        const auto mk = f.core.last(v1::ClientToCore::kInput)->input().keyboard();
        EXPECT_TRUE(mk.pressed());
        EXPECT_EQ(mk.unicode_scalar(), 0u);
        EXPECT_EQ(mk.active_modifiers(), static_cast<std::uint32_t>(remotewm::input::ModShift));
        EXPECT_EQ(mk.preference(), v1::INPUT_ENCODING_PREFERENCE_PHYSICAL);
        if (target != 0) {
            EXPECT_EQ(mk.keysym(), 0xffe1u);  // Shift_L
        }
    }
    remotewm::input::KeyEvent ke;
    ke.usage = remotewm::input::key::A;
    ke.pressed = true;
    ke.unicode = U'A';  // Shift held: the agent is told the symbol, and the release names the same keysym
    ke.platformScancode = 38;
    ke.modifiers = remotewm::input::ModShift;
    // The same key for the desktop tile first: the reference envelope.
    f.backend->sendKey(session, ke, 0);
    ASSERT_TRUE(waitFor([&] {
        return f.core.last(v1::ClientToCore::kInput)->input().keyboard().physical_usage() == remotewm::input::key::A;
    }));
    const auto tileKey = f.core.last(v1::ClientToCore::kInput)->input().keyboard();
    EXPECT_EQ(tileKey.window_id(), 0u);
    EXPECT_EQ(tileKey.physical_usage(), remotewm::input::key::A);
    f.backend->sendKey(session, ke, 7);
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kInput)->input().keyboard().window_id() == 7; }));
    const auto key = f.core.last(v1::ClientToCore::kInput)->input().keyboard();
    EXPECT_EQ(key.window_id(), 7u);
    EXPECT_EQ(key.keysym(), static_cast<std::uint32_t>('A'));
    // The physical key travels with the symbol, exactly as for a tile: core derives the agent's keycode from it.
    EXPECT_EQ(key.physical_usage(), remotewm::input::key::A);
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
    EXPECT_EQ(f.core.last(v1::ClientToCore::kInput)->input().keyboard().physical_usage(), remotewm::input::key::A);
    EXPECT_EQ(f.core.last(v1::ClientToCore::kInput)->input().keyboard().platform_scancode(), 38u);

    EXPECT_EQ(key.active_modifiers(), static_cast<std::uint32_t>(remotewm::input::ModShift));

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
    ASSERT_TRUE(
        waitFor([&] { return f.backend->remoteWindows()->byId(id).value("pixelSource").toString() == "crop"; }));
    EXPECT_EQ(f.backend->remoteWindows()->byId(id).value("surfaceId").toString(), "surface:" + hex(f.surf));
    // The session ends: its per-window rings (never listed in Session.surfaces) go with it.
    v1::StateEvent end = f.sessionEvent([](v1::Session&) {});
    end.mutable_session_changed()->set_removed(true);
    f.core.event(end);
    ASSERT_TRUE(waitFor([&] { return f.backend->openSurfaceCount() == 0; }));
}

TEST(CoreBackendHost, SelectsOnlyGrantedViewsWithoutCreatingALoginProfile) {
    Fixture f;
    auto* relay = f.core.relays.add_relays();
    relay->set_id(f.ep);
    relay->set_name("Studio");
    relay->set_address("studio.lan:47810");
    relay->add_scopes("seamless");
    f.start();
    f.backend->refreshCompanions();
    ASSERT_TRUE(waitFor([&] { return f.backend->companions().size() == 1; }));
    QVariantMap spec{{"name", "Studio"}, {"protocol", "Host"}, {"companionId", hex(f.ep)}, {"hostView", "both"}};
    EXPECT_TRUE(f.backend->addEndpoint(spec).isEmpty());
    spec["hostView"] = "desktop";
    EXPECT_TRUE(f.backend->addEndpoint(spec).isEmpty());
    spec["hostView"] = "apps";
    const auto req = f.backend->addEndpoint(spec);
    ASSERT_FALSE(req.isEmpty());
    f.backend->submitSecret(req, {});
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kUpsertEndpoint) != nullptr; }));
    const auto& endpoint = f.core.last(v1::ClientToCore::kUpsertEndpoint)->upsert_endpoint().endpoint();
    EXPECT_EQ(endpoint.companion_id(), f.ep);
    EXPECT_EQ(endpoint.profiles_size(), 0);
    ASSERT_EQ(endpoint.tags_size(), 2);
    EXPECT_EQ(endpoint.tags(0), "remotewm:view=apps");
    EXPECT_EQ(endpoint.tags(1), "remotewm:clipboard");
}

TEST(CoreBackendClipboard, HistoryIsMetadataOnlyAndCopiesTheSelectedOffer) {
    Fixture f;
    f.start();
    v1::StateEvent event;
    auto* offer = event.mutable_clipboard_offer();
    offer->set_origin_endpoint_id(f.ep);
    offer->set_offer_id(std::string(16, 'a'));
    offer->add_formats()->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
    offer->set_sensitive(true);
    f.core.event(event);
    offer->set_sensitive(false);
    offer->set_offer_id(std::string(16, 'b'));
    f.core.event(event);
    offer->set_offer_id(std::string(16, 'c'));
    f.core.event(event);
    ASSERT_TRUE(waitFor([&] { return f.backend->clipboardHistory().size() >= 2; }));
    const auto history = f.backend->clipboardHistory();
    ASSERT_EQ(history.size(), 2);
    EXPECT_EQ(f.core.last(v1::ClientToCore::kClipboardRequest), nullptr);
    EXPECT_FALSE(f.backend->invokeCommand("clipboard.copy_to_local", {{"offer", "unknown"}}));
    const auto id = history.last().toMap().value("id");
    ASSERT_TRUE(f.backend->invokeCommand("clipboard.copy_to_local", {{"offer", id}}));
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kClipboardRequest); }));
    EXPECT_EQ(f.core.last(v1::ClientToCore::kClipboardRequest)->clipboard_request().offer_id(), std::string(16, 'b'));
    EXPECT_TRUE(f.backend->invokeCommand("clipboard.clear"));
    EXPECT_TRUE(waitFor([&] { return f.backend->clipboardHistory().isEmpty(); }));
}

TEST(CoreBackendClipboard, RichOffersStayLazyAndCopyOpaqueBytesOnlyOnRequest) {
    Fixture f;
    f.start();
    auto* cb = QGuiApplication::clipboard();
    for (const auto format : {v1::CLIPBOARD_FORMAT_IMAGE_PNG, v1::CLIPBOARD_FORMAT_HTML}) {
        v1::StateEvent event;
        auto* offer = event.mutable_clipboard_offer();
        offer->set_origin_endpoint_id(f.ep);
        offer->set_offer_id(std::string(16, static_cast<char>(format)));
        offer->add_formats()->set_format(format);
        const auto before = f.backend->clipboardHistory().size();
        f.core.event(event);
        ASSERT_TRUE(waitFor([&] { return f.backend->clipboardHistory().size() > before; }));
        const auto id = f.backend->clipboardHistory().first().toMap().value("id");
        const bool png = format == v1::CLIPBOARD_FORMAT_IMAGE_PNG;
        f.core.clipboardForController = png ? std::string("raw\0bytes", 9) : "<b>Test</b>";
        ASSERT_TRUE(f.backend->invokeCommand("clipboard.copy_to_local", {{"offer", id}}));
        ASSERT_TRUE(waitFor([&] {
            return cb->mimeData() && cb->mimeData()->data(png ? "image/png" : "text/html") ==
                                         QByteArray::fromStdString(f.core.clipboardForController);
        }));
        EXPECT_EQ(f.core.last(v1::ClientToCore::kClipboardRequest)->clipboard_request().format(), format);
    }
}

TEST(CoreBackendClipboard, LocalPngIsSentOnlyByExplicitPasteToCurrentSession) {
    Fixture f;
    f.core.snapshot.mutable_status()->mutable_focus()->set_session_id(f.sess);
    f.start();
    auto* mime = new QMimeData;
    const auto pixels = QByteArray("test\0PNG", 8);
    mime->setData("image/png", pixels);
    QGuiApplication::clipboard()->setMimeData(mime);
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kClipboardOffer); }));
    const auto offer = f.core.last(v1::ClientToCore::kClipboardOffer)->clipboard_offer();
    ASSERT_EQ(offer.formats_size(), 1);
    EXPECT_EQ(offer.formats(0).format(), v1::CLIPBOARD_FORMAT_IMAGE_PNG);
    EXPECT_EQ(f.core.last(v1::ClientToCore::kClipboardData), nullptr);
    ASSERT_TRUE(f.backend->invokeCommand("clipboard.paste"));
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kClipboardData); }));
    const auto& data = f.core.last(v1::ClientToCore::kClipboardData)->clipboard_data();
    EXPECT_EQ(data.offer_id(), offer.offer_id());
    EXPECT_EQ(data.paste_session_id(), f.sess);
    EXPECT_EQ(data.data(), pixels.toStdString());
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
    f.backend->enrolCompanion(
        {{"name", "c"}, {"address", "127.0.0.1:47810"}, {"scopes", QStringList{"health", "projection"}}},
        "ONE-TIME-CODE");
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kRelayEnrol) != nullptr; }));
    const auto& en = f.core.last(v1::ClientToCore::kRelayEnrol)->relay_enrol();
    EXPECT_EQ(en.code().secret(), "ONE-TIME-CODE");
    EXPECT_TRUE(en.code().sensitive());
    EXPECT_EQ(en.scopes_size(), 2);
    for (const QVariant& v : f.backend->enrolState().values())
        EXPECT_FALSE(v.toString().contains("ONE-TIME-CODE"));
}

// remotewm-core activates a workspace with the focus at none; the shell must not put it back on its own.
TEST(CoreBackendFocus, WorkspaceActivationLeavesFocusAtNone) {
    struct NoAutoFocus : FakeBackend {
        bool focusOnActivate() const override { return false; }
    } b;
    b.add("a", 1);
    b.add("b", 2);
    ShellSettings settings;
    WorkspaceController ws(&b, &settings);
    ws.setInitialTopology(*remotewm::layout::standardTopology("ultrawide-only"));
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
    one.layout.id = remotewm::WorkspaceId::generate();
    one.layout.name = "one";
    two.layout = layout;
    two.layout.id = remotewm::WorkspaceId::generate();
    two.layout.name = "two";
    b.setLayouts({one, two}, remotewm::shell::idString(one.layout.id));
    spin(40);
    EXPECT_EQ(ws.focusedTileId(), QString());
    EXPECT_TRUE(ws.focusSlot(1));
    b.setLayouts({one, two}, remotewm::shell::idString(two.layout.id));
    spin(40);
    EXPECT_EQ(ws.focusedTileId(), QString());
    b.setLayouts({one, two}, remotewm::shell::idString(one.layout.id));
    spin(40);
    EXPECT_EQ(ws.focusedTileId(), QString()) << "the focus remembered for a workspace must not come back on activation";
}

namespace {
namespace L = remotewm::layout;
const L::DebounceConfig kFastDebounce{std::chrono::milliseconds(20), std::chrono::milliseconds(200)};

QRectF tileRect(WorkspaceController& ws, const QString& endpointId) {
    for (const QVariantMap& t : ws.tiles()->rows())
        if (t.value("endpointId").toString() == endpointId)
            return QRectF(t.value("x").toDouble(), t.value("y").toDouble(), t.value("w").toDouble(),
                          t.value("h").toDouble());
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
        ASSERT_TRUE(
            waitFor([&] { return core.workspaces.size() == 1 && !core.active.empty() && !ws->layoutIsAutomatic(); }));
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
    ASSERT_TRUE(
        waitFor([&] { return r.core.variants() == 1 && r.f.backend->activeWorkspaceId() == hex(r.variant()); }));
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
        return r.core.workspaces[variant].tiles_size() == 1 &&
               r.core.workspaces[variant].tiles(0).fit_mode() != stored.tiles(0).fit_mode();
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
// REMOTEWM_SHELL_SHOT_DIR=<dir> also writes core-projection-reattach.png / core-projection-confirm.png there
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
    remotewm::layout::Topology one = *remotewm::layout::standardTopology("ultrawide-only");
    ASSERT_TRUE(windows.start(one)) << windows.lastError().toStdString();
    spin(150);
    QQuickWindow* window = windows.windowForDisplay(0);
    ASSERT_TRUE(window);
    ASSERT_EQ(workspace.tiles()->count(), 2);
    const QString shots = qEnvironmentVariable("REMOTEWM_SHELL_SHOT_DIR");
    // Visual tree (delegates are not QObject children of the window's content item).
    const std::function<QQuickItem*(QQuickItem*, const QString&)> find = [&](QQuickItem* root,
                                                                             const QString& name) -> QQuickItem* {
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
    if (!shots.isEmpty()) {
        EXPECT_TRUE(windows.grabAll().save(shots + "/core-projection-reattach.png"));
    }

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
        const quint32 scancode = remotewm::shell::nativeScancodeForUsage(remotewm::shell::qtKeyToUsage(k));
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
    if (!shots.isEmpty()) {
        EXPECT_TRUE(windows.grabAll().save(shots + "/core-projection-confirm.png"));
    }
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

// ---------------- desktop mode (ADR 0010) ----------------

namespace {
// Plays the desktop-mode half of remotewm-core: a placement / desktop-state store, an app catalogue in two pages,
// window icons, presence and host statistics.
struct DesktopScript {
    FakeCore& core;
    std::map<std::string, v1::WindowPlacement> placements;
    std::map<std::string, std::string> states;
    std::vector<v1::AppInfo> apps;
    std::map<quint64, v1::GetWindowIconResponse> icons;
    std::vector<v1::EndpointPresence> presence;
    v1::ClientIdentity identity;
    bool launchFails = false;
    v1::ErrorCode appsError = v1::ERROR_CODE_OK;  // answer ListApps with this error (agentless endpoints)
    int iconRequests = 0, appRequests = 0;

    explicit DesktopScript(FakeCore& c) : core(c) {
        identity.set_id("11111111-2222-4333-8444-555555555555");
        identity.set_name("laptop");
        identity.set_color("#0072b2");
        *core.snapshot.mutable_status()->mutable_client() = identity;
        core.script = [this](const v1::ClientToCore& m, std::vector<v1::StateEvent>*) { handle(m); };
    }
    // FakeCore answers everything it does not know with `ok`; requests handled here are answered here and the
    // generic answer is suppressed by clearing the request id of the copy FakeCore looks at.
    void handle(const v1::ClientToCore& m) {
        v1::CoreToClient out;
        auto* r = out.mutable_response();
        r->set_request_id(m.request_id());
        if (m.has_list_window_placements()) {
            for (const auto& [id, p] : placements)
                *r->mutable_list_window_placements()->add_placements() = p;
        } else if (m.has_put_window_placement()) {
            auto p = m.put_window_placement().placement();
            for (auto it = placements.begin(); it != placements.end();) {
                const auto& o = it->second;
                if (o.endpoint_id() == p.endpoint_id() && o.app_key() == p.app_key() &&
                    o.title_key() == p.title_key() && o.ordinal() == p.ordinal() && o.topology() == p.topology()) {
                    if (p.id().empty())
                        p.set_id(o.id());
                    it = placements.erase(it);
                } else
                    ++it;
            }
            if (p.id().empty())
                p.set_id(uuidBytes("placement-" + std::to_string(placements.size()) + p.app_key()));
            p.set_last_used_unix_ms(1700000000000 + static_cast<qint64>(placements.size()));
            placements[p.id()] = p;
            *r->mutable_put_window_placement()->mutable_placement() = p;
        } else if (m.has_delete_window_placement()) {
            r->mutable_delete_window_placement()->set_deleted(
                static_cast<quint32>(placements.erase(m.delete_window_placement().id())));
        } else if (m.has_get_desktop_state()) {
            for (const auto& [t, j] : states) {
                auto* e = r->mutable_get_desktop_state()->add_all();
                e->set_topology_fingerprint(t);
                e->set_json(j);
            }
        } else if (m.has_put_desktop_state()) {
            states[m.put_desktop_state().topology_fingerprint()] = m.put_desktop_state().json();
            r->mutable_ok();
        } else if (m.has_list_presence()) {
            for (const auto& p : presence)
                *r->mutable_list_presence()->add_endpoints() = p;
        } else if (m.has_get_client_identity()) {
            *r->mutable_client_identity()->mutable_identity() = identity;
        } else if (m.has_list_apps() && appsError != v1::ERROR_CODE_OK) {
            ++appRequests;
            r->mutable_error()->set_code(appsError);
            r->mutable_error()->set_message("the endpoint has no connected seamless agent");
        } else if (m.has_list_apps()) {
            ++appRequests;
            auto* la = r->mutable_list_apps();
            la->set_endpoint_id(m.list_apps().endpoint_id());
            la->set_total(static_cast<quint32>(apps.size()));
            const quint32 from = m.list_apps().offset();
            const quint32 to = std::min<quint32>(from + 2, static_cast<quint32>(apps.size()));  // two per page
            for (quint32 i = from; i < to; ++i)
                *la->add_apps() = apps[i];
            la->set_next_offset(to < apps.size() ? to : 0);
        } else if (m.has_launch_app()) {
            if (launchFails) {
                r->mutable_error()->set_code(v1::ERROR_CODE_NOT_FOUND);
                r->mutable_error()->set_message("the endpoint has no application with that id");
            } else
                r->mutable_ok();
        } else if (m.has_get_window_icon()) {
            ++iconRequests;
            auto it = icons.find(m.get_window_icon().window_id());
            auto* gi = r->mutable_get_window_icon();
            if (it != icons.end())
                *gi = it->second;
            gi->set_session_id(m.get_window_icon().session_id());
            gi->set_window_id(m.get_window_icon().window_id());
        } else {
            return;  // FakeCore's own answer
        }
        (void)core.conn->send(out);
        const_cast<v1::ClientToCore&>(m).set_request_id(0);
    }
    static v1::GetWindowIconResponse solidIcon(quint32 serial, unsigned char b, unsigned char g, unsigned char r,
                                               unsigned char a) {
        v1::GetWindowIconResponse icon;
        icon.set_serial(serial);
        icon.set_width(2);
        icon.set_height(2);
        icon.set_format("argb32");
        std::string px;
        for (int i = 0; i < 4; ++i) {
            px.push_back(static_cast<char>(b));
            px.push_back(static_cast<char>(g));
            px.push_back(static_cast<char>(r));
            px.push_back(static_cast<char>(a));
        }
        icon.set_data(px);
        return icon;
    }
};

QImage imageOfDataUrl(const QString& url) {
    const QString prefix = QStringLiteral("data:image/png;base64,");
    if (!url.startsWith(prefix))
        return {};
    QImage img;
    img.loadFromData(QByteArray::fromBase64(url.mid(prefix.size()).toLatin1()), "PNG");
    return img;
}

v1::StateEvent windowEvent(const std::string& session, quint64 id, const std::function<void(v1::RemoteWindow&)>& edit,
                           bool added = false) {
    v1::StateEvent ev;
    auto* w = added ? ev.mutable_window_added()->mutable_window() : ev.mutable_window_changed()->mutable_window();
    w->set_window_id(id);
    w->set_session_id(session);
    w->set_title("Mozilla Firefox");
    w->set_app_id("firefox");
    w->mutable_rect()->set_x(10);
    w->mutable_rect()->set_y(20);
    w->mutable_rect()->set_width(800);
    w->mutable_rect()->set_height(600);
    w->set_state_flags(v1::WINDOW_STATE_FLAG_VISIBLE);
    edit(*w);
    return ev;
}
}  // namespace

TEST(CoreBackendDesktop, WindowRowsCarryV3MetadataFocusOwnerHostColourAndIcons) {
    Fixture f;
    DesktopScript desk(f.core);
    desk.icons[7] = DesktopScript::solidIcon(17, 0x10, 0x20, 0xF0, 0xFF);  // B,G,R,A = a red-ish pixel
    f.start();
    EXPECT_TRUE(f.core.subscribe.host_stats());
    EXPECT_EQ(f.backend->clientIdentity().value("name").toString(), QString("laptop"));
    EXPECT_EQ(f.backend->clientIdentity().value("color").toString(), QString("#0072b2"));
    EXPECT_EQ(f.backend->clientIdentity().value("id").toString(), QString("11111111-2222-4333-8444-555555555555"));

    QStringList iconSignals;
    QObject::connect(f.backend.get(), &ShellBackend::windowIconChanged, f.backend.get(),
                     [&](const QString& id) { iconSignals.push_back(id); });
    auto desktopRing = ring(1280, 800);  // the windows are crops of the desktop surface
    f.core.surface(f.surf, f.sess, desktopRing, 1);
    f.core.event(windowEvent(f.sess, 5, [](v1::RemoteWindow& w) { w.set_title("parent"); }, true));
    f.core.event(windowEvent(
        f.sess, 7,
        [](v1::RemoteWindow& w) {
            w.set_wm_class("firefox");
            w.set_wm_instance("Navigator");
            w.set_role("browser");
            w.set_transient_for(5);
            w.set_modal(true);
            w.set_urgent(true);
            w.set_maximised(true);
            w.set_min_width(120);
            w.set_min_height(80);
            w.set_max_width(4000);
            w.set_max_height(3000);
            w.set_inc_width(8);
            w.set_inc_height(16);
            w.set_base_width(19);
            w.set_base_height(4);
            w.set_icon_serial(17);
            w.set_desktop_file("firefox.desktop");
            w.set_focus_client_id("aaaaaaaa-0000-4000-8000-000000000001");
            w.set_focus_client_name("desktop");
            w.set_focus_client_color("#D55E00");
            w.set_focused_by_other(true);
            w.set_state_flags(v1::WINDOW_STATE_FLAG_VISIBLE | v1::WINDOW_STATE_FLAG_FOCUSED);
        },
        true));
    const QString id = hex(f.sess) + ":7";
    ASSERT_TRUE(waitFor([&] { return f.backend->remoteWindows()->count() == 2; }));
    const QVariantMap row = f.backend->remoteWindows()->byId(id);
    EXPECT_EQ(row.value("wmClass").toString(), QString("firefox"));
    EXPECT_EQ(row.value("instance").toString(), QString("Navigator"));
    EXPECT_EQ(row.value("role").toString(), QString("browser"));
    EXPECT_EQ(row.value("transientFor").toString(), hex(f.sess) + ":5");
    EXPECT_TRUE(row.value("modal").toBool());
    EXPECT_TRUE(row.value("urgent").toBool());
    EXPECT_TRUE(row.value("maximised").toBool());
    EXPECT_FALSE(row.value("fullscreen").toBool());
    EXPECT_EQ(row.value("minW").toInt(), 120);
    EXPECT_EQ(row.value("minH").toInt(), 80);
    EXPECT_EQ(row.value("maxW").toInt(), 4000);
    EXPECT_EQ(row.value("maxH").toInt(), 3000);
    EXPECT_EQ(row.value("incW").toInt(), 8);
    EXPECT_EQ(row.value("incH").toInt(), 16);
    EXPECT_EQ(row.value("baseW").toInt(), 19);
    EXPECT_EQ(row.value("baseH").toInt(), 4);
    EXPECT_EQ(row.value("iconSerial").toInt(), 17);
    EXPECT_EQ(row.value("desktopFile").toString(), QString("firefox.desktop"));
    EXPECT_EQ(row.value("focusClientId").toString(), QString("aaaaaaaa-0000-4000-8000-000000000001"));
    EXPECT_EQ(row.value("focusClientName").toString(), QString("desktop"));
    EXPECT_EQ(row.value("focusClientColor").toString(), QString("#D55E00"));
    EXPECT_TRUE(row.value("focusedByOther").toBool());
    EXPECT_TRUE(row.value("remoteFocused").toBool());
    EXPECT_EQ(row.value("hostColor").toString(), QString("#4FC3F7"));
    EXPECT_EQ(row.value("endpointName").toString(), QString("linux-a"));
    // A window without v3 metadata: inert defaults.
    const QVariantMap plain = f.backend->remoteWindows()->byId(hex(f.sess) + ":5");
    EXPECT_EQ(plain.value("transientFor").toString(), QString());
    EXPECT_FALSE(plain.value("focusedByOther").toBool());
    EXPECT_EQ(plain.value("iconSerial").toInt(), 0);
    EXPECT_EQ(f.backend->windowIconUrl(hex(f.sess) + ":5"), QString());

    // The icon is fetched once per serial and offered as a PNG data URL.
    ASSERT_TRUE(waitFor([&] { return !f.backend->windowIconUrl(id).isEmpty(); }));
    EXPECT_EQ(iconSignals, QStringList{id});
    QImage img = imageOfDataUrl(f.backend->windowIconUrl(id));
    ASSERT_FALSE(img.isNull());
    EXPECT_EQ(img.size(), QSize(2, 2));
    EXPECT_EQ(img.pixelColor(1, 1), QColor(0xF0, 0x20, 0x10, 0xFF));
    f.core.event(windowEvent(f.sess, 7, [](v1::RemoteWindow& w) {
        w.set_icon_serial(17);
        w.set_title("same icon, new title");
    }));
    ASSERT_TRUE(waitFor(
        [&] { return f.backend->remoteWindows()->byId(id).value("title").toString() == "same icon, new title"; }));
    spin(50);
    EXPECT_EQ(desk.iconRequests, 1) << "cached by serial";
    // A new serial: fetched again, the URL changes.
    desk.icons[7] = DesktopScript::solidIcon(18, 0xF0, 0x20, 0x10, 0x80);
    const QString before = f.backend->windowIconUrl(id);
    f.core.event(windowEvent(f.sess, 7, [](v1::RemoteWindow& w) { w.set_icon_serial(18); }));
    ASSERT_TRUE(waitFor([&] { return f.backend->windowIconUrl(id) != before; }));
    EXPECT_EQ(desk.iconRequests, 2);
    EXPECT_EQ(imageOfDataUrl(f.backend->windowIconUrl(id)).pixelColor(0, 0), QColor(0x10, 0x20, 0xF0, 0x80));
    // The icon goes away with its serial, and with the window.
    f.core.event(windowEvent(f.sess, 7, [](v1::RemoteWindow& w) { w.set_icon_serial(0); }));
    ASSERT_TRUE(waitFor([&] { return f.backend->windowIconUrl(id).isEmpty(); }));
    EXPECT_EQ(iconSignals.size(), 3);

    // A garbage colour from another client never reaches the chrome.
    f.core.event(windowEvent(f.sess, 7, [](v1::RemoteWindow& w) {
        w.set_focus_client_id("x");
        w.set_focus_client_color("red; background:url(x)");
        w.set_focused_by_other(true);
    }));
    ASSERT_TRUE(waitFor([&] { return f.backend->remoteWindows()->byId(id).value("focusClientId").toString() == "x"; }));
    EXPECT_EQ(f.backend->remoteWindows()->byId(id).value("focusClientColor").toString(), QString());

    // "shared" is a role of its own (protocol v3: every controller injects) and is not view-only.
    v1::StateEvent ee;
    *ee.mutable_endpoint_changed()->mutable_endpoint() = f.core.snapshot.endpoints(0);
    ee.mutable_endpoint_changed()->mutable_endpoint()->mutable_status()->set_seamless_detail(
        "remotewm-seamless-agent/0.4 (verified, direct); input=shared: every attached controller may inject (protocol "
        "v3)");
    f.core.event(ee);
    ASSERT_TRUE(
        waitFor([&] { return f.backend->remoteWindows()->byId(id).value("inputRole").toString() == "shared"; }));
    EXPECT_FALSE(f.backend->remoteWindows()->byId(id).value("viewOnly").toBool());
    EXPECT_EQ(f.row(f.ep).value("seamlessInput").toString(), QString("shared"));
}

TEST(CoreBackendDesktop, SizeCommandsAreDesktopModeAndMinimiseIsLocalOnlyInDesktopMode) {
    Fixture f;
    DesktopScript desk(f.core);
    f.start();
    f.backend->setSeamlessActive(true);
    f.core.event(windowEvent(f.sess, 7, [](v1::RemoteWindow&) {}, true));
    const std::string wsurf = uuidBytes("wsurf-desktop");
    auto wring = ring(800, 600);
    f.core.surface(wsurf, f.sess, wring, 1, true, 7);
    const QString id = hex(f.sess) + ":7";
    ASSERT_TRUE(
        waitFor([&] { return f.backend->remoteWindows()->byId(id).value("pixelSource").toString() == "surface"; }));
    const auto lastCommand = [&] { return f.core.last(v1::ClientToCore::kWindowCommand)->window_command().command(); };
    const auto commands = [&] {
        return f.core.count([](const v1::ClientToCore& m) { return m.has_window_command(); });
    };

    // Shared state: maximise with this client's work area, resize (size only), restore, fullscreen.
    f.backend->windowSizeCommand(id, "maximise", QSize(2560, 1380));
    ASSERT_TRUE(waitFor([&] { return commands() == 1; }));
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_MAXIMIZE);
    EXPECT_TRUE(lastCommand().desktop_mode());
    EXPECT_EQ(lastCommand().window_id(), 7u);
    EXPECT_EQ(lastCommand().session_id(), f.sess);
    EXPECT_EQ(lastCommand().rect().width(), 2560u);
    EXPECT_EQ(lastCommand().rect().height(), 1380u);
    f.backend->windowSizeCommand(id, "resize", QSize(1024, 768));
    ASSERT_TRUE(waitFor([&] { return commands() == 2; }));
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_RESIZE);
    EXPECT_TRUE(lastCommand().desktop_mode());
    EXPECT_EQ(lastCommand().rect().width(), 1024u);
    EXPECT_EQ(lastCommand().rect().height(), 768u);
    EXPECT_EQ(lastCommand().rect().x(), 0);
    EXPECT_EQ(lastCommand().rect().y(), 0);
    f.backend->windowSizeCommand(id, "restore");
    ASSERT_TRUE(waitFor([&] { return commands() == 3; }));
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_RESTORE);
    f.backend->windowSizeCommand(id, "fullscreen");
    ASSERT_TRUE(waitFor([&] { return commands() == 4; }));
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_FULLSCREEN);
    f.backend->windowSizeCommand(id, "unfullscreen");
    ASSERT_TRUE(waitFor([&] { return commands() == 5; }));
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_UNFULLSCREEN);
    // Nothing that is not a shared-size action goes out through this call, and a resize needs a size.
    f.backend->windowSizeCommand(id, "move", QSize(10, 10));
    f.backend->windowSizeCommand(id, "minimise");
    f.backend->windowSizeCommand(id, "resize");
    f.backend->windowSizeCommand("nonsense", "maximise");
    spin(60);
    EXPECT_EQ(commands(), 5);

    // Seamless mode (the default): minimise acts on the endpoint, exactly as before.
    f.backend->windowCommand(id, "minimise");
    ASSERT_TRUE(waitFor([&] { return commands() == 6; }));
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_MINIMIZE);
    EXPECT_FALSE(lastCommand().desktop_mode());

    // Desktop mode: the same call is marked local (core pauses the stream, the endpoint is not touched), and
    // showing the window again reports a visible tier even though nothing else changed.
    f.backend->setDesktopMode(true);
    f.backend->windowCommand(id, "minimise");
    ASSERT_TRUE(waitFor([&] { return commands() == 7; }));
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_MINIMIZE);
    EXPECT_TRUE(lastCommand().desktop_mode());
    const int visibilityBefore =
        f.core.count([](const v1::ClientToCore& m) { return m.has_report_window_visibility(); });
    f.backend->reportWindowVisibility(id, "visible");
    ASSERT_TRUE(waitFor([&] {
        return f.core.count([](const v1::ClientToCore& m) { return m.has_report_window_visibility(); }) ==
               visibilityBefore + 1;
    }));
    EXPECT_EQ(f.core.last(v1::ClientToCore::kReportWindowVisibility)->report_window_visibility().visibility(),
              v1::VISIBILITY_TIER_VISIBLE);
    f.backend->windowCommand(id, "moveResize", QRect(5, 6, 640, 480));
    ASSERT_TRUE(waitFor([&] { return commands() == 8; }));
    EXPECT_TRUE(lastCommand().desktop_mode()) << "core drops the position of a desktop-mode move_resize";
}

TEST(CoreBackendDesktop, PlacementsAndDesktopStateAreCachedLoadedOnceAndFollowCore) {
    Fixture f;
    DesktopScript desk(f.core);
    v1::WindowPlacement stored;
    stored.set_id(uuidBytes("stored"));
    stored.set_endpoint_id(f.ep);
    stored.set_app_key("xterm");
    stored.set_title_key("shell");
    stored.set_ordinal(1);
    stored.set_topology("topo-desk");
    stored.set_display_id("DP-1");
    stored.set_x(100);
    stored.set_y(200);
    stored.set_width(640);
    stored.set_height(480);
    stored.set_desktop(2);
    stored.set_snap("left");
    stored.set_maximised(true);
    stored.set_last_used_unix_ms(1700000000123);
    desk.placements[stored.id()] = stored;
    desk.states["topo-desk"] = R"({"desktops":4,"pinned":["firefox.desktop"],"taskbar":{"position":"bottom"}})";
    desk.states["topo-broken"] = "[1,2]";  // not an object: ignored
    f.start();
    int placementSignals = 0;
    QStringList stateSignals;
    QObject::connect(f.backend.get(), &ShellBackend::windowPlacementsChanged, f.backend.get(),
                     [&] { ++placementSignals; });
    QObject::connect(f.backend.get(), &CoreBackend::desktopStateChanged, f.backend.get(),
                     [&](const QString& t) { stateSignals.push_back(t); });
    ASSERT_TRUE(waitFor([&] { return f.backend->desktopStoreLoaded(); }));
    ASSERT_TRUE(waitFor([&] { return f.backend->windowPlacements("topo-desk").size() == 1; }));
    const QVariantMap row = f.backend->windowPlacements("topo-desk").front().toMap();
    EXPECT_EQ(row.value("id").toString(), hex(stored.id()));
    EXPECT_EQ(row.value("endpointId").toString(), hex(f.ep));
    EXPECT_EQ(row.value("appKey").toString(), QString("xterm"));
    EXPECT_EQ(row.value("titleKey").toString(), QString("shell"));
    EXPECT_EQ(row.value("ordinal").toInt(), 1);
    EXPECT_EQ(row.value("topology").toString(), QString("topo-desk"));
    EXPECT_EQ(row.value("displayId").toString(), QString("DP-1"));
    EXPECT_EQ(row.value("x").toInt(), 100);
    EXPECT_EQ(row.value("y").toInt(), 200);
    EXPECT_EQ(row.value("w").toInt(), 640);
    EXPECT_EQ(row.value("h").toInt(), 480);
    EXPECT_EQ(row.value("desktop").toInt(), 2);
    EXPECT_EQ(row.value("snap").toString(), QString("left"));
    EXPECT_FALSE(row.value("minimised").toBool());
    EXPECT_TRUE(row.value("maximised").toBool());
    EXPECT_EQ(row.value("lastUsedMs").toLongLong(), 1700000000123);
    EXPECT_TRUE(f.backend->windowPlacements("topo-laptop").isEmpty());
    EXPECT_EQ(f.backend->windowPlacements("").size(), 1);
    EXPECT_EQ(f.backend->desktopState("topo-desk").value("desktops").toInt(), 4);
    EXPECT_EQ(f.backend->desktopState("topo-desk").value("pinned").toStringList(), QStringList{"firefox.desktop"});
    EXPECT_EQ(f.backend->desktopState("topo-desk").value("taskbar").toMap().value("position").toString(),
              QString("bottom"));
    EXPECT_TRUE(f.backend->desktopState("topo-broken").isEmpty());
    EXPECT_TRUE(f.backend->desktopState("unknown").isEmpty());

    // Saving answers from the cache at once and reaches core; the same natural key replaces the row.
    QVariantMap p{{"endpointId", hex(f.ep)},
                  {"appKey", "firefox"},
                  {"titleKey", "browser"},
                  {"ordinal", 0},
                  {"topology", "topo-laptop"},
                  {"displayId", "eDP-1"},
                  {"x", 30},
                  {"y", 40},
                  {"w", 1200},
                  {"h", 700},
                  {"desktop", 1},
                  {"snap", ""},
                  {"minimised", true},
                  {"maximised", false}};
    f.backend->saveWindowPlacement(p);
    ASSERT_EQ(f.backend->windowPlacements("topo-laptop").size(), 1) << "visible before core answered";
    ASSERT_TRUE(waitFor([&] { return desk.placements.size() == 2; }));
    // The provisional row adopts the id core gave it.
    ASSERT_TRUE(waitFor([&] {
        return remotewm::Uuid::parse(
                   f.backend->windowPlacements("topo-laptop").front().toMap().value("id").toString().toStdString())
            .has_value();
    }));
    const QString newId = f.backend->windowPlacements("topo-laptop").front().toMap().value("id").toString();
    EXPECT_EQ(remotewm::Uuid::parse(newId.toStdString()).has_value(), true) << newId.toStdString();
    const auto* put = f.core.last(v1::ClientToCore::kPutWindowPlacement);
    ASSERT_TRUE(put);
    EXPECT_EQ(put->put_window_placement().placement().app_key(), "firefox");
    EXPECT_EQ(put->put_window_placement().placement().width(), 1200u);
    EXPECT_TRUE(put->put_window_placement().placement().minimised());
    EXPECT_EQ(put->put_window_placement().placement().topology(), "topo-laptop");
    p["x"] = 99;
    f.backend->saveWindowPlacement(p);
    EXPECT_EQ(f.backend->windowPlacements("topo-laptop").size(), 1);
    EXPECT_EQ(f.backend->windowPlacements("topo-laptop").front().toMap().value("x").toInt(), 99);
    ASSERT_TRUE(waitFor([&] {
        return desk.placements.size() == 2 &&
               desk.placements.begin()->second.x() + std::next(desk.placements.begin())->second.x() == 199;
    }));
    // Incomplete rows never leave the shell.
    const int puts = f.core.count([](const v1::ClientToCore& m) { return m.has_put_window_placement(); });
    f.backend->saveWindowPlacement({{"endpointId", hex(f.ep)}, {"appKey", ""}, {"topology", "t"}});
    f.backend->saveWindowPlacement(
        {{"endpointId", hex(uuidBytes("no such endpoint"))}, {"appKey", "a"}, {"topology", "t"}});
    f.backend->saveWindowPlacement({{"endpointId", hex(f.ep)}, {"appKey", "a"}, {"topology", ""}});
    spin(60);
    EXPECT_EQ(f.core.count([](const v1::ClientToCore& m) { return m.has_put_window_placement(); }), puts);

    f.backend->deleteWindowPlacement(newId);
    EXPECT_TRUE(f.backend->windowPlacements("topo-laptop").isEmpty());
    ASSERT_TRUE(waitFor([&] { return desk.placements.size() == 1; }));

    // Another client of the same core (the CLI) changed the history: the cache is reloaded.
    desk.placements.clear();
    const int before = placementSignals;
    v1::StateEvent changed;
    changed.mutable_window_placements_changed();
    f.core.event(changed);
    ASSERT_TRUE(waitFor([&] { return f.backend->windowPlacements("").isEmpty(); }));
    EXPECT_GT(placementSignals, before);

    // Desktop state: one JSON document per topology, written through.
    f.backend->saveDesktopState("topo-laptop", {{"desktops", 2}, {"pinned", QStringList{"xterm.desktop"}}});
    EXPECT_EQ(f.backend->desktopState("topo-laptop").value("desktops").toInt(), 2);
    ASSERT_TRUE(waitFor([&] { return desk.states.count("topo-laptop") == 1; }));
    const QJsonObject sent = QJsonDocument::fromJson(QByteArray::fromStdString(desk.states["topo-laptop"])).object();
    EXPECT_EQ(sent.value("desktops").toInt(), 2);
    EXPECT_EQ(sent.value("pinned").toArray().at(0).toString(), QString("xterm.desktop"));
    EXPECT_EQ(stateSignals, QStringList{"topo-laptop"});  // (the initial load was announced before this test listened)
    f.backend->saveDesktopState("", {{"x", 1}});
    spin(40);
    EXPECT_EQ(desk.states.count(""), 0u);
}

TEST(CoreBackendDesktop, HostStatsPresenceAppsAndLaunch) {
    Fixture f;
    f.core.snapshot.mutable_endpoints(0)->set_os_family(v1::OS_FAMILY_LINUX);
    DesktopScript desk(f.core);
    v1::EndpointPresence initial;
    initial.set_endpoint_id(f.ep);
    auto* self = initial.add_clients();
    self->set_id(desk.identity.id());
    self->set_name("laptop");
    self->set_color("#0072b2");
    self->set_input(true);
    self->set_self(true);
    desk.presence.push_back(initial);
    for (const char* name : {"Firefox", "Terminal", "Files"}) {
        v1::AppInfo a;
        a.set_id(QString::fromLatin1(name).toLower().toStdString() + ".desktop");
        a.set_name(name);
        a.set_generic_name(std::string("Generic ") + name);
        a.set_comment("comment");
        a.add_categories("Utility");
        desk.apps.push_back(a);
    }
    {  // one icon as raw argb32, one as a PNG file, one broken
        const auto argb = DesktopScript::solidIcon(1, 0x00, 0xFF, 0x00, 0xFF);
        desk.apps[0].set_icon(argb.data());
        desk.apps[0].set_icon_format("argb32");
        desk.apps[0].set_icon_width(2);
        desk.apps[0].set_icon_height(2);
        QImage img(3, 3, QImage::Format_ARGB32);
        img.fill(QColor(1, 2, 3));
        QByteArray png;
        QBuffer buf(&png);
        buf.open(QIODevice::WriteOnly);
        img.save(&buf, "PNG");
        desk.apps[1].set_icon(png.toStdString());
        desk.apps[1].set_icon_format("png");
        desk.apps[1].set_icon_width(3);
        desk.apps[1].set_icon_height(3);
        desk.apps[2].set_icon("definitely not a png");
        desk.apps[2].set_icon_format("png");
    }
    f.start();
    // Presence: the listing at start, then events.
    ASSERT_TRUE(waitFor([&] { return f.backend->presence(hex(f.ep)).size() == 1; }));
    EXPECT_TRUE(f.backend->presence(hex(f.ep)).front().toMap().value("self").toBool());
    QStringList presenceSignals;
    QObject::connect(f.backend.get(), &ShellBackend::presenceChanged, f.backend.get(),
                     [&](const QString& e) { presenceSignals.push_back(e); });
    v1::StateEvent pc;
    *pc.mutable_presence_changed()->mutable_presence() = initial;
    auto* other = pc.mutable_presence_changed()->mutable_presence()->add_clients();
    other->set_id("bbbbbbbb-0000-4000-8000-000000000002");
    other->set_name("home-desktop");
    other->set_color("not-a-colour");
    other->set_input(true);
    f.core.event(pc);
    ASSERT_TRUE(waitFor([&] { return f.backend->presence(hex(f.ep)).size() == 2; }));
    EXPECT_EQ(presenceSignals, QStringList{hex(f.ep)});
    const QVariantMap them = f.backend->presence(hex(f.ep)).at(1).toMap();
    EXPECT_EQ(them.value("name").toString(), QString("home-desktop"));
    EXPECT_EQ(them.value("id").toString(), QString("bbbbbbbb-0000-4000-8000-000000000002"));
    EXPECT_FALSE(them.value("self").toBool());
    EXPECT_TRUE(them.value("input").toBool());
    EXPECT_EQ(them.value("color").toString(), QString("#7C89A6")) << "an invalid colour falls back to neutral chrome";
    EXPECT_TRUE(f.backend->presence(hex(uuidBytes("other endpoint"))).isEmpty());

    // Host statistics: only endpoints with a v3 agent are rows.
    int statSignals = 0;
    QObject::connect(f.backend.get(), &ShellBackend::hostStatsChanged, f.backend.get(), [&] { ++statSignals; });
    EXPECT_TRUE(f.backend->hostStats().isEmpty());
    v1::StateEvent hs;
    auto* h = hs.mutable_host_stats_changed()->mutable_host();
    h->set_endpoint_id(f.ep);
    h->set_session_id(f.sess);
    h->set_agent_protocol(2);
    f.core.event(hs);
    ASSERT_TRUE(waitFor([&] { return statSignals == 1; }));
    EXPECT_TRUE(f.backend->hostStats().isEmpty()) << "a v2 agent has no host status";
    h->set_agent_protocol(3);
    h->set_online(true);
    h->set_can_launch(true);
    h->set_hostname("linux-a.lan");
    h->set_load1(0.42);
    h->set_load5(0.30);
    h->set_load15(0.25);
    h->set_cpus(16);
    h->set_cpu_percent(7.5);
    h->set_mem_total(34359738368ull);
    h->set_mem_available(17179869184ull);
    h->set_swap_total(8589934592ull);
    h->set_swap_free(8589934592ull);
    h->set_uptime_s(86400);
    h->set_windows(12);
    h->set_sampled_unix_ms(1700000000000);
    f.core.event(hs);
    ASSERT_TRUE(waitFor([&] { return f.backend->hostStats().size() == 1; }));
    const QVariantMap stats = f.backend->hostStats().front().toMap();
    EXPECT_EQ(stats.value("endpointId").toString(), hex(f.ep));
    EXPECT_EQ(stats.value("endpointName").toString(), QString("linux-a"));
    EXPECT_EQ(stats.value("hostColor").toString(), QString("#4FC3F7"));
    EXPECT_EQ(stats.value("hostname").toString(), QString("linux-a.lan"));
    EXPECT_DOUBLE_EQ(stats.value("load1").toDouble(), 0.42);
    EXPECT_DOUBLE_EQ(stats.value("load5").toDouble(), 0.30);
    EXPECT_DOUBLE_EQ(stats.value("load15").toDouble(), 0.25);
    EXPECT_EQ(stats.value("cpus").toInt(), 16);
    EXPECT_DOUBLE_EQ(stats.value("cpuPct").toDouble(), 7.5);
    EXPECT_DOUBLE_EQ(stats.value("memTotal").toDouble(), 34359738368.0);
    EXPECT_DOUBLE_EQ(stats.value("memAvailable").toDouble(), 17179869184.0);
    EXPECT_DOUBLE_EQ(stats.value("swapTotal").toDouble(), 8589934592.0);
    EXPECT_DOUBLE_EQ(stats.value("swapFree").toDouble(), 8589934592.0);
    EXPECT_EQ(stats.value("uptimeS").toLongLong(), 86400);
    EXPECT_EQ(stats.value("windows").toInt(), 12);
    EXPECT_TRUE(stats.value("online").toBool());
    EXPECT_TRUE(stats.value("canLaunch").toBool());
    // The agent went away.
    h->Clear();
    h->set_endpoint_id(f.ep);
    f.core.event(hs);
    ASSERT_TRUE(waitFor([&] { return f.backend->hostStats().isEmpty(); }));

    // The catalogue arrives in pages and is published once, complete.
    QStringList appSignals;
    QObject::connect(f.backend.get(), &ShellBackend::appsChanged, f.backend.get(),
                     [&](const QString& e) { appSignals.push_back(e); });
    EXPECT_TRUE(f.backend->apps(hex(f.ep)).isEmpty());
    f.backend->requestApps(hex(f.ep));
    f.backend->requestApps(hex(f.ep));  // one listing at a time
    ASSERT_TRUE(waitFor([&] { return appSignals.size() == 1; }));
    EXPECT_EQ(desk.appRequests, 2) << "two pages of one listing";
    const QVariantList apps = f.backend->apps(hex(f.ep));
    ASSERT_EQ(apps.size(), 3);
    const QVariantMap firefox = apps.at(0).toMap();
    EXPECT_EQ(firefox.value("id").toString(), QString("firefox.desktop"));
    EXPECT_EQ(firefox.value("name").toString(), QString("Firefox"));
    EXPECT_EQ(firefox.value("generic").toString(), QString("Generic Firefox"));
    EXPECT_EQ(firefox.value("comment").toString(), QString("comment"));
    EXPECT_EQ(firefox.value("categories").toStringList(), QStringList{"Utility"});
    EXPECT_EQ(imageOfDataUrl(firefox.value("iconUrl").toString()).pixelColor(0, 0), QColor(0, 0xFF, 0));
    EXPECT_EQ(imageOfDataUrl(apps.at(1).toMap().value("iconUrl").toString()).size(), QSize(3, 3));
    EXPECT_EQ(apps.at(2).toMap().value("iconUrl").toString(), QString()) << "a broken icon is dropped, the entry stays";
    const auto* first = f.core.last(v1::ClientToCore::kListApps);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->list_apps().offset(), 2u);
    f.backend->requestApps(hex(uuidBytes("unknown endpoint")));
    spin(40);
    EXPECT_EQ(desk.appRequests, 2);

    // Launch by id; a failure is a notification, never silence.
    QStringList notes;
    QObject::connect(
        f.backend.get(), &ShellBackend::notification, f.backend.get(),
        [&](const QString&, const QString& title, const QString& body) { notes.push_back(title + "|" + body); });
    f.backend->launchApp(hex(f.ep), "firefox.desktop");
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kLaunchApp) != nullptr; }));
    EXPECT_EQ(f.core.last(v1::ClientToCore::kLaunchApp)->launch_app().app_id(), "firefox.desktop");
    EXPECT_EQ(f.core.last(v1::ClientToCore::kLaunchApp)->launch_app().endpoint_id(), f.ep);
    EXPECT_EQ(f.core.last(v1::ClientToCore::kLaunchApp)->launch_app().appearance(), v1::LaunchAppRequest::DEFAULT);
    for (bool light : {true, false}) {
        f.backend->setLaunchLightTheme(light);
        f.backend->launchApp(hex(f.ep), "firefox.desktop");
        ASSERT_TRUE(waitFor([&] {
            return f.core.last(v1::ClientToCore::kLaunchApp)->launch_app().appearance() ==
                   (light ? v1::LaunchAppRequest::LIGHT : v1::LaunchAppRequest::DARK);
        }));
    }
    spin(60);
    EXPECT_TRUE(notes.isEmpty());
    desk.launchFails = true;
    f.backend->launchApp(hex(f.ep), "nope.desktop");
    ASSERT_TRUE(waitFor([&] { return notes.size() == 1; }));
    EXPECT_TRUE(notes.front().contains("nope.desktop")) << notes.front().toStdString();
    EXPECT_TRUE(notes.front().contains("no application with that id")) << notes.front().toStdString();
}

// Linux VM finding 5: an endpoint that cannot list applications (agentless: no seamless agent) is shown as such in
// the start menu (host reason); asking for its catalogue at start must not raise a toast per endpoint. Other
// failures still do.
TEST(CoreBackendDesktop, AnUnavailableCatalogueIsNotAToastButOtherFailuresAre) {
    Fixture f;
    DesktopScript desk(f.core);
    f.start();
    QStringList notes, appSignals;
    QObject::connect(
        f.backend.get(), &ShellBackend::notification, f.backend.get(),
        [&](const QString&, const QString& title, const QString& body) { notes.push_back(title + "|" + body); });
    QObject::connect(f.backend.get(), &ShellBackend::appsChanged, f.backend.get(),
                     [&](const QString& e) { appSignals.push_back(e); });
    for (const auto code : {v1::ERROR_CODE_UNAVAILABLE, v1::ERROR_CODE_UNSUPPORTED}) {
        desk.appsError = code;
        const qsizetype before = appSignals.size();
        f.backend->requestApps(hex(f.ep));
        ASSERT_TRUE(waitFor([&] { return appSignals.size() == before + 1; }));
        spin(30);
        EXPECT_TRUE(notes.isEmpty()) << notes.join(";").toStdString();
        EXPECT_TRUE(f.backend->apps(hex(f.ep)).isEmpty());
    }
    desk.appsError = v1::ERROR_CODE_INTERNAL;
    f.backend->requestApps(hex(f.ep));
    ASSERT_TRUE(waitFor([&] { return notes.size() == 1; }));
    EXPECT_TRUE(notes.front().startsWith("Applications|")) << notes.front().toStdString();
}

// ADR 0011 tier 1 without a desktop session: a window has nothing to be cropped from until its own surface exists.
// It is not shown before (no black crop); a minimised one keeps its task bar row.
TEST(CoreBackendSeamless, AWindowWithoutAnyPixelSourceAppearsWithItsOwnSurface) {
    Fixture f;
    f.core.snapshot.mutable_sessions(0)->clear_surfaces();  // agent-only session: no desktop surface
    f.start();
    f.core.event(f.sessionEvent([](v1::Session& s) {
        s.clear_surfaces();
        s.set_seamless_mode("pending");
        s.set_seamless_source("agent");
        s.set_freshness("live");
    }));
    f.core.event(windowEvent(f.sess, 7, [](v1::RemoteWindow&) {}, true));
    f.core.event(
        windowEvent(f.sess, 8, [](v1::RemoteWindow& w) { w.set_state_flags(v1::WINDOW_STATE_FLAG_MINIMIZED); }, true));
    const QString id = hex(f.sess) + ":7";
    ASSERT_TRUE(waitFor([&] { return f.backend->remoteWindows()->count() == 1; }));
    spin(30);
    EXPECT_TRUE(f.backend->remoteWindows()->byId(id).isEmpty()) << "no surface of its own and no desktop: hidden";
    EXPECT_FALSE(f.backend->remoteWindows()->byId(hex(f.sess) + ":8").isEmpty()) << "minimised: still listed";
    auto wring = ring(800, 600);
    f.core.surface(uuidBytes("wsurf7"), f.sess, wring, 1, true, 7);
    ASSERT_TRUE(
        waitFor([&] { return f.backend->remoteWindows()->byId(id).value("pixelSource").toString() == "surface"; }));
    EXPECT_EQ(f.backend->remoteWindows()->count(), 2);
    // No desktop ring: the tile has nothing to show ("none"), the windows' own surfaces are live.
    EXPECT_EQ(f.row(f.ep).value("freshness").toString(), QString("none"));
    EXPECT_EQ(f.row(f.ep).value("windowFreshness").toString(), QString("live"));
}
