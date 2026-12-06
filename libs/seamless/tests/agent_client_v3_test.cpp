// AgentClient protocol v3 (ADR 0010) against an in-process fake agent: negotiation, typed requests on the wire,
// events, v2 fallback and hostile agents. The real agent is covered in tools/seamless-agent/tests.
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstring>

#include "remotewm/seamless/agent_client.h"

using namespace remotewm::seamless;
using remotewm::ErrorCode;

namespace {
struct FakeAgent {
    std::string path;
    int listener = -1, conn = -1;
    FakeAgent() {
        path = ::testing::TempDir() + "/remotewm_fake_agent3_" + std::to_string(getpid()) + "_" +
               std::to_string(reinterpret_cast<std::uintptr_t>(this) & 0xffff) + ".sock";
        ::unlink(path.c_str());
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, path.c_str(), path.size());
        listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
        EXPECT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&sa), sizeof sa), 0);
        EXPECT_EQ(::listen(listener, 4), 0);
    }
    ~FakeAgent() {
        hangup();
        ::close(listener);
        ::unlink(path.c_str());
    }
    void accept() {
        conn = ::accept(listener, nullptr, nullptr);
        ASSERT_GE(conn, 0);
    }
    void say(const std::string& s) { ASSERT_EQ(::write(conn, s.data(), s.size()), static_cast<ssize_t>(s.size())); }
    void hangup() {
        if (conn >= 0)
            ::close(conn);
        conn = -1;
    }
    std::string readLine() {
        std::string out;
        char c;
        while (::read(conn, &c, 1) == 1 && c != '\n')
            out.push_back(c);
        return out;
    }
    Request readRequest() {
        auto r = parseRequest(readLine());
        EXPECT_TRUE(r) << (r ? "" : r.error().message);
        return r ? *r : Request{};
    }
};

Hello helloV3(int maxVersion = 3) {
    Hello h{1,
            "fake/3",
            SeamlessMode::RegionCarved,
            {"window_list", "focus", "raise", "close", "input", "multi_input", "presence", "window_meta", "icons",
             "apps", "stats"},
            800,
            600};
    h.maxVersion = maxVersion;
    return h;
}
RemoteWindow win(RemoteWindowId id, const char* title) {
    RemoteWindow w;
    w.id = id;
    w.title = title;
    w.rect = {0, 0, 100, 100};
    return w;
}
template <typename Pred>
bool pump(AgentClient& c, std::vector<AgentClientEvent>& all, Pred pred, int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        for (auto& e : c.drainEvents())
            all.push_back(std::move(e));
        if (pred())
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        c.waitForEvents(50);
    }
}
template <typename T>
const T* last(const std::vector<AgentClientEvent>& ev) {
    for (auto it = ev.rbegin(); it != ev.rend(); ++it)
        if (auto* p = std::get_if<T>(&*it))
            return p;
    return nullptr;
}
AgentClientOptions v3Options() {
    AgentClientOptions o;
    o.backoffInitialMs = 20;
    o.backoffMaxMs = 100;
    o.helloTimeoutMs = 300;
    o.client = {"laptop-1", "Laptop", "#3366cc"};
    return o;
}
// Brings a client to a negotiated v3 connection; returns the client's hello request.
Request negotiate(FakeAgent& agent, AgentClient& c, std::vector<AgentClientEvent>& ev) {
    agent.accept();
    DesktopSnapshot s;
    s.desktopWidth = 800;
    s.desktopHeight = 600;
    s.windows = {win(1, "one"), win(2, "two")};
    agent.say(encode(helloV3()) + encode(s, 2));
    const Request hello = agent.readRequest();
    HelloAck ack;
    ack.req = hello.req;
    ack.version = 3;
    ack.input = true;
    agent.say(encode(ack));
    EXPECT_TRUE(pump(c, ev, [&] { return c.protocolVersion() == 3; }));
    return hello;
}
}  // namespace

TEST(AgentClientV3, NegotiatesV3WithItsIdentityAndReportsTheFeaturesOnlyAfterTheAck) {
    FakeAgent agent;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                  remotewm::EndpointId::generate(), v3Options());
    EXPECT_EQ(c.protocolVersion(), 0);
    EXPECT_EQ(c.listApps().error().code, ErrorCode::Unavailable);
    ASSERT_TRUE(c.start());
    agent.accept();
    DesktopSnapshot s;
    s.desktopWidth = 800;
    s.desktopHeight = 600;
    s.windows = {win(1, "one"), win(2, "two")};
    agent.say(encode(helloV3()) + encode(s, 2));
    const Request hello = agent.readRequest();
    EXPECT_EQ(hello.kind, Request::Kind::Hello);
    EXPECT_EQ(hello.hello.version, 3);
    EXPECT_TRUE(hello.hello.input);
    EXPECT_FALSE(hello.hello.frames) << "no sink: no frame channel";
    EXPECT_EQ(hello.hello.client, (ClientIdentity{"laptop-1", "Laptop", "#3366cc"}));

    std::vector<AgentClientEvent> ev;
    ASSERT_TRUE(pump(c, ev, [&] { return c.windows().size() == 2; }));
    // Offered, not acknowledged yet: nothing of v3 is reported or usable.
    EXPECT_EQ(c.protocolVersion(), 1);
    EXPECT_FALSE(c.capabilities().presence);
    EXPECT_FALSE(c.capabilities().apps);
    EXPECT_FALSE(c.capabilities().windowStates);
    EXPECT_EQ(c.maximise(1).error().code, ErrorCode::Unsupported);
    EXPECT_EQ(c.launchApp("xterm.desktop").error().code, ErrorCode::Unsupported);

    HelloAck ack;
    ack.req = hello.req;
    ack.version = 3;
    ack.input = true;
    RemoteWindow rich = win(1, "one");
    rich.wmClass = "XTerm";
    rich.wmInstance = "xterm";
    rich.iconSerial = 4;
    rich.hints.inc = {6, 13};
    rich.focusClient = "desktop-2";
    DesktopSnapshot s3 = s;
    s3.windows[0] = rich;
    agent.say(encode(ack) +
              encode(Presence{
                  {{"laptop-1", "Laptop", "#3366cc", true, true}, {"desktop-2", "Desk", "#cc3333", true, false}}}) +
              encode(s3) + encode(FocusOwner{1, "desktop-2"}));
    ev.clear();
    ASSERT_TRUE(pump(c, ev, [&] { return last<FocusOwnerChanged>(ev) != nullptr; }));
    EXPECT_EQ(c.protocolVersion(), 3);
    const auto caps = c.capabilities();
    EXPECT_EQ(caps.protocolVersion, 3);
    EXPECT_TRUE(caps.multiInput && caps.presence && caps.windowMeta && caps.icons && caps.apps && caps.stats &&
                caps.windowStates);
    EXPECT_TRUE(caps.inputInjection);
    ASSERT_EQ(c.presence().size(), 2u);
    EXPECT_TRUE(c.presence()[0].self);
    EXPECT_EQ(c.presence()[1].name, "Desk");
    EXPECT_EQ(c.focusOwner(), (FocusOwner{1, "desktop-2"}));
    EXPECT_FALSE(last<FocusOwnerChanged>(ev)->self);
    // The v3 snapshot upgraded window 1 in place: one Changed event carrying the metadata bits.
    std::uint32_t bits = 0;
    for (const auto& e : ev)
        if (auto* w = std::get_if<WindowEvent>(&e)) {
            EXPECT_EQ(w->kind, WindowEvent::Kind::Changed);
            EXPECT_EQ(w->tracked.window.id, 1u);
            bits |= w->changed;
        }
    EXPECT_EQ(bits, kChangedMeta | kChangedFocusClient);
    for (const auto& t : c.windows())
        if (t.window.id == 1) {
            EXPECT_EQ(t.window.wmInstance, "xterm");
            EXPECT_EQ(t.window.focusClient, "desktop-2");
        }

    // Our own focus is flagged as such.
    agent.say(encode(FocusOwner{2, "laptop-1"}));
    ev.clear();
    ASSERT_TRUE(pump(c, ev, [&] { return last<FocusOwnerChanged>(ev) != nullptr; }));
    EXPECT_TRUE(last<FocusOwnerChanged>(ev)->self);
    EXPECT_EQ(last<FocusOwnerChanged>(ev)->window, 2u);

    // Disconnect: presence is cleared, v3 is gone.
    agent.hangup();
    ev.clear();
    ASSERT_TRUE(pump(c, ev, [&] { return c.protocolVersion() == 0 && last<PresenceChanged>(ev) != nullptr; }));
    EXPECT_TRUE(last<PresenceChanged>(ev)->clients.empty());
    EXPECT_TRUE(c.presence().empty());
    EXPECT_EQ(c.focusOwner(), FocusOwner{});
    c.stop();
}

TEST(AgentClientV3, TypedRequestsGoOutInWireFormAndAnswersComeBackAsEvents) {
    FakeAgent agent;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                  remotewm::EndpointId::generate(), v3Options());
    ASSERT_TRUE(c.start());
    std::vector<AgentClientEvent> ev;
    negotiate(agent, c, ev);

    auto req = c.maximise(2, Size{2560, 1380});
    ASSERT_TRUE(req);
    Request r = agent.readRequest();
    EXPECT_EQ(r.kind, Request::Kind::Maximise);
    EXPECT_EQ(r.window, 2u);
    EXPECT_EQ(r.rect, (Rect{0, 0, 2560, 1380}));
    EXPECT_EQ(r.req, *req);
    ASSERT_TRUE(c.maximise(2));
    EXPECT_EQ(agent.readRequest().rect, Rect{});
    ASSERT_TRUE(c.restore(2));
    EXPECT_EQ(agent.readRequest().kind, Request::Kind::Restore);
    ASSERT_TRUE(c.setFullscreen(2, true));
    EXPECT_EQ(agent.readRequest().kind, Request::Kind::Fullscreen);
    ASSERT_TRUE(c.setFullscreen(2, false));
    EXPECT_EQ(agent.readRequest().kind, Request::Kind::Unfullscreen);
    ASSERT_TRUE(c.resize(2, Size{640, 480}));
    r = agent.readRequest();
    EXPECT_EQ(r.kind, Request::Kind::Resize);
    EXPECT_EQ(r.rect, (Rect{0, 0, 640, 480}));
    // Policy requests are routed through the same typed calls.
    Request viaSend;
    viaSend.kind = Request::Kind::Resize;
    viaSend.window = 1;
    viaSend.rect = {0, 0, 10, 20};
    ASSERT_TRUE(c.send(viaSend));
    EXPECT_EQ(agent.readRequest().rect, (Rect{0, 0, 10, 20}));

    for (auto bad : {c.maximise(0), c.maximise(1, Size{100, 0}), c.maximise(1, Size{-1, -1}), c.resize(1, Size{0, 5}),
                     c.resize(1, Size{5, 40000}), c.restore(0), c.requestIcon(0), c.launchApp("xterm"),
                     c.launchApp("../x.desktop"), c.launchApp(""), c.launchApp("a b.desktop")}) {
        ASSERT_FALSE(bad);
        EXPECT_EQ(bad.error().code, ErrorCode::InvalidArgument);
    }

    // Icon.
    auto iconReq = c.requestIcon(2);
    ASSERT_TRUE(iconReq);
    r = agent.readRequest();
    EXPECT_EQ(r.kind, Request::Kind::GetIcon);
    WindowIcon icon{r.req, 2, 9, 2, 2, std::vector<std::uint8_t>(16, 0x7f)};
    agent.say(encode(icon) + encode(RequestResult{r.req, true, {}}));
    ev.clear();
    ASSERT_TRUE(pump(c, ev, [&] { return last<RequestCompleted>(ev) != nullptr; }));
    ASSERT_NE(last<WindowIconReceived>(ev), nullptr);
    EXPECT_EQ(last<WindowIconReceived>(ev)->icon, icon);
    EXPECT_EQ(last<RequestCompleted>(ev)->result.req, *iconReq);

    // Catalogue: pages are joined into one event.
    auto appsReq = c.listApps();
    ASSERT_TRUE(appsReq);
    r = agent.readRequest();
    EXPECT_EQ(r.kind, Request::Kind::ListApps);
    AppList p1{r.req, {AppEntry{"a.desktop", "A"}, AppEntry{"b.desktop", "B"}}, true};
    AppList p2{r.req, {AppEntry{"c.desktop", "C"}}, false};
    agent.say(encode(p1));
    ev.clear();
    EXPECT_FALSE(pump(c, ev, [&] { return last<AppsListed>(ev) != nullptr; }, 150)) << "the list is not complete yet";
    agent.say(encode(p2) + encode(RequestResult{r.req, true, {}}));
    ASSERT_TRUE(pump(c, ev, [&] { return last<RequestCompleted>(ev) != nullptr; }));
    ASSERT_NE(last<AppsListed>(ev), nullptr);
    EXPECT_EQ(last<AppsListed>(ev)->req, *appsReq);
    ASSERT_EQ(last<AppsListed>(ev)->apps.size(), 3u);
    EXPECT_EQ(last<AppsListed>(ev)->apps[2].id, "c.desktop");

    auto launch = c.launchApp("a.desktop");
    ASSERT_TRUE(launch);
    r = agent.readRequest();
    EXPECT_EQ(r.kind, Request::Kind::Launch);
    EXPECT_EQ(r.app, "a.desktop");
    agent.say(encode(RequestResult{r.req, false, "unknown_app"}));
    ev.clear();
    ASSERT_TRUE(pump(c, ev, [&] { return last<RequestCompleted>(ev) != nullptr; }));
    EXPECT_FALSE(last<RequestCompleted>(ev)->result.ok);
    EXPECT_EQ(last<RequestCompleted>(ev)->result.error, "unknown_app");

    // Stats.
    EXPECT_FALSE(c.hostStats());
    auto sub = c.subscribeStats(10);  // clamped
    ASSERT_TRUE(sub);
    EXPECT_NE(*sub, 0u);
    r = agent.readRequest();
    EXPECT_EQ(r.kind, Request::Kind::SubscribeStats);
    EXPECT_EQ(r.intervalMs, kMinStatsIntervalMs);
    HostStats st;
    st.load1 = 1.5;
    st.cpus = 8;
    st.hostname = "fake";
    agent.say(encode(st));
    ev.clear();
    ASSERT_TRUE(pump(c, ev, [&] { return last<HostStatsUpdated>(ev) != nullptr; }));
    EXPECT_EQ(last<HostStatsUpdated>(ev)->stats, st);
    ASSERT_TRUE(c.hostStats());
    EXPECT_EQ(c.hostStats()->hostname, "fake");

    // The subscription survives a reconnect.
    agent.hangup();
    ev.clear();
    ASSERT_TRUE(pump(c, ev, [&] { return c.protocolVersion() == 0; }));
    EXPECT_FALSE(c.hostStats());
    negotiate(agent, c, ev);
    r = agent.readRequest();
    EXPECT_EQ(r.kind, Request::Kind::SubscribeStats);
    EXPECT_EQ(r.intervalMs, kMinStatsIntervalMs);
    c.stop();
}

TEST(AgentClientV3, StaysV2WithoutAnIdentityOrWithAV2AgentAndIgnoresV3Messages) {
    // 1. No identity configured: the v2 hello, exactly as before.
    {
        FakeAgent agent;
        AgentClientOptions o = v3Options();
        o.client = {};
        AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                      remotewm::EndpointId::generate(), o);
        ASSERT_TRUE(c.start());
        agent.accept();
        agent.say(encode(helloV3()));
        const std::string line = agent.readLine();
        EXPECT_EQ(line.find("client"), std::string::npos) << line;
        const auto hello = parseRequest(line);
        ASSERT_TRUE(hello);
        EXPECT_EQ(hello->hello.version, 2);
        HelloAck ack;
        ack.req = hello->req;
        ack.version = 3;  // an agent that claims more than was asked for does not get it
        ack.input = true;
        agent.say(encode(ack) + encode(Presence{{{"x", "X", "#000000", true, false}}}) + encode(FocusOwner{1, "x"}) +
                  encode(HostStats{}));
        std::vector<AgentClientEvent> ev;
        ASSERT_TRUE(pump(c, ev, [&] { return c.protocolVersion() == 2; }));
        EXPECT_FALSE(pump(
            c, ev,
            [&] { return last<PresenceChanged>(ev) || last<FocusOwnerChanged>(ev) || last<HostStatsUpdated>(ev); },
            200));
        EXPECT_TRUE(c.presence().empty());
        EXPECT_FALSE(c.capabilities().presence);
        EXPECT_FALSE(c.capabilities().multiInput);
        EXPECT_EQ(c.resize(1, Size{10, 10}).error().code, ErrorCode::Unsupported);
        auto remembered = c.subscribeStats(2000);
        ASSERT_TRUE(remembered);
        EXPECT_EQ(*remembered, 0u);
        c.stop();
    }
    // 2. Identity configured, v2 agent: v2 hello without a client, v2 behaviour.
    {
        FakeAgent agent;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                      remotewm::EndpointId::generate(), v3Options());
        ASSERT_TRUE(c.start());
        agent.accept();
        agent.say(encode(helloV3(2)));
        const auto hello = parseRequest(agent.readLine());
        ASSERT_TRUE(hello);
        EXPECT_EQ(hello->hello.version, 2);
        EXPECT_TRUE(hello->hello.client.id.empty());
        HelloAck ack;
        ack.req = hello->req;
        ack.input = true;
        agent.say(encode(ack));
        std::vector<AgentClientEvent> ev;
        ASSERT_TRUE(pump(c, ev, [&] { return c.protocolVersion() == 2; }));
        EXPECT_TRUE(c.capabilities().inputInjection);
        EXPECT_FALSE(c.capabilities().windowStates);
        EXPECT_EQ(c.listApps().error().code, ErrorCode::Unsupported);
        c.stop();
    }
    // 3. v3 asked, the agent acknowledges only v2.
    {
        FakeAgent agent;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                      remotewm::EndpointId::generate(), v3Options());
        ASSERT_TRUE(c.start());
        agent.accept();
        agent.say(encode(helloV3()));
        const auto hello = parseRequest(agent.readLine());
        ASSERT_TRUE(hello);
        EXPECT_EQ(hello->hello.version, 3);
        HelloAck ack;
        ack.req = hello->req;
        ack.version = 2;
        agent.say(encode(ack));
        std::vector<AgentClientEvent> ev;
        ASSERT_TRUE(pump(c, ev, [&] { return c.protocolVersion() == 2; }));
        EXPECT_EQ(c.maximise(1).error().code, ErrorCode::Unsupported);
        c.stop();
    }
}

TEST(AgentClientV3, RejectsAnInvalidIdentityAndDropsHostileV3Agents) {
    for (const ClientIdentity& bad : {ClientIdentity{"has space", "n", "#000000"}, ClientIdentity{"ok", "n", "blue"},
                                      ClientIdentity{std::string(65, 'a'), "n", "#000000"},
                                      ClientIdentity{"ok", std::string(65, 'n'), "#000000"}}) {
        AgentClientOptions o = v3Options();
        o.client = bad;
        AgentClient c(AgentEndpoint::unixSocket("/nonexistent/sock"), {}, {}, o);
        auto st = c.start();
        ASSERT_FALSE(st) << bad.id;
        EXPECT_EQ(st.error().code, ErrorCode::InvalidArgument);
    }

    const std::string hostile[] = {
        R"({"type":"presence","clients":[{"id":"not a valid id"}]})",
        R"({"type":"icon","req":1,"id":2,"serial":1,"w":4096,"h":4096,"format":"argb32","data":"AAAA"})",
        R"({"type":"apps","req":1,"apps":[{"id":"../../etc/passwd"}]})",
        R"({"type":"stats","load":[1e999,0,0]})",
        R"({"type":"focus_owner","id":1,"client":")"
        "\xE2\x80\xAE"
        R"("})",  // U+202E RLO, escaped (no raw bidi in source)
    };
    for (const auto& line : hostile) {
        FakeAgent agent;
        AgentClientOptions o = v3Options();
        o.reconnect = false;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                      remotewm::EndpointId::generate(), o);
        ASSERT_TRUE(c.start());
        std::vector<AgentClientEvent> ev;
        negotiate(agent, c, ev);
        agent.say(line + "\n");
        ASSERT_TRUE(pump(c, ev, [&] { return c.state() == AgentConnectionState::Stopped; })) << line;
        EXPECT_TRUE(c.windows().empty());
    }

    // A catalogue that never ends is cut off at Limits::maxApps.
    FakeAgent agent;
    AgentClientOptions o = v3Options();
    o.reconnect = false;
    o.limits.maxApps = 300;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                  remotewm::EndpointId::generate(), o);
    ASSERT_TRUE(c.start());
    std::vector<AgentClientEvent> ev;
    negotiate(agent, c, ev);
    for (int page = 0; page < 4; ++page) {
        AppList l;
        l.req = 77;
        l.more = true;
        for (int i = 0; i < 100; ++i)
            l.apps.push_back(AppEntry{"p" + std::to_string(page) + "_" + std::to_string(i) + ".desktop", "x"});
        agent.say(encode(l));
    }
    // The state can read Stopped one poll before the event that carries the reason is handed out: wait for both.
    ASSERT_TRUE(pump(c, ev, [&] {
        const auto* changed = last<ConnectionChanged>(ev);
        return c.state() == AgentConnectionState::Stopped && changed &&
               changed->error.code == ErrorCode::ResourceExhausted;
    }));
    EXPECT_EQ(last<AppsListed>(ev), nullptr);
    const auto* conn = last<ConnectionChanged>(ev);
    ASSERT_NE(conn, nullptr);
    EXPECT_EQ(conn->error.code, ErrorCode::ResourceExhausted);
}
