// AgentClient against an in-process fake agent on a unix socket (the real agent is covered by the
// integration test in tools/seamless-agent/tests).
#include "rws/seamless/agent_client.h"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstring>

using namespace rws::seamless;
using rws::ErrorCode;

namespace {
struct FakeAgent {
    std::string path;
    int listener = -1, conn = -1;
    FakeAgent() {
        path = ::testing::TempDir() + "/rws_fake_agent_" + std::to_string(getpid()) + "_" +
               std::to_string(reinterpret_cast<std::uintptr_t>(this) & 0xffff) + ".sock";
        ::unlink(path.c_str());
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, path.c_str(), path.size());
        listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
        EXPECT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&sa), sizeof sa), 0);
        EXPECT_EQ(::listen(listener, 4), 0);
    }
    ~FakeAgent() { hangup(); ::close(listener); ::unlink(path.c_str()); }
    void accept() { conn = ::accept(listener, nullptr, nullptr); ASSERT_GE(conn, 0); }
    void say(const std::string& s) { ASSERT_EQ(::write(conn, s.data(), s.size()), static_cast<ssize_t>(s.size())); }
    void hangup() { if (conn >= 0) ::close(conn); conn = -1; }
    std::string readLine() {
        std::string out;
        char c;
        while (::read(conn, &c, 1) == 1 && c != '\n') out.push_back(c);
        return out;
    }
};

Hello hello() { return Hello{1, "fake/1", SeamlessMode::RegionCarved, {"window_list", "focus", "raise", "close"}, 800, 600}; }
RemoteWindow win(RemoteWindowId id, const char* title) {
    RemoteWindow w;
    w.id = id;
    w.title = title;
    w.rect = {0, 0, 100, 100};
    return w;
}

// Collects events until pred is true.
template <typename Pred>
bool pump(AgentClient& c, std::vector<AgentClientEvent>& all, Pred pred, int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        for (auto& e : c.drainEvents()) all.push_back(std::move(e));
        if (pred()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        c.waitForEvents(50);
    }
}
AgentClientOptions fast() {
    AgentClientOptions o;
    o.backoffInitialMs = 20;
    o.backoffMaxMs = 100;
    o.helloTimeoutMs = 300;
    return o;
}
}  // namespace

TEST(AgentClient, RejectsNonLoopbackTcpAndBadEndpoints) {
    for (const char* host : {"192.168.1.10", "0.0.0.0", "example.com", "::1", ""}) {
        AgentClient c(AgentEndpoint::tcp(15951, host), {}, {});
        auto st = c.start();
        ASSERT_FALSE(st) << host;
        EXPECT_EQ(st.error().code, ErrorCode::InvalidArgument);
    }
    AgentClient zero(AgentEndpoint::tcp(0), {}, {});
    EXPECT_FALSE(zero.start());
    AgentClient nopath(AgentEndpoint::unixSocket(""), {}, {});
    EXPECT_FALSE(nopath.start());
    AgentClient idle(AgentEndpoint::tcp(1), {}, {});
    auto r = idle.focus(5);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::Unavailable);
}

TEST(AgentClient, HelloSnapshotRequestsAndReconnect) {
    FakeAgent agent;
    const auto session = rws::SessionId::generate();
    AgentClient c(AgentEndpoint::unixSocket(agent.path), session, rws::EndpointId::generate(), fast());
    int callbacks = 0;
    c.setCallback([&](const AgentClientEvent&) { ++callbacks; });  // worker thread; read after stop()
    ASSERT_TRUE(c.start());
    EXPECT_FALSE(c.start());
    agent.accept();
    DesktopSnapshot s;
    s.desktopWidth = 800;
    s.desktopHeight = 600;
    s.windows = {win(1, "one"), win(2, "two")};
    agent.say(encode(hello()) + encode(s));
    std::vector<AgentClientEvent> ev;
    ASSERT_TRUE(pump(c, ev, [&] { return c.windows().size() == 2; }));
    EXPECT_EQ(c.state(), AgentConnectionState::Connected);
    EXPECT_EQ(c.capabilities().mode, SeamlessMode::RegionCarved);
    EXPECT_EQ(c.capabilities().provenance, Provenance::AgentReported);
    EXPECT_EQ(c.windows()[0].window.session, session);
    int added = 0, capsEvents = 0;
    for (const auto& e : ev) {
        if (auto* w = std::get_if<WindowEvent>(&e)) added += w->kind == WindowEvent::Kind::Added;
        if (auto* k = std::get_if<CapabilitiesChanged>(&e)) { ++capsEvents; EXPECT_EQ(k->desktopWidth, 800); }
    }
    EXPECT_EQ(added, 2);
    EXPECT_EQ(capsEvents, 1);

    // Requests: wire format, capability gating, result delivery.
    auto req = c.focus(2);
    ASSERT_TRUE(req);
    auto parsed = parseRequest(agent.readLine());
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->kind, Request::Kind::Focus);
    EXPECT_EQ(parsed->window, 2u);
    EXPECT_EQ(parsed->req, *req);
    auto unsupported = c.moveResize(2, {0, 0, 10, 10});  // fake agent did not advertise move_resize
    ASSERT_FALSE(unsupported);
    EXPECT_EQ(unsupported.error().code, ErrorCode::Unsupported);
    EXPECT_EQ(c.focus(0).error().code, ErrorCode::InvalidArgument);
    agent.say(encode(RequestResult{*req, true, {}}) + "{\"type\":\"future_thing\"}\n" + encode(WindowRemoved{3, 1}));
    ev.clear();
    ASSERT_TRUE(pump(c, ev, [&] { return c.windows().size() == 1; }));  // unknown type skipped, stream continues
    bool completed = false;
    for (const auto& e : ev)
        if (auto* r = std::get_if<RequestCompleted>(&e)) completed = r->result.req == *req && r->result.ok;
    EXPECT_TRUE(completed);

    // Agent goes away: windows removed, capabilities drop to Unsupported, client reconnects with backoff.
    agent.hangup();
    ev.clear();
    ASSERT_TRUE(pump(c, ev, [&] { return c.windows().empty() && c.state() != AgentConnectionState::Connected; }));
    EXPECT_EQ(c.capabilities().mode, SeamlessMode::Unsupported);
    agent.accept();
    agent.say(encode(hello()) + encode(s));
    ASSERT_TRUE(pump(c, ev, [&] { return c.windows().size() == 2; }));
    int removed = 0;
    for (const auto& e : ev)
        if (auto* w = std::get_if<WindowEvent>(&e)) removed += w->kind == WindowEvent::Kind::Removed;
    // The earlier WindowRemoved may be drained either before or after ev.clear() (state is updated
    // before the event is queued to us), so one or two removals are both correct here.
    EXPECT_GE(removed, 1);
    EXPECT_LE(removed, 2);

    c.stop();
    c.stop();
    EXPECT_EQ(c.state(), AgentConnectionState::Stopped);
    EXPECT_TRUE(c.windows().empty());
    EXPECT_GT(callbacks, 5);
}

TEST(AgentClient, HostileAgentIsDisconnected) {
    const std::vector<std::string> attacks = {
        encode(WindowAdded{1, win(1, "early")}),                      // message before hello
        "{\"type\":\"hello\",\"version\":99,\"mode\":\"region_carved\",\"desktop\":{\"w\":1,\"h\":1}}\n",
        "this is not json\n",
        encode(hello()) + "{\"type\":\"snapshot\",\"desktop\":{\"w\":1,\"h\":1},\"windows\":[{\"id\":-1}]}\n",
        encode(hello()) + encode(hello()),                            // duplicate hello
        std::string(100000, 'x'),                                     // unbounded line (limit lowered below)
    };
    for (std::size_t i = 0; i < attacks.size(); ++i) {
        FakeAgent agent;
        AgentClientOptions o = fast();
        o.limits.maxMessageBytes = 65536;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, o);
        ASSERT_TRUE(c.start());
        agent.accept();
        agent.say(attacks[i]);
        std::vector<AgentClientEvent> ev;
        auto failed = [&] {
            for (const auto& e : ev)
                if (auto* s = std::get_if<ConnectionChanged>(&e))
                    if (s->state == AgentConnectionState::Backoff && s->error.code != ErrorCode::Unknown) return true;
            return false;
        };
        EXPECT_TRUE(pump(c, ev, failed)) << "attack " << i;
        EXPECT_TRUE(c.windows().empty()) << "attack " << i;
    }
}

TEST(AgentClient, SilentAgentTimesOutAndNoReconnectStops) {
    FakeAgent agent;
    AgentClientOptions o = fast();
    o.reconnect = false;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, o);
    ASSERT_TRUE(c.start());
    agent.accept();
    std::vector<AgentClientEvent> ev;
    ASSERT_TRUE(pump(c, ev, [&] { return c.state() == AgentConnectionState::Stopped; }));
    bool timeout = false;
    for (const auto& e : ev)
        if (auto* s = std::get_if<ConnectionChanged>(&e)) timeout = timeout || s->error.code == ErrorCode::Timeout;
    EXPECT_TRUE(timeout);
}
