// Integration: rws-seamless-agent against Xvfb + openbox + xterms (needs those binaries; label: integration).
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "rws/seamless/agent_client.h"
#include "rws/seamless/protocol.h"
#include "rws/seamless/tracker.h"

using namespace rws::seamless;

namespace {

pid_t spawn(const std::vector<std::string>& argv, const std::string& display, int in = -1, int out = -1) {
    const pid_t pid = fork();
    if (pid != 0) return pid;
    if (!display.empty()) setenv("DISPLAY", display.c_str(), 1);
    if (in >= 0) dup2(in, STDIN_FILENO);
    const int nul = open("/dev/null", O_WRONLY);
    dup2(out >= 0 ? out : nul, STDOUT_FILENO);
    if (!getenv("RWS_TEST_VERBOSE")) dup2(nul, STDERR_FILENO);
    for (int fd = 3; fd < 256; ++fd) close(fd);
    std::vector<char*> args;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    execvp(args[0], args.data());
    _exit(127);
}

void reap(pid_t pid) {
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        if (waitpid(pid, nullptr, WNOHANG) != 0) return;
        usleep(20000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
}

bool haveProgram(const char* name) {
    return std::system((std::string("command -v ") + name + " >/dev/null 2>&1").c_str()) == 0;
}

class AgentFixture : public ::testing::Test {
protected:
    void SetUp() override {
        for (const char* p : {"Xvfb", "openbox", "xterm"})
            if (!haveProgram(p)) GTEST_SKIP() << p << " not installed";
        int displayPipe[2];
        ASSERT_EQ(pipe(displayPipe), 0);
        // -displayfd picks a free display number and tells us once the server is ready.
        const pid_t pid = fork();
        if (pid == 0) {
            dup2(displayPipe[1], 3);
            for (int fd = 4; fd < 256; ++fd) close(fd);
            const int nul = open("/dev/null", O_WRONLY);
            dup2(nul, STDERR_FILENO);
            execlp("Xvfb", "Xvfb", "-displayfd", "3", "-screen", "0", "1280x800x24", "-nolisten", "tcp",
                   static_cast<char*>(nullptr));
            _exit(127);
        }
        xvfb_ = pid;
        close(displayPipe[1]);
        pollfd p{displayPipe[0], POLLIN, 0};
        ASSERT_GT(poll(&p, 1, 15000), 0) << "Xvfb did not start";
        char buf[16] = {};
        ASSERT_GT(read(displayPipe[0], buf, sizeof buf - 1), 0);
        close(displayPipe[0]);
        display_ = ":" + std::to_string(std::atoi(buf));
        openbox_ = spawn({"openbox"}, display_);
        usleep(500 * 1000);
    }

    void TearDown() override {
        if (toAgent_ >= 0) close(toAgent_);
        if (fromAgent_ >= 0) close(fromAgent_);
        reap(agent_);
        for (pid_t p : clients_) reap(p);
        reap(openbox_);
        reap(xvfb_);
    }

    pid_t xterm(const std::string& title, const std::string& geometry, const std::string& bg = "white") {
        const pid_t p = spawn({"xterm", "-T", title, "-geometry", geometry, "-bg", bg, "-e", "sleep", "600"}, display_);
        clients_.push_back(p);
        return p;
    }

    void startAgent() {
        int in[2], out[2];
        ASSERT_EQ(pipe(in), 0);
        ASSERT_EQ(pipe(out), 0);
        agent_ = spawn({RWS_AGENT_PATH, "--stdio"}, display_, in[0], out[1]);
        close(in[0]);
        close(out[1]);
        toAgent_ = in[1];
        fromAgent_ = out[0];
    }

    void send(const Request& r) {
        const std::string line = encode(r);
        ASSERT_EQ(write(toAgent_, line.data(), line.size()), static_cast<ssize_t>(line.size()));
    }

    // Pumps agent messages into the model until pred() holds. Every line must parse: the agent's own
    // output has to satisfy the strict controller-side parser.
    bool waitFor(const std::function<bool()>& pred, int timeoutMs = 10000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            while (auto line = framer_.next()) {
                auto msg = parseAgentMessage(*line);
                if (!msg) {
                    ADD_FAILURE() << "agent sent unparsable line: " << msg.error().message << "\n" << *line;
                    return false;
                }
                if (auto* h = std::get_if<Hello>(&*msg)) {
                    hello_ = *h;
                    gotHello_ = true;
                } else if (auto* s = std::get_if<DesktopSnapshot>(&*msg)) {
                    ++snapshots_;
                    tracker_.applySnapshot(*s);
                } else if (auto* a = std::get_if<WindowAdded>(&*msg)) {
                    ++added_;
                    tracker_.upsert(a->window);
                } else if (auto* c = std::get_if<WindowChanged>(&*msg)) {
                    tracker_.upsert(c->window);
                } else if (auto* r = std::get_if<WindowRemoved>(&*msg)) {
                    ++removed_;
                    tracker_.remove(r->id);
                } else if (auto* res = std::get_if<RequestResult>(&*msg)) {
                    results_[res->req] = *res;
                }
            }
            if (pred()) return true;
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return false;
            pollfd p{fromAgent_, POLLIN, 0};
            if (poll(&p, 1, static_cast<int>(left)) <= 0) return false;
            char buf[65536];
            const ssize_t n = read(fromAgent_, buf, sizeof buf);
            if (n <= 0) return false;
            if (!framer_.feed(std::string_view(buf, static_cast<std::size_t>(n)))) return false;
        }
    }

    const TrackedWindow* byTitle(const std::string& title) const {
        for (const auto& [_, t] : tracker_.windows())
            if (t.window.title == title && t.role == SurfaceRole::TopLevel) return &t;
        return nullptr;
    }

    std::string describeAll() const {
        std::string s;
        for (const auto& [id, t] : tracker_.windows())
            s += std::to_string(id) + " '" + t.window.title + "' " + std::to_string(t.window.rect.x) + "," +
                 std::to_string(t.window.rect.y) + " " + std::to_string(t.window.rect.w) + "x" +
                 std::to_string(t.window.rect.h) + " stack=" + std::to_string(t.window.stacking) +
                 (t.window.state.focused ? " focused" : "") + (t.window.state.occluded ? " occluded" : "") +
                 (t.window.state.minimised ? " minimised" : "") + "\n";
        return s;
    }

    std::string display_;
    pid_t xvfb_ = -1, openbox_ = -1, agent_ = -1;
    std::vector<pid_t> clients_;
    int toAgent_ = -1, fromAgent_ = -1;
    LineFramer framer_;
    WindowTracker tracker_{rws::SessionId::generate(), rws::EndpointId::generate()};
    std::map<std::uint64_t, RequestResult> results_;
    Hello hello_;
    bool gotHello_ = false;
    int snapshots_ = 0, added_ = 0, removed_ = 0;
};

TEST_F(AgentFixture, ListsWindowsTracksLifecycleAndExecutesRequests) {
    xterm("alpha", "60x15+20+40");
    xterm("beta", "50x12+600+300");
    usleep(800 * 1000);
    startAgent();

    // hello + snapshot with both windows, titles and geometry.
    ASSERT_TRUE(waitFor([&] { return gotHello_ && byTitle("alpha") && byTitle("beta"); })) << describeAll();
    EXPECT_EQ(hello_.version, kProtocolVersion);
    EXPECT_EQ(hello_.mode, SeamlessMode::RegionCarved);
    EXPECT_EQ(hello_.desktopWidth, 1280);
    EXPECT_EQ(hello_.desktopHeight, 800);
    const auto caps = SeamlessCapabilities::fromAgent(hello_.mode, hello_.caps, hello_.agent);
    EXPECT_TRUE(caps.supports(SeamlessAction::Focus));
    EXPECT_TRUE(caps.supports(SeamlessAction::Close));
    EXPECT_FALSE(caps.perWindowPixels);
    EXPECT_GE(snapshots_, 1);

    const RemoteWindow alpha = byTitle("alpha")->window, beta = byTitle("beta")->window;
    EXPECT_EQ(alpha.appId, "XTerm");
    EXPECT_TRUE(alpha.state.mapped);
    EXPECT_EQ(alpha.type, WindowType::Normal);
    // xterm 60x15 vs 50x12 cells: alpha is wider and taller; frames sit at the requested positions
    // (+20+40 / +600+300), the client area is offset by the openbox frame extents.
    EXPECT_GT(alpha.rect.w, beta.rect.w);
    EXPECT_GT(alpha.rect.h, beta.rect.h);
    EXPECT_GT(alpha.rect.w, 200);
    EXPECT_GT(alpha.frame.top, 0) << "openbox draws a title bar; _NET_FRAME_EXTENTS should be reported";
    EXPECT_EQ(alpha.frameRect().x, 20);
    EXPECT_EQ(alpha.frameRect().y, 40);
    EXPECT_EQ(beta.frameRect().x, 600);
    EXPECT_EQ(beta.frameRect().y, 300);
    EXPECT_FALSE(alpha.state.occluded);
    EXPECT_FALSE(beta.state.occluded);
    EXPECT_NE(alpha.stacking, beta.stacking);

    // A new application window appears -> incremental window_added (no new snapshot).
    const int snapshotsBefore = snapshots_;
    xterm("gamma", "30x8+100+100");  // overlaps alpha
    ASSERT_TRUE(waitFor([&] { return byTitle("gamma") != nullptr; })) << describeAll();
    EXPECT_GE(added_, 1);
    EXPECT_EQ(snapshots_, snapshotsBefore);
    // gamma was mapped on top of alpha: alpha is flagged occluded, gamma is not.
    ASSERT_TRUE(waitFor([&] { return byTitle("alpha")->window.state.occluded && byTitle("gamma")->window.state.focused; }))
        << describeAll();
    EXPECT_FALSE(byTitle("gamma")->window.state.occluded);

    // focus + raise alpha: it becomes focused, top-most and un-occluded; gamma becomes occluded.
    send(Request{Request::Kind::Focus, 101, alpha.id, {}});
    send(Request{Request::Kind::Raise, 102, alpha.id, {}});
    ASSERT_TRUE(waitFor([&] {
        const auto* a = byTitle("alpha");
        return results_.contains(101) && results_.contains(102) && a && a->window.state.focused && !a->window.state.occluded;
    })) << describeAll();
    EXPECT_TRUE(results_[101].ok);
    EXPECT_TRUE(results_[102].ok);
    EXPECT_EQ(tracker_.focused(), alpha.id);
    EXPECT_TRUE(byTitle("gamma")->window.state.occluded);
    EXPECT_GT(byTitle("alpha")->window.stacking, byTitle("gamma")->window.stacking);

    // move_resize beta: the client area lands where requested.
    send(Request{Request::Kind::MoveResize, 103, beta.id, Rect{700, 420, beta.rect.w, beta.rect.h}});
    ASSERT_TRUE(waitFor([&] {
        const auto* b = byTitle("beta");
        return results_.contains(103) && b && b->window.rect.x == 700 && b->window.rect.y == 420;
    })) << describeAll();

    // Requests for unknown windows fail honestly.
    send(Request{Request::Kind::Focus, 104, 0x7fffff1, {}});
    ASSERT_TRUE(waitFor([&] { return results_.contains(104); }));
    EXPECT_FALSE(results_[104].ok);
    EXPECT_EQ(results_[104].error, "not_found");

    // Polite close of beta -> window_removed.
    send(Request{Request::Kind::Close, 105, beta.id, {}});
    ASSERT_TRUE(waitFor([&] { return results_.contains(105) && byTitle("beta") == nullptr; })) << describeAll();
    EXPECT_TRUE(results_[105].ok);
    EXPECT_GE(removed_, 1);

    // An application exiting on its own is observed as well.
    const int removedBefore = removed_;
    kill(clients_[2], SIGTERM);  // gamma
    ASSERT_TRUE(waitFor([&] { return byTitle("gamma") == nullptr; })) << describeAll();
    EXPECT_GT(removed_, removedBefore);
    EXPECT_NE(byTitle("alpha"), nullptr);

    // Minimise alpha: stays tracked, flagged minimised.
    send(Request{Request::Kind::Minimise, 106, alpha.id, {}});
    ASSERT_TRUE(waitFor([&] {
        const auto* a = byTitle("alpha");
        return a && a->window.state.minimised;
    })) << describeAll();

    // Garbage controller input does not crash the agent; it keeps serving requests afterwards.
    const std::string junk = "{\"type\":\"kill\",\"id\":1}\nnot json at all\n";
    ASSERT_EQ(write(toAgent_, junk.data(), junk.size()), static_cast<ssize_t>(junk.size()));
    send(Request{Request::Kind::Snapshot, 107, 0, {}});
    ASSERT_TRUE(waitFor([&] { return results_.contains(107); }));
    EXPECT_TRUE(results_[107].ok);
    EXPECT_EQ(kill(agent_, 0), 0);
}

TEST_F(AgentFixture, ExperimentalPerWindowCaptureIsIndependentOfStacking) {
    xterm("green", "40x10+50+50", "#00ff00");
    usleep(600 * 1000);
    xterm("red", "40x10+90+90", "#ff0000");  // mapped later: covers part of "green"
    usleep(600 * 1000);
    startAgent();
    ASSERT_TRUE(waitFor([&] { return byTitle("green") && byTitle("red") && byTitle("green")->window.state.occluded; }))
        << describeAll();
    const RemoteWindow green = byTitle("green")->window;

    const std::string out = ::testing::TempDir() + "/rws_seamless_capture_" + std::to_string(getpid()) + ".ppm";
    const pid_t dump = spawn({RWS_AGENT_PATH, "--per-window-capture", std::to_string(green.id), out}, display_);
    int status = 0;
    ASSERT_EQ(waitpid(dump, &status, 0), dump);
    ASSERT_TRUE(WIFEXITED(status));
    if (WEXITSTATUS(status) == 3) GTEST_SKIP() << "agent built without XComposite (xcb-composite headers missing)";
    ASSERT_EQ(WEXITSTATUS(status), 0) << "per-window capture failed";

    std::ifstream f(out, std::ios::binary);
    std::string magic;
    int w = 0, h = 0, maxv = 0;
    f >> magic >> w >> h >> maxv;
    f.get();
    ASSERT_EQ(magic, "P6");
    EXPECT_EQ(w, green.rect.w);
    EXPECT_EQ(h, green.rect.h);
    ASSERT_GT(w, 0);
    ASSERT_GT(h, 0);
    std::vector<unsigned char> px(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    f.read(reinterpret_cast<char*>(px.data()), static_cast<std::streamsize>(px.size()));
    ASSERT_EQ(static_cast<std::size_t>(f.gcount()), px.size());
    std::size_t greenPx = 0, redPx = 0;
    for (std::size_t i = 0; i < px.size(); i += 3) {
        if (px[i] < 40 && px[i + 1] > 200 && px[i + 2] < 40) ++greenPx;
        if (px[i] > 200 && px[i + 1] < 40 && px[i + 2] < 40) ++redPx;
    }
    const std::size_t total = px.size() / 3;
    RecordProperty("green_fraction", std::to_string(static_cast<double>(greenPx) / static_cast<double>(total)));
    EXPECT_GT(greenPx, total * 8 / 10) << "window's own contents should be captured";
    EXPECT_EQ(redPx, 0u) << "pixels of the covering window leaked into the per-window capture";
    unlink(out.c_str());
}

TEST_F(AgentFixture, AgentClientAgainstRealAgentOverUnixSocket) {
    xterm("alpha", "60x15+20+40");
    xterm("beta", "50x12+600+300");
    usleep(800 * 1000);
    const std::string sock = ::testing::TempDir() + "/rws_agent_" + std::to_string(getpid()) + ".sock";
    agent_ = spawn({RWS_AGENT_PATH, "--listen-unix", sock}, display_);

    AgentClientOptions o;
    o.backoffInitialMs = 50;
    o.backoffMaxMs = 200;
    AgentClient client(AgentEndpoint::unixSocket(sock), rws::SessionId::generate(), rws::EndpointId::generate(), o);
    ASSERT_TRUE(client.start());  // the socket may not exist yet: the client retries with backoff
    std::vector<AgentClientEvent> events;
    auto find = [&](const std::string& title) -> std::optional<RemoteWindow> {
        for (const auto& t : client.windows())
            if (t.window.title == title) return t.window;
        return std::nullopt;
    };
    auto pump = [&](const std::function<bool()>& pred) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (;;) {
            for (auto& e : client.drainEvents()) events.push_back(std::move(e));
            if (pred()) return true;
            if (std::chrono::steady_clock::now() >= deadline) return false;
            client.waitForEvents(50);
        }
    };
    ASSERT_TRUE(pump([&] { return find("alpha") && find("beta"); }));
    EXPECT_EQ(client.state(), AgentConnectionState::Connected);
    EXPECT_EQ(client.capabilities().mode, SeamlessMode::RegionCarved);
    EXPECT_TRUE(client.capabilities().supports(SeamlessAction::Focus));

    // focus+raise alpha through the client (whichever window openbox focused initially).
    const RemoteWindow alpha = *find("alpha"), beta = *find("beta");
    auto f = client.focus(alpha.id);
    ASSERT_TRUE(f) << f.error().message;
    ASSERT_TRUE(client.raise(alpha.id));
    bool completed = false;
    ASSERT_TRUE(pump([&] {
        for (const auto& e : events)
            if (auto* r = std::get_if<RequestCompleted>(&e)) completed = completed || (r->result.req == *f && r->result.ok);
        return completed && find("alpha") && find("alpha")->state.focused;
    }));
    EXPECT_TRUE(completed);

    ASSERT_TRUE(client.close(beta.id));
    ASSERT_TRUE(pump([&] { return !find("beta"); }));

    // Agent dies -> windows removed; agent restarts -> client reconnects and repopulates.
    reap(agent_);
    ASSERT_TRUE(pump([&] { return client.windows().empty(); }));
    EXPECT_EQ(client.capabilities().mode, SeamlessMode::Unsupported);
    agent_ = spawn({RWS_AGENT_PATH, "--listen-unix", sock}, display_);
    ASSERT_TRUE(pump([&] { return find("alpha").has_value(); }));
    client.stop();
    unlink(sock.c_str());
}

}  // namespace
