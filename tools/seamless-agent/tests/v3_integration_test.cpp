// Integration (Xvfb + openbox + remotewm-seamless-agent, label: integration) of protocol v3 (ADR 0010) with TWO
// controller connections ("clients" with an identity) driven through AgentClient:
//  - both inject input; the remote focus follows the addressed window, focus_owner and the per-window
//    focus_client are attributed to the client that caused the change, "" when the endpoint did it itself;
//  - a modifier one client holds never leaks into the other's typing, and nothing stays down;
//  - presence follows connects and disconnects;
//  - maximise / restore / resize / fullscreen are shared state both clients see;
//  - window metadata, icons, the desktop-entry catalogue, launch by id (a real app whose window then appears),
//    and host statistics;
//  - a v1/v2 connection next to all of this sees exactly the v2 wire.
#include <sys/socket.h>
#include <sys/un.h>
#include <xcb/xcb.h>

#include <cstring>
#include <set>

#include "per_window_fixture.h"

using namespace remotewm::seamless;
using namespace remotewm::seamless::testing_support;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::uint32_t kShiftL = 0xffe1;

struct Probe {
    xcb_connection_t* c = nullptr;
    explicit Probe(const std::string& display) { c = xcb_connect(display.c_str(), nullptr); }
    ~Probe() {
        if (c)
            xcb_disconnect(c);
    }
    bool ok() const { return c && !xcb_connection_has_error(c); }
    int keysDown() const {
        xcb_query_keymap_reply_t* r = xcb_query_keymap_reply(c, xcb_query_keymap(c), nullptr);
        if (!r)
            return -1;
        int n = 0;
        for (std::uint8_t b : r->keys)
            n += __builtin_popcount(b);
        std::free(r);
        return n;
    }
    xcb_atom_t atom(const char* name) const {
        xcb_intern_atom_reply_t* r = xcb_intern_atom_reply(
            c, xcb_intern_atom(c, 0, static_cast<std::uint16_t>(std::strlen(name)), name), nullptr);
        const xcb_atom_t a = r ? r->atom : 0;
        std::free(r);
        return a;
    }
    void set32(RemoteWindowId win, const char* prop, xcb_atom_t type, const std::vector<std::uint32_t>& v) const {
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, static_cast<xcb_window_t>(win), atom(prop), type, 32,
                            static_cast<std::uint32_t>(v.size()), v.data());
        xcb_flush(c);
    }
    void setText(RemoteWindowId win, const char* prop, const std::string& v) const {
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, static_cast<xcb_window_t>(win), atom(prop), XCB_ATOM_STRING, 8,
                            static_cast<std::uint32_t>(v.size()), v.data());
        xcb_flush(c);
    }
    void remove(RemoteWindowId win, const char* prop) const {
        xcb_delete_property(c, static_cast<xcb_window_t>(win), atom(prop));
        xcb_flush(c);
    }
};

// One v3 client: an AgentClient with an identity plus everything it has reported so far.
struct Ctl {
    std::unique_ptr<AgentClient> c;
    std::vector<AgentClientEvent> events;
    std::string id;

    void drain() {
        for (auto& e : c->drainEvents())
            events.push_back(std::move(e));
    }
    std::optional<TrackedWindow> find(const std::string& title) const {
        for (const auto& t : c->windows())
            if (t.window.title == title)
                return t;
        return std::nullopt;
    }
    std::optional<TrackedWindow> byId(RemoteWindowId id_) const {
        for (const auto& t : c->windows())
            if (t.window.id == id_)
                return t;
        return std::nullopt;
    }
    std::optional<RequestResult> result(std::uint64_t req) const {
        for (const auto& e : events)
            if (auto* r = std::get_if<RequestCompleted>(&e))
                if (r->result.req == req)
                    return r->result;
        return std::nullopt;
    }
    template <typename T>
    const T* last() const {
        for (auto it = events.rbegin(); it != events.rend(); ++it)
            if (auto* p = std::get_if<T>(&*it))
                return p;
        return nullptr;
    }
    template <typename T>
    int count() const {
        int n = 0;
        for (const auto& e : events)
            n += std::holds_alternative<T>(e);
        return n;
    }
};

class V3Fixture : public PerWindowFixture {
protected:
    void TearDown() override {
        a_.c.reset();
        b_.c.reset();
        PerWindowFixture::TearDown();
        if (!dataDir_.empty())
            (void)!std::system(("rm -rf '" + dataDir_ + "'").c_str());
        unsetenv("XDG_DATA_HOME");
        unsetenv("XDG_DATA_DIRS");
    }

    Ctl client(const std::string& id, const std::string& name, const std::string& color) {
        AgentClientOptions o;
        o.backoffInitialMs = 50;
        o.backoffMaxMs = 200;
        o.client = {id, name, color};
        o.maxProtocolVersion = 3;  // these tests pin the v3 behaviour (v4 is covered in dnd_integration_test)
        Ctl ctl;
        ctl.id = id;
        ctl.c = std::make_unique<AgentClient>(AgentEndpoint::unixSocket(sock_), remotewm::SessionId::generate(),
                                              remotewm::EndpointId::generate(), o);
        EXPECT_TRUE(ctl.c->start());
        return ctl;
    }
    // Agent + clients A ("client-a") and B ("client-b"), both on protocol v3 and aware of each other.
    void connectBoth() {
        startSocketAgent();
        a_ = client("client-a", "Laptop", "#3366cc");
        ASSERT_TRUE(wait([&] { return a_.c->protocolVersion() == 3; })) << "A did not negotiate v3";
        b_ = client("client-b", "Home desktop", "#cc3333");
        ASSERT_TRUE(wait([&] {
            return b_.c->protocolVersion() == 3 && a_.c->presence().size() == 2 && b_.c->presence().size() == 2;
        })) << "presence: A sees "
            << a_.c->presence().size() << ", B sees " << b_.c->presence().size();
    }
    bool wait(const std::function<bool()>& pred, int timeoutMs = 10000) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            if (a_.c)
                a_.drain();
            if (b_.c)
                b_.drain();
            if (pred())
                return true;
            if (Clock::now() >= deadline)
                return false;
            (a_.c ? a_.c : b_.c)->waitForEvents(15);
        }
    }
    void ok(Ctl& ctl, const remotewm::Result<std::uint64_t>& req, const char* what) {
        ASSERT_TRUE(req) << what << ": " << req.error().message;
        ASSERT_TRUE(wait([&] { return ctl.result(*req).has_value(); })) << what << ": no result";
        EXPECT_TRUE(ctl.result(*req)->ok) << what << ": " << ctl.result(*req)->error;
    }
    std::string error(Ctl& ctl, const remotewm::Result<std::uint64_t>& req) {
        if (!req)
            return "local: " + req.error().message;
        if (!wait([&] { return ctl.result(*req).has_value(); }))
            return "no result";
        return ctl.result(*req)->ok ? "ok" : ctl.result(*req)->error;
    }
    void tap(Ctl& ctl, RemoteWindowId id, std::uint32_t keysym) {
        ok(ctl, ctl.c->sendKey(id, KeyInput{keysym, true, 0}), "key down");
        ok(ctl, ctl.c->sendKey(id, KeyInput{keysym, false, 0}), "key up");
    }
    void typeText(Ctl& ctl, RemoteWindowId id, const std::string& text) {
        for (char ch : text)
            tap(ctl, id, static_cast<std::uint32_t>(static_cast<unsigned char>(ch)));
    }
    void terminal(const std::string& title, const std::string& geometry, const std::string& file) {
        clients_.push_back(spawn({"env", "LC_ALL=C", "xterm", "-T", title, "-geometry", geometry, "+u8", "+lc", "+sb",
                                  "-e", "sh", "-c", "stty -icanon -echo min 1 time 0; cat > " + file + "; sleep 600"},
                                 display_));  // byte by byte, no line buffering
    }
    bool fileIs(const std::string& file, const std::string& want) {
        return wait([&] { return slurp(file) == want; }, 8000);
    }
    std::string both() const {
        std::string s;
        for (const Ctl* ctl : {&a_, &b_}) {
            if (!ctl->c)
                continue;
            s += ctl->id + " (v" + std::to_string(ctl->c->protocolVersion()) + ", focus owner " +
                 std::to_string(ctl->c->focusOwner().id) + " by '" + ctl->c->focusOwner().client + "'):\n";
            for (const auto& t : ctl->c->windows())
                s += "  " + std::to_string(t.window.id) + " '" + t.window.title + "' " +
                     std::to_string(t.window.rect.w) + "x" + std::to_string(t.window.rect.h) +
                     (t.window.state.focused ? " focused" : "") + (t.window.state.maximised ? " maximised" : "") +
                     (t.window.state.fullscreen ? " fullscreen" : "") + " class=" + t.window.wmClass + "/" +
                     t.window.wmInstance + " desktop=" + t.window.desktopFile +
                     " icon=" + std::to_string(t.window.iconSerial) + " focus_client='" + t.window.focusClient + "'\n";
        }
        return s;
    }
    // A private XDG data tree so the catalogue is exactly what the test wrote. Must precede startSocketAgent().
    void useDataDir() {
        dataDir_ = ::testing::TempDir() + "/remotewm_v3_data_" + std::to_string(getpid());
        (void)!std::system(("rm -rf '" + dataDir_ + "' && mkdir -p '" + dataDir_ + "/home/applications' '" + dataDir_ +
                            "/sys/applications/sub' '" + dataDir_ + "/sys/icons/hicolor/128x128/apps' '" + dataDir_ +
                            "/sys/icons/hicolor/32x32/apps' '" + dataDir_ + "/out'")
                               .c_str());
        setenv("XDG_DATA_HOME", (dataDir_ + "/home").c_str(), 1);
        setenv("XDG_DATA_DIRS", (dataDir_ + "/sys:" + dataDir_ + "/does-not-exist").c_str(), 1);
    }
    void entry(const std::string& relPath, const std::string& body) {
        std::ofstream(dataDir_ + "/" + relPath) << "[Desktop Entry]\n" << body;
    }

    Ctl a_, b_;
    std::string dataDir_;
};

// A connection that never says hello (v1) or says the v2 hello: collects every line it is sent.
struct RawLines {
    int fd = -1;
    LineFramer framer;
    std::vector<std::string> lines;
    ~RawLines() {
        if (fd >= 0)
            ::close(fd);
    }
    bool open(const std::string& path) {
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, path.c_str(), std::min(path.size(), sizeof sa.sun_path - 1));
        return ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
    }
    void send(const std::string& line) {
        EXPECT_EQ(::write(fd, line.data(), line.size()), static_cast<ssize_t>(line.size()));
    }
    void pump(int ms) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
        for (;;) {
            while (auto l = framer.next())
                lines.push_back(*l);
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0)
                return;
            pollfd p{fd, POLLIN, 0};
            if (poll(&p, 1, static_cast<int>(left)) <= 0)
                continue;
            char buf[65536];
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0)
                return;
            (void)framer.feed(std::string_view(buf, static_cast<std::size_t>(n)));
        }
    }
    bool any(const std::string& needle) const {
        return std::any_of(lines.begin(), lines.end(),
                           [&](const std::string& l) { return l.find(needle) != std::string::npos; });
    }
};

}  // namespace

TEST_F(V3Fixture, TwoClientsBothInjectFocusOwnerIsAttributedAndPresenceFollowsDisconnect) {
    const std::string leftFile = tempFile("left.bin"), rightFile = tempFile("right.bin");
    terminal("left", "40x8+40+40", leftFile);
    terminal("right", "40x8+40+320", rightFile);
    usleep(900 * 1000);
    Probe probe(display_);
    ASSERT_TRUE(probe.ok());
    connectBoth();
    ASSERT_TRUE(wait([&] { return a_.find("left") && a_.find("right") && b_.find("left") && b_.find("right"); }))
        << both();
    const RemoteWindowId left = a_.find("left")->window.id, right = a_.find("right")->window.id;

    // Presence: both know both, each knows which one it is, both may inject.
    for (Ctl* ctl : {&a_, &b_}) {
        const auto p = ctl->c->presence();
        ASSERT_EQ(p.size(), 2u);
        int selves = 0;
        for (const auto& c : p) {
            EXPECT_TRUE(c.input) << c.id;
            if (c.self) {
                ++selves;
                EXPECT_EQ(c.id, ctl->id);
            }
        }
        EXPECT_EQ(selves, 1);
        EXPECT_EQ(p[0].id, "client-a");
        EXPECT_EQ(p[1].name, "Home desktop");
        EXPECT_EQ(p[1].color, "#cc3333");
        const auto caps = ctl->c->capabilities();
        EXPECT_TRUE(caps.inputInjection && caps.multiInput && caps.presence && caps.windowMeta)
            << "input is not exclusive in v3";
        EXPECT_EQ(caps.protocolVersion, 3);
    }

    // focusOwner() is updated just before its FocusOwnerChanged event is queued: wait for the events too.
    auto eventSays = [](const Ctl& ctl, RemoteWindowId win, const std::string& who) {
        const auto* e = ctl.last<FocusOwnerChanged>();
        return e && e->window == win && e->client == who;
    };
    auto ownerIs = [&](RemoteWindowId win, const std::string& who) {
        return wait(
            [&] {
                return a_.c->focusOwner() == FocusOwner{win, who} && b_.c->focusOwner() == FocusOwner{win, who} &&
                       eventSays(a_, win, who) && eventSays(b_, win, who) && a_.byId(win) && b_.byId(win) &&
                       a_.byId(win)->window.focusClient == who && b_.byId(win)->window.focusClient == who &&
                       a_.byId(win)->window.state.focused;
            },
            6000);
    };

    // A types into "left": the focus goes there and belongs to A - for both clients.
    typeText(a_, left, "abc");
    EXPECT_TRUE(fileIs(leftFile, "abc")) << slurp(leftFile);
    ASSERT_TRUE(ownerIs(left, "client-a")) << both();
    ASSERT_NE(a_.last<FocusOwnerChanged>(), nullptr);
    EXPECT_TRUE(a_.last<FocusOwnerChanged>()->self);
    EXPECT_FALSE(b_.last<FocusOwnerChanged>()->self);

    // B types into "right": the focus flips to B's window; "left" stays marked as A's.
    typeText(b_, right, "xyz");
    EXPECT_TRUE(fileIs(rightFile, "xyz")) << slurp(rightFile);
    ASSERT_TRUE(ownerIs(right, "client-b")) << both();
    EXPECT_TRUE(b_.last<FocusOwnerChanged>()->self);
    EXPECT_EQ(a_.byId(left)->window.focusClient, "client-a")
        << "the window A last focused keeps A's mark while unfocused";
    EXPECT_EQ(b_.byId(left)->window.focusClient, "client-a");
    EXPECT_FALSE(a_.byId(left)->window.state.focused);

    // An explicit focus request is attributed too.
    ok(a_, a_.c->focus(left), "focus left");
    ASSERT_TRUE(ownerIs(left, "client-a")) << both();

    // B clicks into the window A is focused on: last writer wins, the focus changes hands without moving.
    ok(b_, b_.c->sendPointer(left, PointerInput{PointerInput::Action::ButtonDown, 20, 20, 1}), "B button down");
    ok(b_, b_.c->sendPointer(left, PointerInput{PointerInput::Action::ButtonUp, 20, 20, 1}), "B button up");
    ASSERT_TRUE(ownerIs(left, "client-b")) << both();
    typeText(b_, left, "d");
    EXPECT_TRUE(fileIs(leftFile, "abcd")) << slurp(leftFile);

    // No stuck or leaking modifiers across clients: A holds Shift (never releases it), then B types.
    ok(a_, a_.c->sendKey(left, KeyInput{kShiftL, true, 0, 50}), "A shift down");
    ASSERT_TRUE(ownerIs(left, "client-a")) << both();
    EXPECT_EQ(probe.keysDown(), 1) << "A's Shift is held";
    typeText(b_, left, "q");
    EXPECT_TRUE(fileIs(leftFile, "abcdq")) << "B's key was typed with A's Shift: " << slurp(leftFile);
    EXPECT_EQ(probe.keysDown(), 0) << "A's Shift was released when B took the keyboard";
    ok(a_, a_.c->sendKey(left, KeyInput{kShiftL, false, 0, 50}), "A's late shift up is harmless");
    EXPECT_EQ(probe.keysDown(), 0);
    typeText(a_, left, "r");
    EXPECT_TRUE(fileIs(leftFile, "abcdqr")) << slurp(leftFile);
    ASSERT_TRUE(ownerIs(left, "client-a")) << both();

    // A drag in progress is not disturbed by the other client's pointer; its button-down takes over.
    ok(a_, a_.c->sendPointer(left, PointerInput{PointerInput::Action::ButtonDown, 30, 30, 1}), "A button down");
    EXPECT_EQ(error(b_, b_.c->sendPointer(right, PointerInput{PointerInput::Action::Wheel, 10, 10, 0, 0, 1})),
              "pointer_busy");
    ok(b_, b_.c->sendPointer(right, PointerInput{PointerInput::Action::ButtonDown, 10, 10, 1}), "B takes the pointer");
    ok(b_, b_.c->sendPointer(right, PointerInput{PointerInput::Action::ButtonUp, 10, 10, 1}), "B button up");
    ok(a_, a_.c->sendPointer(left, PointerInput{PointerInput::Action::ButtonUp, 30, 30, 1}),
       "A's late button up is harmless");
    ASSERT_TRUE(ownerIs(right, "client-b")) << both();

    // The endpoint itself moves the focus (a new window is mapped and focused by the WM): nobody's.
    clients_.push_back(spawn({"xterm", "-T", "third", "-geometry", "30x5+500+40", "-e", "sleep", "600"}, display_));
    ASSERT_TRUE(wait([&] { return a_.find("third") && a_.find("third")->window.state.focused; })) << both();
    const RemoteWindowId third = a_.find("third")->window.id;
    ASSERT_TRUE(ownerIs(third, "")) << both();
    EXPECT_FALSE(a_.last<FocusOwnerChanged>()->self);
    EXPECT_EQ(a_.byId(right)->window.focusClient, "client-b");

    // B leaves while holding a key: presence shrinks, B's marks disappear, nothing stays down.
    ok(b_, b_.c->sendKey(right, KeyInput{kShiftL, true, 0, 50}), "B shift down");
    ASSERT_TRUE(ownerIs(right, "client-b")) << both();
    EXPECT_EQ(probe.keysDown(), 1);
    b_.c.reset();
    ASSERT_TRUE(wait([&] { return a_.c->presence().size() == 1; })) << "presence did not follow B's disconnect";
    EXPECT_TRUE(a_.c->presence()[0].self);
    EXPECT_EQ(a_.c->presence()[0].id, "client-a");
    ASSERT_TRUE(wait([&] {
        return a_.c->focusOwner() == FocusOwner{right, ""} && a_.byId(right)->window.focusClient.empty() &&
               a_.byId(left)->window.focusClient == "client-a";
    })) << both();
    EXPECT_TRUE(wait([&] { return probe.keysDown() == 0; }, 3000)) << "B's Shift stayed down after it disconnected";

    // B comes back (a reconnect): it is told everything again.
    b_ = client("client-b", "Home desktop", "#cc3333");
    ASSERT_TRUE(wait(
        [&] { return b_.c->protocolVersion() == 3 && a_.c->presence().size() == 2 && b_.c->presence().size() == 2; }));
    ASSERT_TRUE(wait([&] {
        return b_.byId(left) && b_.byId(left)->window.focusClient == "client-a" &&
               b_.c->focusOwner() == FocusOwner{right, ""};
    })) << both();
}

TEST_F(V3Fixture, MaximiseRestoreResizeAndFullscreenAreSharedStateBothClientsSee) {
    clients_.push_back(spawn({"xterm", "-T", "shared", "-geometry", "80x24+100+100", "-e", "sleep", "600"}, display_));
    usleep(900 * 1000);
    connectBoth();
    // (The v3 metadata arrives with the snapshot that follows the hello_ack.)
    ASSERT_TRUE(wait([&] {
        return a_.find("shared") && b_.find("shared") && a_.find("shared")->window.hints.inc.w > 0 &&
               b_.find("shared")->window.hints.inc.w > 0;
    })) << both();
    const RemoteWindowId win = a_.find("shared")->window.id;
    const SizeHints hints = a_.find("shared")->window.hints;
    EXPECT_GT(hints.inc.w, 1) << "xterm resizes in character cells";
    EXPECT_GT(hints.inc.h, 1);
    EXPECT_EQ(b_.find("shared")->window.hints, hints);
    const Point origin{a_.find("shared")->window.rect.x, a_.find("shared")->window.rect.y};

    auto bothSee = [&](const std::function<bool(const RemoteWindow&)>& pred) {
        return wait(
            [&] { return a_.byId(win) && b_.byId(win) && pred(a_.byId(win)->window) && pred(b_.byId(win)->window); },
            6000);
    };
    auto sized = [](Size s) { return [s](const RemoteWindow& w) { return w.rect.w == s.w && w.rect.h == s.h; }; };

    // Resize: size only, size hints honoured, position untouched.
    const Size want = constrainSize(hints, Size{503, 307});
    EXPECT_NE(want, (Size{503, 307})) << "the test size should not happen to be a multiple of the cell size";
    EXPECT_GT(want.w, 503 - hints.inc.w);
    ok(a_, a_.c->resize(win, Size{503, 307}), "resize");
    ASSERT_TRUE(bothSee(sized(want))) << both();
    EXPECT_EQ(a_.byId(win)->window.rect.x, origin.x);
    EXPECT_EQ(a_.byId(win)->window.rect.y, origin.y);
    EXPECT_FALSE(a_.byId(win)->window.state.maximised);

    // Maximise with a work area larger than the endpoint: the WM's own maximisation.
    ok(a_, a_.c->maximise(win, Size{4000, 3000}), "maximise (large work area)");
    ASSERT_TRUE(bothSee([](const RemoteWindow& w) { return w.state.maximised && w.rect.w > 1100 && w.rect.h > 650; }))
        << both();
    EXPECT_LE(a_.byId(win)->window.rect.w, 1280);
    // ... which the OTHER client undoes: back to the size from before.
    ok(b_, b_.c->restore(win), "restore");
    ASSERT_TRUE(bothSee([&](const RemoteWindow& w) {
        return !w.state.maximised && w.rect.w == want.w && w.rect.h == want.h;
    })) << both();

    // Maximise for a client whose work area is smaller than the endpoint's: no larger than that work area,
    // and still reported as maximised to everybody.
    const Size smallArea{640, 420};
    ok(b_, b_.c->maximise(win, smallArea), "maximise (small work area)");
    ASSERT_TRUE(bothSee([&](const RemoteWindow& w) {
        return w.state.maximised && w.rect.w <= smallArea.w && w.rect.h <= smallArea.h;
    })) << both();
    const RemoteWindow small = a_.byId(win)->window;
    EXPECT_GT(small.rect.w, smallArea.w - hints.inc.w - 40) << "as large as the work area allows";
    EXPECT_GT(small.rect.h, smallArea.h - hints.inc.h - 60);
    EXPECT_GE(small.rect.x - small.frame.left, 0);
    EXPECT_GE(small.rect.y - small.frame.top, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));  // the state is stable, not a transient
    a_.drain();
    EXPECT_TRUE(a_.byId(win)->window.state.maximised);
    ok(a_, a_.c->restore(win), "restore (agent-side)");
    ASSERT_TRUE(bothSee([&](const RemoteWindow& w) {
        return !w.state.maximised && w.rect.w == want.w && w.rect.h == want.h;
    })) << both();
    ok(a_, a_.c->restore(win), "restore of a window that is not maximised is a no-op");

    // A shared resize ends the maximised state.
    ok(b_, b_.c->maximise(win, smallArea), "maximise again");
    ASSERT_TRUE(bothSee([](const RemoteWindow& w) { return w.state.maximised; })) << both();
    const Size third = constrainSize(hints, Size{360, 240});
    ok(a_, a_.c->resize(win, Size{360, 240}), "resize while maximised");
    ASSERT_TRUE(bothSee([&](const RemoteWindow& w) {
        return !w.state.maximised && w.rect.w == third.w && w.rect.h == third.h;
    })) << both();

    // Fullscreen.
    ok(a_, a_.c->setFullscreen(win, true), "fullscreen");
    ASSERT_TRUE(bothSee([](const RemoteWindow& w) { return w.state.fullscreen && w.rect.w >= 1270; })) << both();
    ok(b_, b_.c->setFullscreen(win, false), "unfullscreen");
    ASSERT_TRUE(bothSee([&](const RemoteWindow& w) { return !w.state.fullscreen && w.rect.w == third.w; })) << both();

    // A resize that would push the window off the desktop keeps it reachable (the pointer cannot leave the screen).
    ok(a_, a_.c->moveResize(win, Rect{700, 400, third.w, third.h}), "move (v2 request)");
    ASSERT_TRUE(bothSee([](const RemoteWindow& w) { return w.rect.x == 700 && w.rect.y == 400; })) << both();
    ok(a_, a_.c->resize(win, Size{1000, 600}), "resize beyond the desktop edge");
    ASSERT_TRUE(bothSee([](const RemoteWindow& w) { return w.rect.w > 900 && w.rect.h > 500; })) << both();
    const RemoteWindow big = a_.byId(win)->window;
    EXPECT_LE(big.rect.x + big.rect.w, 1280) << "pulled back inside the 1280x800 desktop";
    EXPECT_LE(big.rect.y + big.rect.h, 800);
    EXPECT_GE(big.rect.x, 0);

    EXPECT_EQ(error(a_, a_.c->maximise(0x7fffff)), "not_found");
    EXPECT_EQ(error(b_, b_.c->resize(0x7fffff, Size{10, 10})), "not_found");
}

TEST_F(V3Fixture, WindowMetadataIconsUrgencyAndHostStats) {
    clients_.push_back(spawn(
        {"xterm", "-T", "meta", "-name", "metaterm", "-geometry", "60x10+60+60", "-e", "sleep", "600"}, display_));
    clients_.push_back(spawn({"xterm", "-T", "other", "-geometry", "30x5+60+400", "-e", "sleep", "600"}, display_));
    usleep(900 * 1000);
    Probe probe(display_);
    ASSERT_TRUE(probe.ok());
    connectBoth();
    ASSERT_TRUE(wait([&] {
        return a_.find("meta") && b_.find("meta") && a_.find("other") && !a_.find("meta")->window.wmClass.empty() &&
               !b_.find("meta")->window.wmClass.empty();
    })) << both();
    const RemoteWindowId win = a_.find("meta")->window.id;
    EXPECT_EQ(a_.find("meta")->window.wmClass, "XTerm");
    EXPECT_EQ(a_.find("meta")->window.wmInstance, "metaterm");
    EXPECT_EQ(a_.find("meta")->window.appId, "XTerm");
    EXPECT_EQ(b_.find("meta")->window.wmInstance, "metaterm");

    // Role, transient-for and urgency set by the application show up for both clients.
    probe.setText(win, "WM_WINDOW_ROLE", "editor-main");
    probe.set32(win, "WM_TRANSIENT_FOR", XCB_ATOM_WINDOW, {static_cast<std::uint32_t>(a_.find("other")->window.id)});
    probe.set32(win, "WM_HINTS", XCB_ATOM_WM_HINTS, {256u | 1u, 1, 0, 0, 0, 0, 0, 0, 0});  // UrgencyHint | InputHint
    for (Ctl* ctl : {&a_, &b_})
        ASSERT_TRUE(wait([&] {
            const auto w = ctl->byId(win);
            return w && w->window.role == "editor-main" && w->window.transientFor == a_.find("other")->window.id &&
                   w->window.state.urgent;
        })) << both();
    probe.set32(win, "WM_HINTS", XCB_ATOM_WM_HINTS, {1u, 1, 0, 0, 0, 0, 0, 0, 0});
    ASSERT_TRUE(wait([&] { return !a_.byId(win)->window.state.urgent && !b_.byId(win)->window.state.urgent; }))
        << both();

    // Icon: a 16x16 and a 128x96 image; the one nearest to 48 px from above is used, scaled into 64x64.
    probe.remove(win, "_NET_WM_ICON");
    ASSERT_TRUE(wait([&] { return a_.byId(win)->window.iconSerial == 0 && b_.byId(win)->window.iconSerial == 0; }))
        << both();
    EXPECT_EQ(error(a_, a_.c->requestIcon(win)), "no_icon");
    auto iconProperty = [](std::uint32_t argb) {
        std::vector<std::uint32_t> v = {16, 16};
        v.insert(v.end(), 16 * 16, 0xff00ff00u);
        v.push_back(128);
        v.push_back(96);
        for (int y = 0; y < 96; ++y)
            for (int x = 0; x < 128; ++x)
                v.push_back(x < 64 ? argb : 0x00000000u);  // left half solid, right half transparent
        return v;
    };
    probe.set32(win, "_NET_WM_ICON", XCB_ATOM_CARDINAL, iconProperty(0xffff0000u));
    ASSERT_TRUE(wait([&] {
        return a_.byId(win)->window.iconSerial != 0 &&
               b_.byId(win)->window.iconSerial == a_.byId(win)->window.iconSerial;
    })) << both();
    const std::uint32_t serial1 = a_.byId(win)->window.iconSerial;
    auto fetch = [&](Ctl& ctl) -> WindowIcon {
        const std::size_t before = static_cast<std::size_t>(ctl.count<WindowIconReceived>());
        const auto req = ctl.c->requestIcon(win);
        EXPECT_TRUE(req);
        if (!req)
            return {};
        EXPECT_TRUE(wait([&] { return ctl.result(*req).has_value(); }));
        EXPECT_EQ(static_cast<std::size_t>(ctl.count<WindowIconReceived>()), before + 1);
        const auto* got = ctl.last<WindowIconReceived>();
        if (!got)
            return {};
        EXPECT_EQ(got->icon.req, *req);
        return got->icon;
    };
    const WindowIcon red = fetch(a_);
    EXPECT_EQ(red.id, win);
    EXPECT_EQ(red.serial, serial1);
    EXPECT_EQ(red.width, 64);
    EXPECT_EQ(red.height, 48);
    ASSERT_EQ(red.argb.size(), 64u * 48u * 4u);
    auto pixel = [](const WindowIcon& i, int x, int y) {
        const std::uint8_t* p =
            i.argb.data() +
            (static_cast<std::size_t>(y) * static_cast<std::size_t>(i.width) + static_cast<std::size_t>(x)) * 4;
        return (std::uint32_t{p[3]} << 24) | (std::uint32_t{p[2]} << 16) | (std::uint32_t{p[1]} << 8) | p[0];
    };
    EXPECT_EQ(pixel(red, 5, 5), 0xffff0000u) << "B,G,R,A byte order, opaque red";
    EXPECT_EQ(pixel(red, 60, 40), 0x00000000u) << "transparent half";
    WindowIcon forB = fetch(b_);
    forB.req = red.req;
    EXPECT_EQ(forB, red) << "both clients get the same icon";
    // The icon changes: a new serial, new pixels.
    probe.set32(win, "_NET_WM_ICON", XCB_ATOM_CARDINAL, iconProperty(0xff0000ffu));
    ASSERT_TRUE(wait([&] {
        return a_.byId(win)->window.iconSerial != serial1 && a_.byId(win)->window.iconSerial != 0;
    })) << both();
    const WindowIcon blue = fetch(a_);
    EXPECT_EQ(blue.serial, a_.byId(win)->window.iconSerial);
    EXPECT_EQ(pixel(blue, 5, 5), 0xff0000ffu);
    // A hostile icon property (sizes that do not match the data) is not an icon.
    probe.set32(win, "_NET_WM_ICON", XCB_ATOM_CARDINAL, {60000, 60000, 1, 2, 3});
    ASSERT_TRUE(wait([&] { return a_.byId(win)->window.iconSerial != blue.serial; })) << both();
    EXPECT_EQ(error(a_, a_.c->requestIcon(win)), "no_icon");

    // Host statistics: only for the client that subscribed, periodically, and they stop on request.
    EXPECT_FALSE(a_.c->hostStats());
    ok(a_, a_.c->subscribeStats(1000), "subscribe");
    ASSERT_TRUE(wait([&] { return a_.count<HostStatsUpdated>() >= 3; }, 6000))
        << "got " << a_.count<HostStatsUpdated>() << " stats messages";
    const HostStats st = *a_.c->hostStats();
    EXPECT_GT(st.cpus, 0u);
    EXPECT_GT(st.memTotal, 64ull << 20);
    EXPECT_LE(st.memAvailable, st.memTotal);
    EXPECT_GT(st.uptimeSeconds, 0u);
    EXPECT_FALSE(st.hostname.empty());
    EXPECT_GE(st.cpuPercent, 0.0);
    EXPECT_LE(st.cpuPercent, 100.0);
    EXPECT_GE(st.load1, 0.0);
    EXPECT_EQ(st.windows, 2u) << "two managed xterms";
    EXPECT_EQ(b_.count<HostStatsUpdated>(), 0) << "B did not subscribe";
    ok(a_, a_.c->subscribeStats(0), "unsubscribe");
    const int seen = a_.count<HostStatsUpdated>();
    wait([] { return false; }, 2300);
    EXPECT_EQ(a_.count<HostStatsUpdated>(), seen) << "stats kept coming after the subscription ended";
}

TEST_F(V3Fixture, CatalogueListsLaunchableEntriesAndLaunchStartsARealAppWhoseWindowAppears) {
    if (!haveProgram("xclock"))
        GTEST_SKIP() << "xclock not installed";
    useDataDir();
    const bool havePng =
        haveProgram("convert") && std::system(("convert -size 128x128 xc:'#ff0000' PNG32:'" + dataDir_ +
                                               "/sys/icons/hicolor/128x128/apps/remotewm-clock.png' && "
                                               "convert -size 32x32 xc:'#0000ff' PNG32:'" +
                                               dataDir_ + "/sys/icons/hicolor/32x32/apps/remotewm-term.png'")
                                                  .c_str()) == 0;
    const std::string out = dataDir_ + "/out";
    entry("sys/applications/remotewm-clock.desktop",
          "Type=Application\nName=RemoteWM Clock\nName[de]=Uhr\nGenericName=Clock\nComment=Shows the "
          "time\nCategories=Utility;Clock;\n"
          "Icon=remotewm-clock\nExec=xclock -name remotewmclock -geometry 160x160+700+80 "
          "%U\nStartupWMClass=remotewmclock\n");
    entry("sys/applications/sub/remotewm-term.desktop",  // id: sub-remotewm-term.desktop
          "Type=Application\nName=A Terminal\nIcon=remotewm-term\nExec=xterm -T \"launched term\" -geometry "
          "30x5+700+300 -e sleep 600\n");
    // The user's copy wins over the system one (same id).
    entry("home/applications/remotewm-clock.desktop",
          "Type=Application\nName=My Clock\nGenericName=Clock\nComment=Shows the time\nCategories=Utility;Clock;\n"
          "Icon=remotewm-clock\nExec=xclock -name remotewmclock -geometry 160x160+700+80 "
          "%U\nStartupWMClass=remotewmclock\n");
    // No shell is involved: this creates one oddly named file and nothing else.
    entry("sys/applications/remotewm-touch.desktop",
          "Type=Application\nName=Touch\nPath=" + out + "\nExec=touch \"a b; \\\\$(touch pwned) >c\" %f 100%%\n");
    // Entries a menu would not show - and that therefore cannot be launched either.
    entry("sys/applications/hidden.desktop", "Type=Application\nName=Hidden\nExec=xclock\nHidden=true\n");
    entry("sys/applications/nodisplay.desktop", "Type=Application\nName=NoDisplay\nExec=xclock\nNoDisplay=true\n");
    entry("sys/applications/missing.desktop",
          "Type=Application\nName=Missing\nExec=xclock\nTryExec=/nonexistent/prog\n");
    entry("sys/applications/noprog.desktop", "Type=Application\nName=NoProg\nExec=remotewm-no-such-program --flag\n");
    entry("sys/applications/link.desktop", "Type=Link\nName=Link\nURL=http://example.invalid/\n");
    entry("sys/applications/gnomeonly.desktop", "Type=Application\nName=GnomeOnly\nExec=xclock\nOnlyShowIn=GNOME;\n");
    entry("sys/applications/badquote.desktop", "Type=Application\nName=BadQuote\nExec=xclock \"unterminated\n");
    // Hidden in the user's directory masks the system entry of the same id.
    entry("sys/applications/masked.desktop", "Type=Application\nName=Masked\nExec=xclock\n");
    entry("home/applications/masked.desktop", "Type=Application\nName=Masked\nExec=xclock\nHidden=true\n");

    connectBoth();
    EXPECT_TRUE(a_.c->capabilities().apps);
    const auto req = a_.c->listApps();
    ASSERT_TRUE(req);
    ASSERT_TRUE(wait([&] { return a_.result(*req).has_value(); }));
    EXPECT_TRUE(a_.result(*req)->ok);
    const auto* listed = a_.last<AppsListed>();
    ASSERT_NE(listed, nullptr);
    EXPECT_EQ(listed->req, *req);
    std::vector<std::string> ids;
    for (const auto& app : listed->apps)
        ids.push_back(app.id);
    EXPECT_EQ(ids, (std::vector<std::string>{"sub-remotewm-term.desktop", "remotewm-clock.desktop",
                                             "remotewm-touch.desktop"}))
        << "sorted by name";
    const AppEntry clock = listed->apps[1], term = listed->apps[0];
    EXPECT_EQ(clock.name, "My Clock");
    EXPECT_EQ(clock.genericName, "Clock");
    EXPECT_EQ(clock.comment, "Shows the time");
    EXPECT_EQ(clock.categories, (std::vector<std::string>{"Utility", "Clock"}));
    if (havePng) {
        EXPECT_EQ(clock.iconFormat, IconFormat::Argb32) << "a 128 px icon is scaled down by the agent";
        EXPECT_EQ(clock.iconWidth, 64);
        EXPECT_EQ(clock.iconHeight, 64);
        ASSERT_EQ(clock.icon.size(), 64u * 64u * 4u);
        EXPECT_EQ(clock.icon[0], 0x00);  // B
        EXPECT_EQ(clock.icon[2], 0xff);  // R
        EXPECT_EQ(clock.icon[3], 0xff);  // A
        EXPECT_EQ(term.iconFormat, IconFormat::Png) << "a small PNG is passed through";
        EXPECT_EQ(term.iconWidth, 32);
        EXPECT_EQ(pngDimensions(term.icon), (Size{32, 32}));
    }

    // Launch by id: the app starts on the endpoint and its window shows up for BOTH clients, matched to its entry.
    ok(b_, b_.c->launchApp("remotewm-clock.desktop"), "launch clock");
    auto launched = [&](Ctl& ctl) -> std::optional<TrackedWindow> {
        for (const auto& t : ctl.c->windows())
            if (t.window.wmInstance == "remotewmclock")
                return t;
        return std::nullopt;
    };
    ASSERT_TRUE(wait([&] { return launched(a_) && launched(b_); }, 15000))
        << "the launched app's window did not appear\n"
        << both();
    EXPECT_EQ(launched(a_)->window.wmClass, "XClock");
    EXPECT_EQ(launched(a_)->window.desktopFile, "remotewm-clock.desktop");
    EXPECT_EQ(launched(b_)->window.desktopFile, "remotewm-clock.desktop");
    EXPECT_EQ(launched(a_)->window.rect.w, 160) << "the Exec arguments were passed (and %U dropped)";
    ok(a_, a_.c->launchApp("sub-remotewm-term.desktop"), "launch terminal");
    ASSERT_TRUE(wait([&] { return a_.find("launched term") && b_.find("launched term"); }, 15000)) << both();

    // Quoting and field codes, without a shell.
    ok(a_, a_.c->launchApp("remotewm-touch.desktop"), "launch touch");
    ASSERT_TRUE(wait([&] { return access((out + "/a b; $(touch pwned) >c").c_str(), F_OK) == 0; }, 5000))
        << "the quoted argument did not arrive as one literal argument (in the entry's Path)";
    EXPECT_EQ(access((out + "/100%").c_str(), F_OK), 0) << "%% is a literal percent sign";
    for (const char* f : {"/pwned", "/c", "/a"})
        EXPECT_NE(access((out + f).c_str(), F_OK), 0) << "something interpreted the Exec line: " << f;

    // Only ids of listed entries can be launched.
    for (const char* id : {"nope.desktop", "hidden.desktop", "nodisplay.desktop", "missing.desktop", "noprog.desktop",
                           "link.desktop", "gnomeonly.desktop", "badquote.desktop", "masked.desktop", "xclock.desktop"})
        EXPECT_EQ(error(a_, a_.c->launchApp(id)), "unknown_app") << id;
    // Not ids at all: refused before anything is sent.
    for (const char* id :
         {"xclock", "../sys/applications/remotewm-clock.desktop", "/usr/bin/xclock", "remotewm-clock.desktop; xclock"})
        EXPECT_FALSE(a_.c->launchApp(id)) << id;

    // A new entry is picked up without restarting the agent.
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    entry("home/applications/later.desktop", "Type=Application\nName=Zz Later\nExec=xclock\n");
    const auto again = b_.c->listApps();
    ASSERT_TRUE(again);
    ASSERT_TRUE(wait([&] { return b_.result(*again).has_value(); }));
    ASSERT_NE(b_.last<AppsListed>(), nullptr);
    ASSERT_EQ(b_.last<AppsListed>()->apps.size(), 4u);
    EXPECT_EQ(b_.last<AppsListed>()->apps.back().id, "later.desktop");
}

TEST_F(V3Fixture, V1AndV2ConnectionsNextToV3ClientsSeeExactlyTheV2Wire) {
    const std::string file = tempFile("compat.bin");
    terminal("compat", "40x8+40+40", file);
    usleep(900 * 1000);
    startSocketAgent();
    // An old controller: AgentClient without an identity speaks v2 and owns input among v2 controllers.
    AgentClientOptions o;
    o.backoffInitialMs = 50;
    client_ = std::make_unique<AgentClient>(AgentEndpoint::unixSocket(sock_), remotewm::SessionId::generate(),
                                            remotewm::EndpointId::generate(), o);
    ASSERT_TRUE(client_->start());
    ASSERT_TRUE(until(
        [&] { return client_->protocolVersion() == 2 && find("compat") && client_->capabilities().inputInjection; }));
    const RemoteWindowId win = find("compat")->window.id;
    a_ = client("client-a", "Laptop", "#3366cc");
    ASSERT_TRUE(wait([&] {
        return a_.c->protocolVersion() == 3 && a_.find("compat") && a_.c->capabilities().inputInjection &&
               !a_.c->presence().empty();
    }));
    EXPECT_EQ(a_.c->presence().size(), 1u) << "v2 controllers have no identity and are not listed";
    RawLines v1;  // never says hello
    RawLines v2;  // says the v2 hello by hand
    ASSERT_TRUE(v1.open(sock_));
    ASSERT_TRUE(v2.open(sock_));
    v2.send("{\"type\":\"hello\",\"req\":1,\"version\":2,\"input\":true}\n");
    v2.send("{\"type\":\"list_apps\",\"req\":2}\n{\"type\":\"maximise\",\"req\":3,\"id\":" + std::to_string(win) +
            "}\n{\"type\":\"subscribe_stats\",\"req\":4,\"interval_ms\":1000}\n");
    v1.send("{\"type\":\"resize\",\"req\":5,\"id\":" + std::to_string(win) +
            ",\"w\":300,\"h\":200}\n{\"type\":\"launch\",\"req\":6,\"app\":\"xterm.desktop\"}\n"
            "{\"type\":\"hello\",\"req\":7,\"version\":3}\n");

    // Everybody types into the same window: v2 owner, v3 client, v2 owner again. All of it arrives in order.
    type(win, 'a');
    typeText(a_, win, "b");
    ASSERT_TRUE(wait([&] { return a_.c->focusOwner() == FocusOwner{win, "client-a"}; })) << both();
    type(win, 'c');
    ASSERT_TRUE(wait([&] { return slurp(file) == "abc"; }, 8000)) << slurp(file);
    ASSERT_TRUE(wait([&] { return a_.c->focusOwner() == FocusOwner{win, ""}; }))
        << "typing by a controller without identity is nobody's focus\n"
        << both();
    EXPECT_TRUE(client_->capabilities().inputInjection);
    EXPECT_FALSE(client_->capabilities().multiInput);
    // v3 state changes while the old connections listen.
    const Rect before = a_.byId(win)->window.rect;
    ok(a_, a_.c->resize(win, Size{420, 260}), "resize");
    ASSERT_TRUE(wait([&] {
        return a_.byId(win)->window.rect != before && find("compat")->window.rect == a_.byId(win)->window.rect;
    }));
    v1.pump(700);
    v2.pump(300);

    for (const RawLines* raw : {&v1, &v2}) {
        ASSERT_GE(raw->lines.size(), 2u);
        EXPECT_NE(raw->lines[0].find("\"max_version\":4"), std::string::npos) << raw->lines[0];
        for (const char* v3only :
             {"\"type\":\"presence\"", "\"type\":\"focus_owner\"", "\"type\":\"icon\"", "\"type\":\"stats\"",
              "\"type\":\"apps\"", "\"focus_client\":", "\"class\":", "\"instance\":", "\"icon\":", "\"desktop_file\":",
              "\"inc\":", "\"min\":", "\"base\":"})
            EXPECT_FALSE(raw->any(v3only)) << v3only << " reached a v1/v2 connection";
        EXPECT_TRUE(raw->any("\"window_changed\"")) << "the shared resize is still visible to old controllers";
    }
    // v3 requests are refused honestly on connections that did not negotiate v3 - and a v3 hello needs an identity.
    EXPECT_TRUE(v2.any("{\"type\":\"hello_ack\",\"req\":1,\"version\":2,"));
    for (const char* r : {"\"req\":2,\"ok\":false,\"error\":\"unsupported_version\"",
                          "\"req\":3,\"ok\":false,\"error\":\"unsupported_version\"",
                          "\"req\":4,\"ok\":false,\"error\":\"unsupported_version\""})
        EXPECT_TRUE(v2.any(r)) << r;
    EXPECT_TRUE(v2.any("\"input\":false")) << "input stays exclusive among v2 controllers";
    for (const char* r :
         {"\"req\":5,\"ok\":false,\"error\":\"hello_required\"", "\"req\":6,\"ok\":false,\"error\":\"hello_required\"",
          "\"req\":0,\"ok\":false,\"error\":\"bad_request\""})
        EXPECT_TRUE(v1.any(r)) << r;
}
