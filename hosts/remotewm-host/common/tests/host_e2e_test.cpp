// remotewm-host portable core end to end: a controller enrols with the host's companion server (one-time code, mTLS
// pins), opens an authenticated tunnel to the seamless agent, and speaks protocol v3 through the real
// seamless::AgentClient to the AgentEngine running on the FakeBackend. Also the companion-side refusals.
#include <gtest/gtest.h>

#include <chrono>
#include <deque>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

#include "fake_backend.h"
#include "remotewm/companion_client/client.h"
#include "remotewm/host/companion_host.h"
#include "remotewm/host/engine.h"
#include "remotewm/seamless/agent_client.h"
#include "state.h"

using namespace std::chrono_literals;
using namespace remotewm;
using namespace remotewm::host;
using namespace remotewm::seamless;
namespace cc = remotewm::companion_client;

namespace {

std::int64_t unixMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// Keeps the latest pixels of every streamed window.
class Sink : public IWindowFrameSink {
public:
    WindowBuffer resize(RemoteWindowId window, std::uint32_t w, std::uint32_t h, std::uint32_t generation, const WindowFrameFormat&) override {
        std::lock_guard lock(m);
        auto& b = bufs[window];
        b.w = w;
        b.h = h;
        b.generation = generation;
        b.px.assign(static_cast<std::size_t>(w) * h * 4, std::byte{0});
        return {b.px.data(), static_cast<std::size_t>(w) * 4, b.px.size()};
    }
    void damage(RemoteWindowId, const Rect&) override {}
    void frameComplete(RemoteWindowId window) override {
        std::lock_guard lock(m);
        ++bufs[window].frames;
    }
    void cursorChanged(const CursorImage& c) override {
        std::lock_guard lock(m);
        cursorSerial = c.serial;
    }
    std::uint32_t pixel(RemoteWindowId window, std::uint32_t x, std::uint32_t y) {
        std::lock_guard lock(m);
        auto& b = bufs[window];
        if (x >= b.w || y >= b.h) return 0;
        std::uint32_t v;
        std::memcpy(&v, b.px.data() + (static_cast<std::size_t>(y) * b.w + x) * 4, 4);
        return v;
    }
    std::uint64_t frames(RemoteWindowId window) {
        std::lock_guard lock(m);
        return bufs[window].frames;
    }
    struct Buf {
        std::uint32_t w = 0, h = 0, generation = 0;
        std::uint64_t frames = 0;
        std::vector<std::byte> px;
    };
    std::mutex m;
    std::map<RemoteWindowId, Buf> bufs;
    std::uint32_t cursorSerial = 0;
};

template <typename Pred>
bool eventually(Pred&& pred, std::chrono::milliseconds timeout = 5s) {
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < until) {
        if (pred()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

class HostE2E : public ::testing::Test {
protected:
    void SetUp() override {
        dir = std::filesystem::temp_directory_path() / ("remotewm-host-test-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
        std::filesystem::remove_all(dir);
        RemoteWindow editor;
        editor.id = 101;
        editor.pid = 501;
        editor.title = "Editor";
        editor.appId = editor.wmClass = "notepad";
        editor.rect = {100, 100, 400, 300};
        editor.frame = {8, 8, 31, 8};
        editor.state.focused = true;
        editor.iconSerial = 5;
        fake.putWindow(editor, 0xff112233);
        RemoteWindow term;
        term.id = 102;
        term.title = "Terminal";
        term.rect = {600, 200, 300, 200};
        term.frame = {8, 8, 31, 8};
        term.hints.min = {100, 80};
        fake.putWindow(term, 0xff445566);

        if (withFiles)
            fake.fileRoot = (dir / "incoming").string();
        EngineOptions eo;
        eo.maxControllers = maxControllers;
        engine = std::make_unique<AgentEngine>(fake, eo);
        engineThread = std::thread([this] { engine->run(); });

        store = std::make_unique<companion::StateStore>(dir / "host", hostScopeImplemented);
        ASSERT_TRUE(store->init("test-host"));
        HostServerConfig cfg;
        cfg.name = "test-host";
        cfg.listenAddress = "127.0.0.1";
        cfg.port = 0;
        server = std::make_unique<HostCompanionServer>(cfg, *store, [this](SocketHandle s, const std::string& name) {
            engine->addController(s, name);
            return true;
        });
        auto p = server->start();
        ASSERT_TRUE(p) << p.error().message;
        port = *p;
    }
    void TearDown() override {
        clients.clear();
        tunnels.clear();
        server->stop();
        engine->stop();
        engineThread.join();
        std::filesystem::remove_all(dir);
    }

    // Enrols a new controller with `scopes` and returns its pinned client.
    cc::Client enrol(const std::string& name, std::vector<int> scopes = {1, 12}) {
        auto cs = std::make_unique<cc::CompanionStore>(dir / ("ctl-" + name));
        EXPECT_TRUE(cs->open(name));
        auto code = store->createEnrolmentCode(scopes, 600s, unixMs());
        EXPECT_TRUE(code);
        auto rec = cs->enrolAndStore(*code, cc::CompanionAddress{"127.0.0.1", port});
        EXPECT_TRUE(rec) << (rec ? "" : rec.error().message);
        auto c = cs->clientFor(rec->companionId);
        EXPECT_TRUE(c);
        stores.push_back(std::move(cs));
        return std::move(*c);
    }
    // A v3 AgentClient through a fresh tunnel.
    AgentClient& connect(const std::string& name, const std::string& id, Sink* sink) {
        auto client = enrol(name);
        cc::TunnelOptions to;
        to.acceptTimeout = 10s;
        auto t = client.openTunnel(cc::TunnelTarget::seamlessAgent(), std::move(to));
        EXPECT_TRUE(t) << (t ? "" : t.error().message);
        AgentClientOptions o;
        o.reconnect = false;
        o.client = ClientIdentity{id, name, "#3366cc"};
        auto ac = std::make_unique<AgentClient>(AgentEndpoint::tcp((*t)->localPort()), SessionId::generate(), EndpointId::generate(), o);
        if (sink) ac->setFrameSink(sink);
        EXPECT_TRUE(ac->start());
        tunnels.push_back(std::move(*t));
        clients.push_back(std::move(ac));
        AgentClient& ref = *clients.back();
        EXPECT_TRUE(eventually([&] { return ref.state() == AgentConnectionState::Connected && ref.protocolVersion() == ((withFiles || fake.caps.desktopChannel) ? 4 : 3); }));
        return ref;
    }
    std::optional<RemoteWindow> window(AgentClient& c, RemoteWindowId id) {
        for (const auto& t : c.windows())
            if (t.window.id == id) return t.window;
        return std::nullopt;
    }
    // Waits for the completion of request `req` and returns its error ("" = ok).
    std::string result(AgentClient& c, std::uint64_t req, std::chrono::milliseconds timeout = 5s) {
        const auto until = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < until) {
            c.waitForEvents(50);
            for (auto& ev : c.drainEvents()) {
                if (auto* rc = std::get_if<RequestCompleted>(&ev); rc && rc->result.req == req)
                    return rc->result.ok ? "" : rc->result.error;
                if (auto* al = std::get_if<AppsListed>(&ev)) lastApps = al->apps;
                if (auto* ic = std::get_if<WindowIconReceived>(&ev)) lastIcon = ic->icon;
            }
        }
        return "timeout";
    }

    static inline int counter = 0;
    std::size_t maxControllers = 4;
    std::filesystem::path dir;
    bool withFiles = false;
    test::FakeBackend fake;
    std::unique_ptr<AgentEngine> engine;
    std::thread engineThread;
    std::unique_ptr<companion::StateStore> store;
    std::unique_ptr<HostCompanionServer> server;
    std::uint16_t port = 0;
    std::vector<std::unique_ptr<cc::CompanionStore>> stores;
    std::vector<std::unique_ptr<cc::Tunnel>> tunnels;
    // Frame sinks outlive the clients that call them (members are destroyed in reverse order): a client's thread
    // still reports closed windows to its sink while it shuts down.
    std::deque<Sink> sinks;
    std::vector<std::unique_ptr<AgentClient>> clients;
    std::vector<AppEntry> lastApps;
    std::optional<WindowIcon> lastIcon;
};

TEST_F(HostE2E, NoAudioOrFilesByDefault) {
    auto& c = connect("laptop", "laptop-1", &sinks.emplace_back());
    EXPECT_EQ(c.protocolVersion(), 3);
    EXPECT_FALSE(c.capabilities().desktopChannel);
    EXPECT_FALSE(c.capabilities().processPlaybackOnly);
    EXPECT_FALSE(c.sendDesktop({DesktopPacket::Subscribe, DesktopPacket::sound, {}, {}}));
}

class AppSoundSession : public HostE2E {
public:
    AppSoundSession() {
        fake.caps.desktopChannel = fake.caps.processPlayback = fake.caps.processPlaybackOnly = true;
    }
};

TEST_F(AppSoundSession, AppSoundWithoutFileSharingRequiresPermissionAndAnExplicitSource) {
    using P = DesktopPacket;
    auto& sink = sinks.emplace_back();
    auto& c = connect("laptop", "laptop-1", &sink);
    ASSERT_TRUE(eventually([&] { return c.capabilities().processPlaybackOnly; }));
    EXPECT_FALSE(c.capabilities().transfer);
    EXPECT_EQ(c.protocolVersion(), 4);
    fake.playOnce = fake.appOnce = true;
    auto received = [&](P::Kind kind, unsigned flags) {
        return eventually([&] {
            bool found = false;
            for (const auto& e : c.drainEvents()) {
                if (auto p = std::get_if<P>(&e)) {
                    if (p->kind == P::Playback) { EXPECT_EQ(p->data, std::string(480, 'p')); }
                    if (p->kind == kind && p->flags == flags) found = true;
                }
            }
            return found;
        });
    };
    ASSERT_TRUE(c.sendDesktop({P::Subscribe, P::sound, {}, {}}));
    ASSERT_TRUE(received(P::Permissions, 0));
    fake.sharing = P::sound;
    ASSERT_TRUE(received(P::Permissions, P::sound));
    EXPECT_TRUE(fake.appOnce.load());
    ASSERT_TRUE(c.sendDesktop({P::SelectPlayback, 0, {}, "101"}));
    ASSERT_TRUE(received(P::Playback, 0));
    ASSERT_TRUE(c.sendDesktop({P::SelectPlayback, 0, {}, "0"}));
    ASSERT_TRUE(received(P::PlaybackSelected, 1));
    EXPECT_TRUE(fake.playOnce.load());
    ASSERT_TRUE(c.sendDesktop({P::SelectPlayback, 0, {}, "102"}));  // no PID
    ASSERT_TRUE(received(P::PlaybackSelected, 0));
    fake.sharing = 0;
    ASSERT_TRUE(received(P::Permissions, 0));
    ASSERT_TRUE(c.sendDesktop({P::SelectPlayback, 0, {}, "101"}));
    ASSERT_TRUE(received(P::PlaybackSelected, 0));
    EXPECT_TRUE(fake.playOnce.load());
}

class FileSession : public HostE2E {
public:
    FileSession() { withFiles = true; fake.caps.desktopChannel = fake.caps.processPlayback = fake.caps.microphoneSink = fake.caps.webLinks = true; }
};

TEST_F(FileSession, DesktopChannelIsOptInAndClipboardReadsAreBoundToAnOffer) {
    using P = DesktopPacket;
    auto& sink = sinks.emplace_back();
    auto& c = connect("laptop", "laptop-1", &sink);
    ASSERT_TRUE(eventually([&] { return c.capabilities().desktopChannel; }));
    std::deque<P> packets;
    auto wait = [&](P::Kind kind) -> std::optional<P> {
        std::optional<P> result;
        eventually([&] {
            for (const auto& e : c.drainEvents())
                if (auto p = std::get_if<P>(&e)) packets.push_back(*p);
            auto it = std::find_if(packets.begin(), packets.end(), [&](const auto& p) { return p.kind == kind; });
            if (it == packets.end()) return false;
            result = *it;
            packets.erase(it);
            return true;
        });
        return result;
    };
    ASSERT_TRUE(c.sendDesktop({P::Subscribe, 3, {}, {}}));
    auto denied = wait(P::Permissions);
    ASSERT_TRUE(denied);
    EXPECT_EQ(denied->flags, 0);
    const std::string id(16, 'x');
    ASSERT_TRUE(c.sendDesktop({P::Write, P::Text, id, "pasted"}));
    ASSERT_TRUE(wait(P::Refused));
    ASSERT_TRUE(c.capabilities().webLinks);
    const P link{P::OpenWebLink, 0, {}, "https://example.org/"};
    ASSERT_TRUE(c.sendDesktop({P::Subscribe, 15, {}, {}}));
    ASSERT_TRUE(wait(P::Permissions));
    ASSERT_TRUE(c.sendDesktop(link));
    auto linkDenied = wait(P::WebLinkResult);
    ASSERT_TRUE(linkDenied);
    EXPECT_FALSE(linkDenied->flags);
    EXPECT_EQ(fake.linksOpened.load(), 0u);
    fake.sharing = P::webLinks;
    ASSERT_TRUE(wait(P::Permissions));
    ASSERT_TRUE(c.sendDesktop(link));
    auto opened = wait(P::WebLinkResult);
    ASSERT_TRUE(opened);
    EXPECT_TRUE(opened->flags);
    EXPECT_EQ(fake.linksOpened.load(), 1u);
    ASSERT_TRUE(c.capabilities().microphoneSink);
    const P mic{P::Microphone, 0, {}, std::string(640, 'm')};
    ASSERT_TRUE(c.sendDesktop(mic));
    ASSERT_TRUE(c.sendDesktop({P::Subscribe, 7, {}, {}}));
    ASSERT_TRUE(wait(P::Permissions));
    EXPECT_EQ(fake.microphoneBytes.load(), 0u);
    fake.sharing = P::microphone;
    ASSERT_TRUE(wait(P::Permissions));
    ASSERT_TRUE(c.sendDesktop(mic));
    ASSERT_TRUE(eventually([&] { return fake.microphoneBytes.load() == 640; }));
    EXPECT_EQ(fake.revision.load(), 1u);
    fake.sharing = 3;
    auto granted = wait(P::Permissions);
    ASSERT_TRUE(granted);
    EXPECT_EQ(granted->flags, 3);
    fake.playOnce = true;
    auto audio = wait(P::Playback);
    ASSERT_TRUE(audio);
    EXPECT_EQ(audio->data.size(), 1920u);
    ASSERT_TRUE(c.capabilities().processPlayback);
    ASSERT_TRUE(c.sendDesktop({P::SelectPlayback, 0, {}, "101"}));
    auto selected = wait(P::PlaybackSelected);
    ASSERT_TRUE(selected && selected->flags);
    fake.playOnce = fake.appOnce = true;
    auto isolated = wait(P::Playback);
    ASSERT_TRUE(isolated);
    EXPECT_EQ(isolated->data, std::string(480, 'p'));
    EXPECT_TRUE(fake.playOnce.load());
    ASSERT_TRUE(c.sendDesktop({P::SelectPlayback, 0, {}, "999999"}));
    auto refused = wait(P::PlaybackSelected);
    ASSERT_TRUE(refused && !refused->flags);
    ASSERT_TRUE(c.sendDesktop({P::SelectPlayback, 0, {}, "0"}));
    ASSERT_TRUE(wait(P::PlaybackSelected));
    ASSERT_TRUE(wait(P::Playback));
    EXPECT_TRUE(packets.empty());  // clipboard present before sharing was never offered
    ++fake.revision;
    auto offer = wait(P::Offer);
    ASSERT_TRUE(offer);
    ASSERT_TRUE(c.sendDesktop({P::Subscribe, P::clipboard, {}, {}}));  // audio focus moved elsewhere
    auto muted = wait(P::Permissions);
    ASSERT_TRUE(muted);
    EXPECT_EQ(muted->flags, P::clipboard);
    ASSERT_TRUE(c.sendDesktop({P::Read, P::Text, offer->token, {}}));
    auto data = wait(P::Data);
    ASSERT_TRUE(data);
    EXPECT_EQ(data->data, "copied");
    ++fake.revision;
    ASSERT_TRUE(c.sendDesktop({P::Read, P::Text, offer->token, {}}));
    ASSERT_TRUE(wait(P::Refused));
    ASSERT_TRUE(c.sendDesktop({P::Write, P::Text, id, "pasted"}));
    ASSERT_TRUE(wait(P::Written));
    fake.sharing = 0;
    ASSERT_TRUE(wait(P::Permissions));
}

TEST_F(FileSession, TransfersBothWaysOnOneAuthenticatedTunnel) {
    auto& sink = sinks.emplace_back();
    auto& c = connect("laptop", "laptop-1", &sink);
    ASSERT_TRUE(eventually([&] { return c.protocolVersion() == 4 && c.capabilities().transfer; }));
    const std::string contents(675301, 'z');  // multiple chunks
    const std::vector<std::string> paths{(dir / "original.txt").string()};
    std::ofstream(paths.front()) << contents;
    auto m = transfer::buildManifest(paths);
    ASSERT_TRUE(m);
    auto fd = transfer::FdFileSource::openAll(*m);
    ASSERT_TRUE(fd);
    auto id = c.offerFiles(m->manifest, *fd, true);
    ASSERT_TRUE(id);
    auto drop = c.drop(101, {12, 16}, *id);
    ASSERT_TRUE(drop);
    ASSERT_EQ(result(c, *drop), "");
    // A controller cannot request a source without actually dragging from a managed window.
    auto empty = c.dragOut(101, {2, 2}, 1);
    ASSERT_TRUE(empty);
    ASSERT_EQ(result(c, *empty), "no_drag");
    ASSERT_TRUE(c.sendPointer(101, {PointerInput::Action::ButtonDown, 2, 2, 1}));
    auto drag = c.dragOut(101, {2, 2}, 1);
    ASSERT_TRUE(drag);
    transfer::TransferId out;
    ASSERT_TRUE(eventually([&] {
        for (const auto& event : c.drainEvents())
            if (auto* src = std::get_if<DragSourceReady>(&event))
                out = *transfer::TransferId::parse(src->source.transfer);
        return !out.isNull();
    }));
    auto root = transfer::StagingRoot::open((dir / "returned").string());
    ASSERT_TRUE(root);
    ASSERT_TRUE(c.pullTransfer(out, *root));
    std::string staged;
    ASSERT_TRUE(eventually([&] {
        for (const auto& event : c.drainEvents())
            if (auto* done = std::get_if<TransferFinished>(&event); done && done->id == out && done->ok)
                staged = done->stagedPath;
        return !staged.empty();
    }));
    std::ifstream copy(std::filesystem::path(staged) / "original.txt");
    std::string data;
    copy >> data;
    EXPECT_EQ(data.size(), contents.size());
    EXPECT_TRUE(data == contents);
    EXPECT_TRUE(c.endDragOut(out, true));
    EXPECT_TRUE(c.capabilities().perWindowNegotiated);
}

TEST_F(HostE2E, WindowListMetadataAndFramesThroughAnAuthenticatedTunnel) {
    Sink& sink = sinks.emplace_back();
    AgentClient& c = connect("laptop", "laptop-1", &sink);
    ASSERT_TRUE(eventually([&] { return c.windows().size() == 2; }));
    auto ed = window(c, 101);
    ASSERT_TRUE(ed);
    EXPECT_EQ(ed->title, "Editor");
    EXPECT_EQ(ed->wmClass, "notepad");
    EXPECT_EQ(ed->rect, (Rect{100, 100, 400, 300}));
    EXPECT_TRUE(ed->state.focused);
    EXPECT_EQ(ed->iconSerial, 5u);
    const auto caps = c.capabilities();
    EXPECT_TRUE(caps.inputInjection);
    EXPECT_TRUE(caps.multiInput);
    // Every window starts with a keyframe of its real pixels.
    ASSERT_TRUE(eventually([&] { return sink.frames(101) > 0 && sink.frames(102) > 0; }));
    EXPECT_EQ(sink.pixel(101, 10, 10), 0xff112233u);
    EXPECT_EQ(sink.pixel(102, 299, 199), 0xff445566u);
    EXPECT_EQ(c.capabilities().mode, SeamlessMode::PerWindowCapture);
    // A change is found by tile comparison and delivered as a delta of the latest pixels.
    fake.paint(101, Rect{200, 150, 10, 10}, 0xffabcdef);
    ASSERT_TRUE(eventually([&] { return sink.pixel(101, 205, 155) == 0xffabcdefu; }));
    EXPECT_EQ(sink.pixel(101, 10, 10), 0xff112233u);
    EXPECT_TRUE(eventually([&] { return sink.cursorSerial == 7; }));
    // Window list changes arrive as diffs.
    fake.removeWindow(102);
    EXPECT_TRUE(eventually([&] { return !window(c, 102); }));
    // The local user is told who is connected (enrolled controller name).
    EXPECT_EQ(fake.awareness(), std::vector<std::string>{"laptop"});
}

TEST_F(HostE2E, ActionsMaximiseResizeIconsAppsLaunchStats) {
    AgentClient& c = connect("laptop", "laptop-1", nullptr);
    ASSERT_TRUE(eventually([&] { return window(c, 102).has_value(); }));
    // Native maximise when the client's work area is at least the endpoint's.
    auto r = c.maximise(102, Size{2560, 1400});
    ASSERT_TRUE(r);
    EXPECT_EQ(result(c, *r), "");
    EXPECT_TRUE(fake.called("maximise 102"));
    EXPECT_TRUE(eventually([&] { auto w = window(c, 102); return w && w->state.maximised; }));
    r = c.restore(102);
    EXPECT_EQ(result(c, *r), "");
    EXPECT_TRUE(eventually([&] { auto w = window(c, 102); return w && !w->state.maximised && w->rect.w == 300; }));
    // A smaller client work area: the engine emulates maximise at that size and reports it maximised.
    r = c.maximise(102, Size{1000, 700});
    EXPECT_EQ(result(c, *r), "");
    EXPECT_TRUE(eventually([&] { auto w = window(c, 102); return w && w->state.maximised && w->rect.w == 1000 && w->rect.h == 700; }));
    r = c.restore(102);
    EXPECT_EQ(result(c, *r), "");
    EXPECT_TRUE(eventually([&] { auto w = window(c, 102); return w && !w->state.maximised && w->rect.w == 300 && w->rect.h == 200; }));
    // Resize honours the size hints.
    r = c.resize(102, Size{50, 50});
    EXPECT_EQ(result(c, *r), "");
    EXPECT_TRUE(eventually([&] { auto w = window(c, 102); return w && w->rect.w == 100 && w->rect.h == 80; }));
    // Icons.
    r = c.requestIcon(101);
    EXPECT_EQ(result(c, *r), "");
    ASSERT_TRUE(lastIcon);
    EXPECT_EQ(lastIcon->width, 16);
    r = c.requestIcon(102);
    EXPECT_EQ(result(c, *r), "no_icon");
    // The catalogue is paged and joined again by the client.
    r = c.listApps();
    EXPECT_EQ(result(c, *r), "");
    EXPECT_EQ(lastApps.size(), 300u);
    EXPECT_EQ(lastApps[299].id, "app-299.desktop");
    // Launch by id only.
    r = c.launchApp("app-3.desktop");
    EXPECT_EQ(result(c, *r), "");
    EXPECT_TRUE(eventually([&] { for (auto& t : c.windows()) if (t.window.desktopFile == "app-3.desktop") return true; return false; }));
    r = c.launchApp("nothing.desktop");
    EXPECT_EQ(result(c, *r), "unknown_app");
    // Stats.
    ASSERT_TRUE(c.subscribeStats(1000));
    EXPECT_TRUE(eventually([&] { return c.hostStats().has_value(); }));
    EXPECT_EQ(c.hostStats()->hostname, "fakehost");
    EXPECT_NEAR(c.hostStats()->cpuPercent, 25.0, 0.01);
    // Close is polite and reported.
    r = c.close(101);
    EXPECT_EQ(result(c, *r), "");
    EXPECT_TRUE(eventually([&] { return !window(c, 101); }));
}

TEST_F(HostE2E, TwoControllersPresenceFocusAttributionAndInputArbitration) {
    AgentClient& a = connect("laptop", "laptop-1", nullptr);
    AgentClient& b = connect("desktop", "desktop-2", nullptr);
    ASSERT_TRUE(eventually([&] { return a.presence().size() == 2 && b.presence().size() == 2; }));
    EXPECT_EQ(fake.awareness(), (std::vector<std::string>{"laptop", "desktop"}));
    ASSERT_TRUE(eventually([&] { return window(a, 102).has_value() && window(b, 102).has_value(); }));
    // b clicks into the terminal: it gets the focus, attributed to b, seen by both.
    ASSERT_TRUE(b.sendPointer(102, PointerInput{PointerInput::Action::ButtonDown, 5, 5, 1}));
    EXPECT_TRUE(eventually([&] { return a.focusOwner().id == 102 && a.focusOwner().client == "desktop-2"; }));
    EXPECT_TRUE(eventually([&] { auto w = window(a, 102); return w && w->focusClient == "desktop-2"; }));
    // While b holds the button, a's pointer move is refused ...
    auto mv = a.sendPointer(102, PointerInput{PointerInput::Action::Move, 7, 7});
    ASSERT_TRUE(mv);
    // (moves are unacknowledged; the refused one never reaches the desktop)
    std::this_thread::sleep_for(300ms);
    EXPECT_TRUE(fake.called("pointer 102 1 5,5"));
    EXPECT_FALSE(fake.called("pointer 102 0 7,7"));
    // ... and a's key press first releases what b holds.
    auto k = a.sendKey(102, KeyInput{0x61, true});
    ASSERT_TRUE(k);
    EXPECT_TRUE(eventually([&] { return fake.called("releaseButtons") && fake.called("key 102 97 down"); }));
    EXPECT_TRUE(eventually([&] { return b.focusOwner().client == "laptop-1"; }));
    // A focus request is attributed too.
    auto f = b.focus(101);
    ASSERT_TRUE(f);
    EXPECT_EQ(result(b, *f), "");
    EXPECT_TRUE(eventually([&] { return a.focusOwner().id == 101 && a.focusOwner().client == "desktop-2"; }));
    // b leaves: presence shrinks, its attributions end.
    clients.back()->stop();
    EXPECT_TRUE(eventually([&] { return a.presence().size() == 1; }));
    EXPECT_TRUE(eventually([&] { return a.focusOwner().client.empty(); }));
    EXPECT_TRUE(eventually([&] { return fake.awareness() == std::vector<std::string>{"laptop"}; }));
}

TEST_F(HostE2E, CompanionRefusesWithoutEnrolmentOrScopeAndOnlyGrantsImplementedScopes) {
    // Scopes remotewm-host does not implement cannot even be put into a code.
    auto bad = store->createEnrolmentCode({1, 2}, 600s, unixMs());
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().code, ErrorCode::Unsupported);
    // health only: the tunnel is refused as PermissionRequired, health works and says what remotewm-host implements.
    auto healthOnly = enrol("viewer", {1});
    auto h = healthOnly.health();
    ASSERT_TRUE(h) << h.error().message;
    auto t = healthOnly.openTunnel(cc::TunnelTarget::seamlessAgent());
    ASSERT_FALSE(t);
    EXPECT_EQ(t.error().code, ErrorCode::PermissionDenied);
    // Not enrolled at all: unauthenticated before anything else.
    cc::CompanionStore stranger(dir / "stranger");
    ASSERT_TRUE(stranger.open("stranger"));
    auto rec = stranger.enrolAndStore("0000-0000-0000-0000-0000-0000-0000-0000", cc::CompanionAddress{"127.0.0.1", port});
    EXPECT_FALSE(rec);
    // Projection is honestly unsupported.
    auto pc = healthOnly.projectionCapabilities();
    ASSERT_TRUE(pc) << pc.error().message;
    EXPECT_EQ(pc->capabilities.bestMode, projection::DesktopProjectionMode::Unsupported);
    EXPECT_EQ(pc->provider, "remotewm-host");
}

TEST_F(HostE2E, RevokingTheControllerClosesItsOpenStream) {
    AgentClient& c = connect("laptop", "laptop-1", nullptr);
    ASSERT_TRUE(eventually([&] { return c.windows().size() == 2; }));
    auto all = store->controllers();
    ASSERT_TRUE(all && all->size() == 1);
    ASSERT_TRUE(store->revokeController(all->front().fingerprint.substr(0, 16)));
    EXPECT_TRUE(eventually([&] { return c.state() != AgentConnectionState::Connected; }, 8s));
    EXPECT_TRUE(eventually([&] { return engine->controllerCount() == 0; }, 5s));
}

class HostE2ETwoSlots : public HostE2E {
protected:
    HostE2ETwoSlots() { maxControllers = 2; }
};

TEST_F(HostE2ETwoSlots, AControllerBeyondTheLimitGetsAnExplicitBusyRefusal) {
    connect("a", "a-1", nullptr);
    connect("b", "b-2", nullptr);
    auto client = enrol("c");
    auto t = client.openTunnel(cc::TunnelTarget::seamlessAgent());
    ASSERT_TRUE(t);
    AgentClientOptions o;
    o.reconnect = false;
    o.client = ClientIdentity{"c-3", "c", "#ff0000"};
    AgentClient third(AgentEndpoint::tcp((*t)->localPort()), SessionId::generate(), EndpointId::generate(), o);
    ASSERT_TRUE(third.start());
    bool refused = false;
    for (int i = 0; i < 100 && !refused; ++i) {
        third.waitForEvents(50);
        for (auto& ev : third.drainEvents())
            if (auto* cc = std::get_if<ConnectionChanged>(&ev); cc && cc->error.message.find("busy") != std::string::npos) refused = true;
    }
    EXPECT_TRUE(refused);
    EXPECT_EQ(engine->controllerCount(), 2u);
}

}  // namespace

// ADR 0013: start_stream on remotewm-host reaches the platform stream service with the session secret that the controller
// derives from the same TLS connection (exporter), enforces scope `stream`, and answers Unsupported without a service.
namespace {
class FakeStreamService final : public companion::IStreamService {
public:
    bool available(std::string*) const override { return true; }
    Result<companion::StreamSessionInfo> start(companion::StreamSessionArgs& a) override {
        std::lock_guard lk(m);
        secret.assign(reinterpret_cast<const char*>(a.secret.data()), a.secret.size());
        owner = a.owner;
        companion::StreamSessionInfo i;
        i.udpPort = 7445;
        i.width = 1280;
        i.height = 800;
        i.codec = a.codec.empty() ? "tiles-zstd" : a.codec;
        i.capture = "fake";
        return i;
    }
    void revokeOwner(const std::string&) override {}
    void stopAll() override {}
    int activeSessions() const override { return 0; }
    std::mutex m;
    std::string secret, owner;
};
}  // namespace

TEST(HostStream, StartStreamKeysTheServiceFromTheExporterAndEnforcesTheScope) {
    char tmpl[] = "/tmp/remotewm-host-stream-XXXXXX";
    ASSERT_NE(::mkdtemp(tmpl), nullptr);
    const std::filesystem::path dir = tmpl;
    companion::StateStore store(dir / "host", hostScopeImplemented);
    ASSERT_TRUE(store.init("stream-host"));
    HostServerConfig cfg;
    cfg.name = "stream-host";
    cfg.listenAddress = "127.0.0.1";
    cfg.port = 0;
    auto fake = std::make_shared<FakeStreamService>();
    {
        HostCompanionServer server(cfg, store, {});
        server.setStreamService(fake);
        auto port = server.start();
        ASSERT_TRUE(port) << port.error().message;
        auto enrolAs = [&](const std::string& name, std::vector<int> scopes) {
            auto cs = std::make_unique<cc::CompanionStore>(dir / ("ctl-" + name));
            EXPECT_TRUE(cs->open(name));
            auto code = store.createEnrolmentCode(scopes, 600s, unixMs());
            EXPECT_TRUE(code);
            auto rec = cs->enrolAndStore(*code, cc::CompanionAddress{"127.0.0.1", *port});
            EXPECT_TRUE(rec);
            auto c = *cs->clientFor(rec->companionId);
            return std::make_pair(std::move(cs), std::move(c));
        };
        cc::StartStreamRequest req;
        req.sessionId = SessionId::generate();
        auto [vs, viewer] = enrolAs("viewer", {1, 12});
        auto denied = viewer.startStream(req);
        ASSERT_FALSE(denied);
        EXPECT_EQ(denied.error().code, ErrorCode::PermissionDenied);
        auto [ss, streamer] = enrolAs("streamer", {1, 12, 13});
        auto h = streamer.health();
        ASSERT_TRUE(h);
        EXPECT_NE(std::find(h->implementedScopes.begin(), h->implementedScopes.end(), cc::Scope::Stream), h->implementedScopes.end());
        auto started = streamer.startStream(req);
        ASSERT_TRUE(started) << started.error().message;
        EXPECT_EQ(started->udpPort, 7445);
        EXPECT_EQ(started->capture, "fake");
        std::lock_guard lk(fake->m);
        EXPECT_EQ(fake->secret, std::string(started->sessionSecret.view()));
        server.stop();
    }
    {
        HostCompanionServer bare(cfg, store, {});  // no platform stream service
        auto port = bare.start();
        ASSERT_TRUE(port);
        auto cs = std::make_unique<cc::CompanionStore>(dir / "ctl-bare");
        ASSERT_TRUE(cs->open("bare"));
        auto code = store.createEnrolmentCode({1, 13}, 600s, unixMs());
        auto rec = cs->enrolAndStore(*code, cc::CompanionAddress{"127.0.0.1", *port});
        ASSERT_TRUE(rec);
        auto c = *cs->clientFor(rec->companionId);
        cc::StartStreamRequest req;
        req.sessionId = SessionId::generate();
        EXPECT_EQ(c.startStream(req).error().code, ErrorCode::Unsupported);
        bare.stop();
    }
    std::filesystem::remove_all(dir);
}
