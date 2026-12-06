// AgentClient against an in-process fake agent on a unix socket (the real agent is covered by the
// integration test in tools/seamless-agent/tests).
#include "remotewm/seamless/agent_client.h"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>

using namespace remotewm::seamless;
using remotewm::ErrorCode;

namespace {
struct FakeAgent {
    std::string path;
    int listener = -1, conn = -1;
    FakeAgent() {
        path = ::testing::TempDir() + "/remotewm_fake_agent_" + std::to_string(getpid()) + "_" +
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
};

Hello hello() {
    return Hello{1, "fake/1", SeamlessMode::RegionCarved, {"window_list", "focus", "raise", "close"}, 800, 600};
}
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
        for (auto& e : c.drainEvents())
            all.push_back(std::move(e));
        if (pred())
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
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
    const auto session = remotewm::SessionId::generate();
    AgentClient c(AgentEndpoint::unixSocket(agent.path), session, remotewm::EndpointId::generate(), fast());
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
    // (The tracker is updated before its events are queued one by one: wait for the events, not just the state.)
    ASSERT_TRUE(pump(c, ev, [&] {
        return c.windows().size() == 2 && std::count_if(ev.begin(), ev.end(), [](const AgentClientEvent& e) {
                                              return std::holds_alternative<WindowEvent>(e);
                                          }) == 2;
    }));
    EXPECT_EQ(c.state(), AgentConnectionState::Connected);
    EXPECT_EQ(c.capabilities().mode, SeamlessMode::RegionCarved);
    EXPECT_EQ(c.capabilities().provenance, Provenance::AgentReported);
    EXPECT_EQ(c.windows()[0].window.session, session);
    int added = 0, capsEvents = 0;
    for (const auto& e : ev) {
        if (auto* w = std::get_if<WindowEvent>(&e))
            added += w->kind == WindowEvent::Kind::Added;
        if (auto* k = std::get_if<CapabilitiesChanged>(&e)) {
            ++capsEvents;
            EXPECT_EQ(k->desktopWidth, 800);
        }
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
        if (auto* r = std::get_if<RequestCompleted>(&e))
            completed = r->result.req == *req && r->result.ok;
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
        if (auto* w = std::get_if<WindowEvent>(&e))
            removed += w->kind == WindowEvent::Kind::Removed;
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
        encode(WindowAdded{1, win(1, "early")}),  // message before hello
        "{\"type\":\"hello\",\"version\":99,\"mode\":\"region_carved\",\"desktop\":{\"w\":1,\"h\":1}}\n",
        "this is not json\n",
        encode(hello()) + "{\"type\":\"snapshot\",\"desktop\":{\"w\":1,\"h\":1},\"windows\":[{\"id\":-1}]}\n",
        encode(hello()) + encode(hello()),  // duplicate hello
        std::string(100000, 'x'),           // unbounded line (limit lowered below)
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
                    if (s->state == AgentConnectionState::Backoff && s->error.code != ErrorCode::Unknown)
                        return true;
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
    // Wait for the Stopped event itself, not state(): the state flips just before its event is queued.
    ASSERT_TRUE(pump(c, ev, [&] {
        for (const auto& e : ev)
            if (auto* s = std::get_if<ConnectionChanged>(&e); s && s->state == AgentConnectionState::Stopped)
                return true;
        return false;
    }));
    bool timeout = false;
    for (const auto& e : ev)
        if (auto* s = std::get_if<ConnectionChanged>(&e))
            timeout = timeout || s->error.code == ErrorCode::Timeout;
    EXPECT_TRUE(timeout);
}

// ---- Protocol v2: binary frame channel, capability honesty, fallback, input requests ----------------------

namespace {
struct RecordingSink : IWindowFrameSink {
    struct Surface {
        std::uint32_t w = 0, h = 0, generation = 0;
        bool premultiplied = false, closed = false;
        std::vector<std::byte> px;
        std::vector<Rect> damage;
        int resizes = 0, begins = 0, frames = 0;
    };
    mutable std::mutex m;
    std::map<RemoteWindowId, Surface> surfaces;
    int cursors = 0;
    bool refuse = false;  // return no buffer

    WindowBuffer resize(RemoteWindowId id, std::uint32_t w, std::uint32_t h, std::uint32_t generation,
                        const WindowFrameFormat& f) override {
        std::lock_guard lock(m);
        Surface& s = surfaces[id];
        s.w = w;
        s.h = h;
        s.generation = generation;
        s.premultiplied = f.premultipliedAlpha;
        s.closed = false;
        s.px.assign(static_cast<std::size_t>(w) * h * 4, std::byte{0});
        ++s.resizes;
        if (refuse)
            return {};
        return WindowBuffer{s.px.data(), static_cast<std::size_t>(w) * 4, s.px.size()};
    }
    WindowBuffer beginFrame(RemoteWindowId id) override {
        std::lock_guard lock(m);
        ++surfaces[id].begins;
        return {};
    }
    void damage(RemoteWindowId id, const Rect& r) override {
        std::lock_guard lock(m);
        surfaces[id].damage.push_back(r);
    }
    void frameComplete(RemoteWindowId id) override {
        std::lock_guard lock(m);
        ++surfaces[id].frames;
    }
    void windowClosed(RemoteWindowId id) override {
        std::lock_guard lock(m);
        surfaces[id].closed = true;
    }
    void cursorChanged(const CursorImage&) override {
        std::lock_guard lock(m);
        ++cursors;
    }
    Surface get(RemoteWindowId id) const {
        std::lock_guard lock(m);
        auto it = surfaces.find(id);
        return it == surfaces.end() ? Surface{} : it->second;
    }
};

Hello helloV2() {
    Hello h = hello();
    h.caps.insert(h.caps.end(), {"per_window_pixels", "input", "cursor"});
    h.maxVersion = 2;
    return h;
}
std::string solid(RemoteWindowId id, std::uint32_t gen, int w, int h, Rect r, std::uint8_t value, std::uint16_t flags,
                  bool end = true) {
    FrameEncoder e;
    std::vector<std::byte> px(static_cast<std::size_t>(r.w) * static_cast<std::size_t>(r.h) * 4, std::byte{value});
    e.begin(id, gen, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), flags);
    EXPECT_TRUE(e.addRect(r, px.data(), static_cast<std::size_t>(r.w) * 4));
    return e.finish(end);
}
template <typename Pred>
bool until(Pred pred, int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        usleep(5000);
    }
    return true;
}
// Accepts, greets with a v2-capable hello and answers the controller hello. Returns the controller's hello.
Request negotiate(FakeAgent& agent, bool frames = true, bool input = true) {
    agent.accept();
    DesktopSnapshot s;
    s.desktopWidth = 800;
    s.desktopHeight = 600;
    s.windows = {win(5, "five"), win(6, "six")};
    agent.say(encode(helloV2()) + encode(s));
    auto req = parseRequest(agent.readLine());
    EXPECT_TRUE(req);
    if (!req)
        return {};
    EXPECT_EQ(req->kind, Request::Kind::Hello);
    HelloAck ack;
    ack.req = req->req;
    ack.frames = frames && req->hello.frames;
    ack.encoding = PixelEncoding::Zlib;
    ack.input = input && req->hello.input;
    ack.cursor = ack.frames;
    agent.say(encode(ack));
    return *req;
}
}  // namespace

TEST(AgentClientV2, StreamsFramesIntoTheSinkAndReportsPerWindowCaptureOnlyOnceFramesArrive) {
    FakeAgent agent;
    RecordingSink sink;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, fast());
    c.setFrameSink(&sink);
    ASSERT_TRUE(c.start());
    const Request ctl = negotiate(agent);
    EXPECT_EQ(ctl.hello.version, 2);
    EXPECT_TRUE(ctl.hello.frames);
    EXPECT_TRUE(ctl.hello.input);
    ASSERT_FALSE(ctl.hello.encodings.empty());
    EXPECT_EQ(ctl.hello.encodings.front(), PixelEncoding::Zlib);

    // Acknowledged but nothing streamed yet: still RegionCarved (an ack is a promise, not pixels).
    ASSERT_TRUE(until([&] { return c.capabilities().inputInjection && c.windows().size() == 2; }));
    EXPECT_EQ(c.capabilities().mode, SeamlessMode::RegionCarved);
    EXPECT_FALSE(c.capabilities().perWindowPixels);
    EXPECT_TRUE(c.streams().empty());

    // Keyframe split over two messages; frameComplete only after the one flagged End.
    agent.say(solid(5, 1, 20, 10, Rect{0, 0, 20, 5}, 0x11, kFrameKeyframe, false));
    ASSERT_TRUE(until([&] { return sink.get(5).damage.size() == 1; }));
    EXPECT_EQ(sink.get(5).frames, 0);
    EXPECT_EQ(c.capabilities().mode, SeamlessMode::RegionCarved);
    agent.say(solid(5, 1, 20, 10, Rect{0, 5, 20, 5}, 0x22, kFrameKeyframe, true));
    ASSERT_TRUE(until([&] { return sink.get(5).frames == 1; }));
    ASSERT_TRUE(until([&] { return c.capabilities().mode == SeamlessMode::PerWindowCapture; }));
    EXPECT_EQ(c.capabilities().provenance, Provenance::Verified);
    EXPECT_TRUE(c.capabilities().perWindowPixels);
    EXPECT_TRUE(c.capabilities().cursorShape);
    auto s5 = sink.get(5);
    EXPECT_EQ(s5.w, 20u);
    EXPECT_EQ(s5.h, 10u);
    EXPECT_EQ(s5.generation, 1u);
    EXPECT_EQ(s5.resizes, 1);
    EXPECT_EQ(s5.px[0], std::byte{0x11});
    EXPECT_EQ(s5.px[(5 * 20) * 4], std::byte{0x22});
    ASSERT_EQ(c.streams().size(), 1u);
    EXPECT_EQ(c.streams()[0].window, 5u);
    EXPECT_EQ(c.streams()[0].frames, 1u);

    // Delta: only the rect is written; beginFrame is called once for the new frame.
    agent.say(solid(5, 1, 20, 10, Rect{3, 2, 4, 2}, 0x33, 0));
    ASSERT_TRUE(until([&] { return sink.get(5).frames == 2; }));
    s5 = sink.get(5);
    EXPECT_EQ(s5.begins, 1);
    EXPECT_EQ(s5.px[(2 * 20 + 3) * 4], std::byte{0x33});
    EXPECT_EQ(s5.px[(2 * 20 + 2) * 4], std::byte{0x11});
    EXPECT_EQ(s5.damage.back(), (Rect{3, 2, 4, 2}));

    // Resize = new generation with a keyframe -> resize() again.
    agent.say(solid(5, 2, 30, 12, Rect{0, 0, 30, 12}, 0x44, kFrameKeyframe | kFramePremultipliedAlpha));
    ASSERT_TRUE(until([&] { return sink.get(5).generation == 2 && sink.get(5).frames == 3; }));
    EXPECT_EQ(sink.get(5).w, 30u);
    EXPECT_TRUE(sink.get(5).premultiplied);
    EXPECT_EQ(sink.get(5).resizes, 2);

    // Frames for a window the tracker does not know cost nothing and are not errors.
    agent.say(solid(99, 1, 20, 10, Rect{0, 0, 20, 10}, 0x55, kFrameKeyframe));
    // A delta for a window whose keyframe we never saw is skipped and a refresh is requested instead.
    agent.say(solid(6, 4, 20, 10, Rect{0, 0, 2, 2}, 0x66, 0));
    auto refresh = parseRequest(agent.readLine());
    ASSERT_TRUE(refresh);
    EXPECT_EQ(refresh->kind, Request::Kind::Refresh);
    EXPECT_EQ(refresh->window, 6u);
    EXPECT_EQ(sink.get(99).resizes, 0);
    EXPECT_EQ(sink.get(6).resizes, 0);

    // Cursor shape.
    CursorImage cur;
    cur.width = cur.height = 8;
    cur.bgra.assign(8 * 8 * 4, std::byte{0x7f});
    agent.say(encodeCursor(cur, PixelEncoding::Zlib));
    ASSERT_TRUE(until([&] {
        std::lock_guard lock(sink.m);
        return sink.cursors == 1;
    }));

    // Tier / input requests reach the wire in the documented form.
    auto tier = c.setStreamTier(5, StreamTier::Background);
    ASSERT_TRUE(tier);
    auto t = parseRequest(agent.readLine());
    ASSERT_TRUE(t);
    EXPECT_EQ(t->kind, Request::Kind::SetTier);
    EXPECT_EQ(t->tier, StreamTier::Background);
    EXPECT_EQ(t->req, *tier);
    // The first streaming tier asked for on a connection implies a keyframe request (unacknowledged)...
    auto implied = parseRequest(agent.readLine());
    ASSERT_TRUE(implied);
    EXPECT_EQ(implied->kind, Request::Kind::Refresh);
    EXPECT_EQ(implied->window, 5u);
    EXPECT_EQ(implied->req, 0u);
    // ...a change between streaming tiers does not, pausing does not, and raising from Paused does again:
    // a window without damage must be delivered in full when it becomes visible.
    ASSERT_TRUE(c.setStreamTier(5, StreamTier::Visible));
    ASSERT_TRUE(c.setStreamTier(5, StreamTier::Paused));
    ASSERT_TRUE(c.setStreamTier(5, StreamTier::Interactive));
    std::vector<Request> seq;
    for (int i = 0; i < 4; ++i) {
        auto r = parseRequest(agent.readLine());
        ASSERT_TRUE(r);
        seq.push_back(*r);
    }
    EXPECT_EQ(seq[0].kind, Request::Kind::SetTier);
    EXPECT_EQ(seq[0].tier, StreamTier::Visible);
    EXPECT_EQ(seq[1].kind, Request::Kind::SetTier);
    EXPECT_EQ(seq[1].tier, StreamTier::Paused);
    EXPECT_EQ(seq[2].kind, Request::Kind::SetTier);
    EXPECT_EQ(seq[2].tier, StreamTier::Interactive);
    EXPECT_EQ(seq[3].kind, Request::Kind::Refresh);
    EXPECT_EQ(seq[3].window, 5u);
    PointerInput mv;
    mv.x = 7;
    mv.y = 8;
    auto move = c.sendPointer(5, mv);
    ASSERT_TRUE(move);
    EXPECT_EQ(*move, 0u);  // moves are not acknowledged
    auto m = parseRequest(agent.readLine());
    ASSERT_TRUE(m);
    EXPECT_EQ(m->kind, Request::Kind::Pointer);
    EXPECT_EQ(m->pointer, mv);
    EXPECT_EQ(m->req, 0u);
    PointerInput badButton;
    badButton.action = PointerInput::Action::ButtonDown;
    badButton.button = 4;  // wheel buttons are not buttons
    EXPECT_EQ(c.sendPointer(5, badButton).error().code, ErrorCode::InvalidArgument);
    KeyInput k;
    k.keysym = 0x61;
    k.modifiers = kModControl;
    k.code = 38;  // physical key identity travels with the keysym
    auto key = c.sendKey(5, k);
    ASSERT_TRUE(key);
    EXPECT_NE(*key, 0u);
    auto kr = parseRequest(agent.readLine());
    ASSERT_TRUE(kr);
    EXPECT_EQ(kr->key, k);
    EXPECT_EQ(c.sendKey(5, KeyInput{0, true, 0}).error().code, ErrorCode::InvalidArgument);

    // Closing the window ends its stream.
    agent.say(encode(WindowRemoved{9, 5}));
    ASSERT_TRUE(until([&] { return sink.get(5).closed; }));
    EXPECT_TRUE(c.streams().empty());

    // Connection loss: capabilities drop, and a reconnect has to prove streaming again.
    agent.hangup();
    ASSERT_TRUE(until([&] { return c.capabilities().mode == SeamlessMode::Unsupported; }));
    negotiate(agent);
    ASSERT_TRUE(until([&] { return c.capabilities().inputInjection; }));
    EXPECT_EQ(c.capabilities().mode, SeamlessMode::RegionCarved);
    c.stop();
}

TEST(AgentClientV2, WithoutASinkOrWithAV1AgentNothingIsNegotiated) {
    {  // v2 agent, no sink, input switched off: no controller hello at all.
        FakeAgent agent;
        AgentClientOptions o = fast();
        o.inputInjection = false;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, o);
        ASSERT_TRUE(c.start());
        agent.accept();
        agent.say(encode(helloV2()));
        ASSERT_TRUE(until([&] { return c.state() == AgentConnectionState::Connected; }));
        auto f = c.focus(1);
        ASSERT_TRUE(f);
        auto first = parseRequest(agent.readLine());
        ASSERT_TRUE(first);
        EXPECT_EQ(first->kind, Request::Kind::Focus);  // the first thing on the wire is NOT a hello
        EXPECT_EQ(c.capabilities().mode, SeamlessMode::RegionCarved);
        EXPECT_EQ(c.sendKey(1, KeyInput{0x61, true, 0}).error().code, ErrorCode::Unsupported);
        EXPECT_EQ(c.setStreamTier(1, StreamTier::Paused).error().code, ErrorCode::Unsupported);
    }
    {  // no sink but input wanted: hello asks for input only.
        FakeAgent agent;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, fast());
        ASSERT_TRUE(c.start());
        const Request ctl = negotiate(agent);
        EXPECT_FALSE(ctl.hello.frames);
        EXPECT_TRUE(ctl.hello.input);
        ASSERT_TRUE(until([&] { return c.capabilities().inputInjection; }));
        EXPECT_EQ(c.capabilities().mode, SeamlessMode::RegionCarved);
        EXPECT_EQ(c.setStreamTier(5, StreamTier::Paused).error().code, ErrorCode::Unsupported);
    }
    {  // v1 agent (no max_version) with a sink: old agents keep working, RegionCarved.
        FakeAgent agent;
        RecordingSink sink;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, fast());
        c.setFrameSink(&sink);
        ASSERT_TRUE(c.start());
        agent.accept();
        Hello v1 = helloV2();
        v1.maxVersion = 1;
        agent.say(encode(v1));
        ASSERT_TRUE(until([&] { return c.state() == AgentConnectionState::Connected; }));
        ASSERT_TRUE(c.focus(1));
        auto first = parseRequest(agent.readLine());
        ASSERT_TRUE(first);
        EXPECT_EQ(first->kind, Request::Kind::Focus);
        EXPECT_EQ(c.capabilities().mode, SeamlessMode::RegionCarved);
        EXPECT_FALSE(c.capabilities().inputInjection);
    }
    {  // agent that refuses frames in its ack: RegionCarved with the reason listed.
        FakeAgent agent;
        RecordingSink sink;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, fast());
        c.setFrameSink(&sink);
        ASSERT_TRUE(c.start());
        negotiate(agent, false);
        ASSERT_TRUE(until([&] { return c.capabilities().inputInjection; }));
        const auto caps = c.capabilities();
        EXPECT_EQ(caps.mode, SeamlessMode::RegionCarved);
        bool noted = false;
        for (const auto& l : caps.limits)
            noted = noted || l.find("per-window capture") != std::string::npos;
        EXPECT_TRUE(noted);
    }
}

TEST(AgentClientV2, HostileFrameChannelDropsTheConnectionAndFallsBackToRegionCarved) {
    auto rawFrame = [](std::uint64_t window, std::uint32_t generation, std::uint16_t w, std::uint16_t h,
                       std::uint16_t flags, std::uint16_t rx, std::uint16_t rw, const std::string& data,
                       std::uint8_t enc) {
        std::string p;
        auto p16 = [&](unsigned v) {
            p.push_back(static_cast<char>(v & 0xff));
            p.push_back(static_cast<char>(v >> 8));
        };
        auto p32 = [&](unsigned v) {
            p16(v & 0xffff);
            p16(v >> 16);
        };
        p32(static_cast<unsigned>(window));
        p32(0);
        p32(generation);
        p16(w);
        p16(h);
        p16(flags);
        p16(1);
        p16(rx);
        p16(0);
        p16(rw);
        p16(1);
        p.push_back(static_cast<char>(enc));
        p.append(3, '\0');
        p32(static_cast<unsigned>(data.size()));
        p += data;
        std::string m;
        m += static_cast<char>(kBinaryMagic0);
        m += static_cast<char>(kBinaryMagic1);
        m += '\1';
        m += '\0';
        const auto n = static_cast<unsigned>(p.size());
        m.push_back(static_cast<char>(n & 0xff));
        m.push_back(static_cast<char>((n >> 8) & 0xff));
        m.push_back(static_cast<char>((n >> 16) & 0xff));
        m.push_back(static_cast<char>(n >> 24));
        return m + p;
    };
    const std::string good = solid(5, 2, 20, 10, Rect{0, 0, 20, 10}, 1, kFrameKeyframe);
    std::string oversized;
    oversized += static_cast<char>(kBinaryMagic0);
    oversized += static_cast<char>(kBinaryMagic1);
    oversized += '\1';
    oversized += '\0';
    oversized += std::string("\xff\xff\xff\x7f", 4);
    const std::vector<std::pair<const char*, std::string>> attacks = {
        {"rect outside the window", rawFrame(5, 1, 20, 10, kFrameKeyframe | kFrameEnd, 19, 2, std::string(8, 'x'), 0)},
        {"window larger than the cap",
         rawFrame(5, 1, 60000, 60000, kFrameKeyframe | kFrameEnd, 0, 1, std::string(4, 'x'), 0)},
        {"garbage zlib", rawFrame(5, 1, 20, 10, kFrameKeyframe | kFrameEnd, 0, 20, std::string(50, 'x'), 1)},
        {"generation going backwards", good + solid(5, 1, 20, 10, Rect{0, 0, 20, 10}, 1, kFrameKeyframe)},
        {"size change without a new generation", good + solid(5, 2, 21, 10, Rect{0, 0, 1, 1}, 1, 0)},
        {"binary message over the size cap", oversized},
        {"bad binary header", std::string("\xf5XYZ\0\0\0\0", 8)},
    };
    for (const auto& [name, attack] : attacks) {
        FakeAgent agent;
        RecordingSink sink;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, fast());
        c.setFrameSink(&sink);
        ASSERT_TRUE(c.start());
        const Request first = negotiate(agent);
        EXPECT_TRUE(first.hello.frames) << name;
        ASSERT_TRUE(until([&] { return c.windows().size() == 2; })) << name;
        agent.say(attack);
        ASSERT_TRUE(until([&] { return c.state() != AgentConnectionState::Connected; })) << name;
        EXPECT_TRUE(until([&] { return c.streams().empty(); })) << name;
        // On reconnect the client no longer asks for frames: region carving, with the reason shown.
        const Request second = negotiate(agent);
        EXPECT_FALSE(second.hello.frames) << name;
        ASSERT_TRUE(until([&] { return c.capabilities().inputInjection; })) << name;
        const auto caps = c.capabilities();
        EXPECT_EQ(caps.mode, SeamlessMode::RegionCarved) << name;
        bool noted = false;
        for (const auto& l : caps.limits)
            noted = noted || l.find("frame-channel error") != std::string::npos;
        EXPECT_TRUE(noted) << name;
    }
}

TEST(AgentClientV2, BinaryBeforeNegotiationAndUnrequestedFramesAreProtocolErrors) {
    {  // binary bytes without a hello_ack are just an invalid line
        FakeAgent agent;
        RecordingSink sink;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, fast());
        c.setFrameSink(&sink);
        ASSERT_TRUE(c.start());
        agent.accept();
        agent.say(encode(helloV2()) + solid(5, 1, 20, 10, Rect{0, 0, 20, 10}, 1, kFrameKeyframe) + "\n");
        ASSERT_TRUE(until([&] {
            return c.state() == AgentConnectionState::Backoff || c.state() == AgentConnectionState::Connecting;
        }));
        EXPECT_EQ(sink.get(5).resizes, 0);
    }
    {  // an agent may not switch frames on when the controller did not ask (no sink)
        FakeAgent agent;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, fast());
        ASSERT_TRUE(c.start());
        agent.accept();
        agent.say(encode(helloV2()));
        auto req = parseRequest(agent.readLine());
        ASSERT_TRUE(req);
        HelloAck ack;
        ack.req = req->req;
        ack.frames = true;
        agent.say(encode(ack));
        ASSERT_TRUE(until([&] { return c.state() != AgentConnectionState::Connected; }));
    }
    {  // a sink that supplies no buffer: the stream is tracked but nothing is decoded or written
        FakeAgent agent;
        RecordingSink sink;
        sink.refuse = true;
        AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, fast());
        c.setFrameSink(&sink);
        ASSERT_TRUE(c.start());
        negotiate(agent);
        ASSERT_TRUE(until([&] { return c.windows().size() == 2; }));
        agent.say(solid(5, 1, 20, 10, Rect{0, 0, 20, 10}, 0x77, kFrameKeyframe));
        ASSERT_TRUE(until([&] { return sink.get(5).frames == 1; }));
        EXPECT_TRUE(sink.get(5).damage.empty());
        EXPECT_EQ(sink.get(5).px[0], std::byte{0});
    }
}

TEST(AgentClientV2, ExplicitRefusalIsReportedAndInputOwnershipCanArriveLater) {
    FakeAgent agent;
    RecordingSink sink;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), {}, {}, fast());
    c.setFrameSink(&sink);
    ASSERT_TRUE(c.start());
    std::vector<AgentClientEvent> ev;

    // 1. The agent is full: a hello with an error token is a refusal, not a session.
    agent.accept();
    Hello busy = helloV2();
    busy.mode = SeamlessMode::Unsupported;
    busy.caps.clear();
    busy.error = "busy";
    busy.reason = "too many controllers are connected to this agent (limit 4)";
    agent.say(encode(busy));
    auto refused = [&] {
        for (const auto& e : ev)
            if (auto* s = std::get_if<ConnectionChanged>(&e))
                if (s->error.code == ErrorCode::Unavailable && s->error.message.find("refused") != std::string::npos &&
                    s->error.message.find("too many controllers") != std::string::npos)
                    return true;
        return false;
    };
    ASSERT_TRUE(pump(c, ev, refused));
    for (const auto& e : ev) {
        if (auto* s = std::get_if<ConnectionChanged>(&e)) {
            EXPECT_NE(s->state, AgentConnectionState::Connected);
        }
    }
    agent.hangup();

    // 2. Reconnect as an observer: frames yes, input owned by somebody else (said with a reason).
    agent.accept();
    DesktopSnapshot s;
    s.desktopWidth = 800;
    s.desktopHeight = 600;
    s.windows = {win(5, "five")};
    agent.say(encode(helloV2()) + encode(s));
    auto req = parseRequest(agent.readLine());
    ASSERT_TRUE(req);
    ASSERT_EQ(req->kind, Request::Kind::Hello);
    EXPECT_TRUE(req->hello.input);
    HelloAck ack;
    ack.req = req->req;
    ack.frames = true;
    ack.encoding = PixelEncoding::Zlib;
    ack.input = false;
    ack.reason = "input is owned by another controller";
    agent.say(encode(ack));
    ASSERT_TRUE(until([&] {
        const auto caps = c.capabilities();
        return caps.mode == SeamlessMode::RegionCarved && !caps.limits.empty() &&
               caps.limits.back().find("owned by another controller") != std::string::npos;
    }));
    EXPECT_FALSE(c.capabilities().inputInjection);
    EXPECT_EQ(c.sendKey(5, KeyInput{0x61, true, 0}).error().code, ErrorCode::Unsupported);
    EXPECT_TRUE(c.setStreamTier(5, StreamTier::Visible)) << "an observer still controls its own streams";

    // 3. The owner left: the agent promotes this connection.
    agent.say(encode(InputOwner{true, {}}));
    ASSERT_TRUE(until([&] { return c.capabilities().inputInjection; }));
    EXPECT_TRUE(c.sendKey(5, KeyInput{0x61, true, 0}));
    for (const auto& l : c.capabilities().limits)
        EXPECT_EQ(l.find("Input injection"), std::string::npos) << l;
    c.stop();
}
