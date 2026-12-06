// Integration: remotewm-seamless-agent against Xvfb + openbox + xterms (needs those binaries; label: integration).
#include "agent_fixture.h"

using namespace remotewm::seamless;
using namespace remotewm::seamless::testing_support;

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
    ASSERT_TRUE(waitFor([&] {
        return byTitle("alpha")->window.state.occluded && byTitle("gamma")->window.state.focused;
    })) << describeAll();
    EXPECT_FALSE(byTitle("gamma")->window.state.occluded);

    // focus + raise alpha: it becomes focused, top-most and un-occluded; gamma becomes occluded.
    send(Request{Request::Kind::Focus, 101, alpha.id, {}});
    send(Request{Request::Kind::Raise, 102, alpha.id, {}});
    ASSERT_TRUE(waitFor([&] {
        const auto* a = byTitle("alpha");
        return results_.contains(101) && results_.contains(102) && a && a->window.state.focused &&
               !a->window.state.occluded;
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

TEST_F(AgentFixture, AgentClientAgainstRealAgentOverUnixSocket) {
    xterm("alpha", "60x15+20+40");
    xterm("beta", "50x12+600+300");
    usleep(800 * 1000);
    const std::string sock = ::testing::TempDir() + "/remotewm_agent_" + std::to_string(getpid()) + ".sock";
    agent_ = spawn({REMOTEWM_AGENT_PATH, "--listen-unix", sock}, display_);

    AgentClientOptions o;
    o.backoffInitialMs = 50;
    o.backoffMaxMs = 200;
    AgentClient client(AgentEndpoint::unixSocket(sock), remotewm::SessionId::generate(),
                       remotewm::EndpointId::generate(), o);
    ASSERT_TRUE(client.start());  // the socket may not exist yet: the client retries with backoff
    std::vector<AgentClientEvent> events;
    auto find = [&](const std::string& title) -> std::optional<RemoteWindow> {
        for (const auto& t : client.windows())
            if (t.window.title == title)
                return t.window;
        return std::nullopt;
    };
    auto pump = [&](const std::function<bool()>& pred) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (;;) {
            for (auto& e : client.drainEvents())
                events.push_back(std::move(e));
            if (pred())
                return true;
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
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
            if (auto* r = std::get_if<RequestCompleted>(&e))
                completed = completed || (r->result.req == *f && r->result.ok);
        return completed && find("alpha") && find("alpha")->state.focused;
    }));
    EXPECT_TRUE(completed);

    ASSERT_TRUE(client.close(beta.id));
    ASSERT_TRUE(pump([&] { return !find("beta"); }));

    // Agent dies -> windows removed; agent restarts -> client reconnects and repopulates.
    reap(agent_);
    ASSERT_TRUE(pump([&] { return client.windows().empty(); }));
    EXPECT_EQ(client.capabilities().mode, SeamlessMode::Unsupported);
    agent_ = spawn({REMOTEWM_AGENT_PATH, "--listen-unix", sock}, display_);
    ASSERT_TRUE(pump([&] { return find("alpha").has_value(); }));
    client.stop();
    unlink(sock.c_str());
}
