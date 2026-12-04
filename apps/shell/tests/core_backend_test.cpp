// CoreBackend against a scripted stand-in for rws-core (a real rws::ipc::Server on a private socket): ring
// descriptors, surface replacement and removal, projections as rows, per-window surfaces and window-targeted
// input, freshness / audio honesty, the clipboard confirmation and the local clipboard bridge.
#include <gtest/gtest.h>

#include <QClipboard>
#include <QDir>
#include <QGuiApplication>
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
#include "rws/render/frame_source_registry.h"
#include "shell_settings.h"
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
    rws::input::KeyEvent ke;
    ke.usage = rws::input::key::A;
    ke.pressed = true;
    ke.unicode = U'A';  // Shift held: the agent is told the symbol, and the release names the same keysym
    f.backend->sendKey(session, ke, 7);
    ASSERT_TRUE(waitFor([&] { return f.core.last(v1::ClientToCore::kInput)->input().has_keyboard(); }));
    const auto key = f.core.last(v1::ClientToCore::kInput)->input().keyboard();
    EXPECT_EQ(key.window_id(), 7u);
    EXPECT_EQ(key.keysym(), static_cast<std::uint32_t>('A'));
    EXPECT_GE(key.monotonic_time_ns(), t0);
    ke.pressed = false;
    ke.unicode = 0;  // Qt gives a release no text, and Shift may be up by now
    f.backend->sendKey(session, ke, 7);
    ASSERT_TRUE(waitFor([&] { return !f.core.last(v1::ClientToCore::kInput)->input().keyboard().pressed(); }));
    EXPECT_EQ(f.core.last(v1::ClientToCore::kInput)->input().keyboard().keysym(), static_cast<std::uint32_t>('A'));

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
