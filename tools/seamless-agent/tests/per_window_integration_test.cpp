// Integration: PerWindowCapture tier end to end. remotewm-seamless-agent on Xvfb + openbox, driven through the
// controller-side AgentClient with a recording IWindowFrameSink (label: integration).
#include "per_window_fixture.h"

using namespace remotewm::seamless;
using namespace remotewm::seamless::testing_support;

namespace {

TEST_F(PerWindowFixture, CoveredWindowStreamsItsOwnPixelsAcrossResizeOffscreenAndClose) {
    xtermRun("green", "40x10+50+50", "#00ff00", "sleep 600");
    usleep(600 * 1000);
    xtermRun("red", "40x10+90+90", "#ff0000", "sleep 600");  // mapped later: covers part of "green"
    usleep(600 * 1000);
    connect();

    ASSERT_TRUE(until([&] { return find("green") && find("red") && find("green")->window.state.occluded; })) << dump();
    const RemoteWindow green = find("green")->window, red = find("red")->window;
    ASSERT_TRUE(intersect(green.rect, red.frameRect()).w > 20) << "test setup: red must really cover part of green";

    // The capability flips to PerWindowCapture only because frames really arrived.
    ASSERT_TRUE(until([&] { return client_->capabilities().mode == SeamlessMode::PerWindowCapture; })) << dump();
    EXPECT_EQ(client_->capabilities().provenance, Provenance::Verified);
    EXPECT_TRUE(client_->capabilities().perWindowPixels);
    EXPECT_TRUE(client_->capabilities().inputInjection);

    // The covered window's stream shows its own colour everywhere: nothing of the occluder leaks in.
    ASSERT_TRUE(until([&] { return share(sink_.get(green.id)).green > 0.9 && share(sink_.get(red.id)).red > 0.9; }))
        << dump();
    auto g = sink_.get(green.id);
    EXPECT_EQ(g.w, static_cast<std::uint32_t>(green.rect.w));
    EXPECT_EQ(g.h, static_cast<std::uint32_t>(green.rect.h));
    EXPECT_EQ(g.generation, 1u);
    EXPECT_EQ(share(g).red, 0.0) << "pixels of the covering window leaked into the covered window's stream";
    EXPECT_EQ(share(g).opaque, 1.0) << "depth-24 windows must be delivered with opaque alpha";
    EXPECT_FALSE(g.premultiplied);
    EXPECT_EQ(share(sink_.get(red.id)).green, 0.0);
    EXPECT_TRUE(find("green")->window.state.occluded) << "green is still covered on the remote desktop";
    {
        const auto streams = client_->streams();
        EXPECT_GE(streams.size(), 2u);
        bool seen = false;
        for (const auto& s : streams)
            seen = seen || (s.window == green.id && s.generation == 1 && s.frames >= 1);
        EXPECT_TRUE(seen);
    }
    ASSERT_TRUE(until([&] {
        std::lock_guard lock(sink_.m);
        return sink_.cursors >= 1;
    })) << "cursor shape is sent on the frame channel";

    // Resize: new backing storage => new generation, new size, full repaint, still no occluder pixels.
    ASSERT_TRUE(client_->moveResize(green.id, Rect{green.rect.x, green.rect.y, green.rect.w + 120, green.rect.h + 52}));
    ASSERT_TRUE(until([&] {
        const auto w = find("green");
        const auto s = sink_.get(green.id);
        return w && w->window.rect.w > green.rect.w && s.generation >= 2 &&
               s.w == static_cast<std::uint32_t>(w->window.rect.w) &&
               s.h == static_cast<std::uint32_t>(w->window.rect.h) && share(s).green > 0.9;
    })) << dump();
    g = sink_.get(green.id);
    EXPECT_GE(g.resizes, 2u);
    EXPECT_GT(g.w, static_cast<std::uint32_t>(green.rect.w));
    EXPECT_EQ(share(g).red, 0.0);

    // Partly off-screen: the desktop is 1280 wide; park the window so that most of it hangs off the right edge.
    const RemoteWindow big = find("green")->window;
    ASSERT_TRUE(client_->moveResize(green.id, Rect{1280 - 60, 300, big.rect.w, big.rect.h}));
    ASSERT_TRUE(until([&] {
        const auto w = find("green");
        return w && w->window.rect.x == 1280 - 60;
    })) << dump();
    const std::uint64_t before = sink_.frames(green.id);
    ASSERT_TRUE(client_->requestKeyframe(green.id));
    ASSERT_TRUE(until([&] { return sink_.frames(green.id) > before; })) << dump();
    g = sink_.get(green.id);
    ASSERT_GT(g.w, 200u);
    EXPECT_GT(share(g, 100, g.w).green, 0.9) << "the part of the window beyond the screen edge must still be streamed";

    // Closing a window ends its stream.
    ASSERT_TRUE(client_->close(red.id));
    ASSERT_TRUE(until([&] { return !find("red") && sink_.get(red.id).closed; })) << dump();
    for (const auto& s : client_->streams())
        EXPECT_NE(s.window, red.id);
    EXPECT_FALSE(sink_.get(green.id).closed);

    // Agent gone: every stream ends and the capability drops.
    reap(agent_);
    agent_ = -1;
    ASSERT_TRUE(until([&] { return sink_.get(green.id).closed && client_->streams().empty(); }));
    EXPECT_NE(client_->capabilities().mode, SeamlessMode::PerWindowCapture);
}

TEST_F(PerWindowFixture, RawPixelEncodingWorksToo) {
    xtermRun("green", "30x8+50+50", "#00ff00", "sleep 600");
    usleep(600 * 1000);
    connect(true);
    ASSERT_TRUE(until([&] { return find("green").has_value(); }));
    const RemoteWindowId id = find("green")->window.id;
    ASSERT_TRUE(until([&] { return share(sink_.get(id)).green > 0.9; })) << dump();
}

TEST_F(PerWindowFixture, InjectedKeysReachACoveredUnfocusedWindowAndOnlyThatWindow) {
    const std::string fileA = tempFile("target.txt"), fileB = tempFile("cover.txt");
    xtermRun("target", "40x10+50+50", "#00ff00", "read l; printf '%s' \"$l\" > " + fileA + "; sleep 600");
    usleep(600 * 1000);
    xtermRun("cover", "40x10+90+90", "#ff0000", "read l; printf '%s' \"$l\" > " + fileB + "; sleep 600");
    usleep(600 * 1000);
    connect();
    ASSERT_TRUE(until([&] { return find("target") && find("cover") && client_->capabilities().inputInjection; }))
        << dump();
    ASSERT_TRUE(until([&] { return find("cover")->window.state.focused && find("target")->window.state.occluded; }))
        << dump();
    const RemoteWindow target = find("target")->window, cover = find("cover")->window;
    EXPECT_FALSE(target.state.focused);

    // "Ab1" + Return: lower case, a shifted letter (the agent adds Shift itself) and a digit.
    for (std::uint32_t keysym : {0x41u, 0x62u, 0x31u, 0xff0du})
        type(target.id, keysym);
    ASSERT_TRUE(until([&] { return slurp(fileA) == "Ab1"; }))
        << "typed text did not arrive in the target window: '" << slurp(fileA) << "'\n"
        << dump();
    EXPECT_EQ(slurp(fileB), "") << "keys leaked into the window that was on top";
    EXPECT_TRUE(until([&] { return find("target")->window.state.focused; }, 3000))
        << "the agent focuses the window before injecting keys";

    // Pointer: a click inside the (now raised) target is accepted; coordinates are window-local and bounded.
    PointerInput down;
    down.action = PointerInput::Action::ButtonDown;
    down.button = 1;
    down.x = 20;
    down.y = 20;
    PointerInput up = down;
    up.action = PointerInput::Action::ButtonUp;
    // Click the cover first so that target is covered again, then click target: it must be raised first.
    expectOk(client_->sendPointer(cover.id, down), "click cover");
    expectOk(client_->sendPointer(cover.id, up), "release cover");
    ASSERT_TRUE(until([&] { return find("cover")->window.state.focused; })) << dump();
    PointerInput where = down;
    where.x = target.rect.w - 10;  // a point that the cover overlaps on the remote desktop
    where.y = target.rect.h - 10;
    ASSERT_TRUE(cover.frameRect().contains(Point{target.rect.x + where.x, target.rect.y + where.y}));
    expectOk(client_->sendPointer(target.id, where), "click covered point of target");
    where.action = PointerInput::Action::ButtonUp;
    expectOk(client_->sendPointer(target.id, where), "release");
    ASSERT_TRUE(until([&] { return find("target")->window.state.focused && !find("target")->window.state.occluded; }))
        << dump();
    PointerInput move;
    move.x = 5;
    move.y = 5;
    auto mv = client_->sendPointer(target.id, move);
    ASSERT_TRUE(mv);
    EXPECT_EQ(*mv, 0u);
    PointerInput wheel;
    wheel.action = PointerInput::Action::Wheel;
    wheel.x = wheel.y = 5;
    wheel.wheelY = 2;
    expectOk(client_->sendPointer(target.id, wheel), "wheel");

    // Refusals are honest.
    PointerInput outside = down;
    outside.x = target.rect.w + 5;
    auto bad = client_->sendPointer(target.id, outside);
    ASSERT_TRUE(bad);
    ASSERT_TRUE(until([&] { return result(*bad).has_value(); }));
    EXPECT_FALSE(result(*bad)->ok);
    EXPECT_EQ(result(*bad)->error, "out_of_bounds");
    auto ghost = client_->sendKey(0x7fffff1, KeyInput{0x61, true, 0});
    ASSERT_TRUE(ghost);
    ASSERT_TRUE(until([&] { return result(*ghost).has_value(); }));
    EXPECT_EQ(result(*ghost)->error, "not_found");
}

TEST_F(PerWindowFixture, InputIsRefusedBeforeTheControllerHello) {
    xterm("alpha", "40x10+50+50");
    usleep(600 * 1000);
    startAgent();  // raw stdio protocol, no controller hello
    ASSERT_TRUE(waitFor([&] { return gotHello_ && byTitle("alpha"); }));
    EXPECT_EQ(hello_.version, 1) << "the hello line stays v1 so old controllers keep working";
    EXPECT_EQ(hello_.maxVersion, 4) << "v2, v3 and v4 are offered";
    EXPECT_EQ(hello_.mode, SeamlessMode::RegionCarved) << "per-window capture is offered, not claimed";
    Request key;
    key.kind = Request::Kind::Key;
    key.req = 11;
    key.window = byTitle("alpha")->window.id;
    key.key = KeyInput{0x61, true, 0};
    send(key);
    Request ptr;
    ptr.kind = Request::Kind::Pointer;
    ptr.req = 12;
    ptr.window = key.window;
    ptr.pointer.action = PointerInput::Action::ButtonDown;
    ptr.pointer.button = 1;
    send(ptr);
    Request tier;
    tier.kind = Request::Kind::SetTier;
    tier.req = 13;
    tier.window = key.window;
    send(tier);
    ASSERT_TRUE(waitFor([&] { return results_.contains(11) && results_.contains(12) && results_.contains(13); }));
    for (std::uint64_t r : {11u, 12u, 13u}) {
        EXPECT_FALSE(results_[r].ok);
        EXPECT_EQ(results_[r].error, "hello_required");
    }
}

TEST_F(PerWindowFixture, PopupMenuBecomesAChildSurfaceWithItsOwnStream) {
    // xterm applies -bg/-fg to its menus too: the menu is green with black labels.
    xtermRun("menus", "60x20+100+100", "#00ff00", "sleep 600", "#000000");
    usleep(600 * 1000);
    connect();
    ASSERT_TRUE(until([&] {
        return find("menus") && client_->capabilities().inputInjection && sink_.frames(find("menus")->window.id) > 0;
    })) << dump();
    const RemoteWindow parent = find("menus")->window;
    auto popup = [&]() -> std::optional<TrackedWindow> {
        for (const auto& t : client_->windows())
            if (t.role == SurfaceRole::ChildSurface && t.window.state.overrideRedirect)
                return t;
        return std::nullopt;
    };
    ASSERT_FALSE(popup().has_value());

    // xterm's main menu: Ctrl + left button, an override-redirect popup that stays up while the button is held.
    PointerInput press;
    press.action = PointerInput::Action::ButtonDown;
    press.button = 1;
    press.x = 80;
    press.y = 60;
    expectOk(client_->sendKey(parent.id, KeyInput{0xffe3, true, 0}), "ctrl down");
    expectOk(client_->sendPointer(parent.id, press), "button down");
    ASSERT_TRUE(until([&] { return popup().has_value(); })) << dump();
    const TrackedWindow menu = *popup();
    EXPECT_EQ(menu.attachedTo, parent.id) << "the popup is attached to the window it belongs to";
    // Positioned relative to the parent's client area; xterm pops the menu up under the pointer.
    const Point offset = childSurfaceOffset(menu, *find("menus"));
    EXPECT_EQ(offset.x, menu.window.rect.x - parent.rect.x);
    EXPECT_EQ(offset.y, menu.window.rect.y - parent.rect.y);
    EXPECT_TRUE((Rect{offset.x, offset.y, menu.window.rect.w, menu.window.rect.h}).contains(Point{press.x, press.y}))
        << dump();
    // It is streamed as its own surface with its own size and its own contents (labels on the menu background).
    ASSERT_TRUE(until([&] {
        const auto s = sink_.get(menu.window.id);
        return s.frames > 0 && share(s).green > 0.5 && share(s).green < 0.995;
    })) << dump();
    const auto ms = sink_.get(menu.window.id);
    EXPECT_EQ(ms.w, static_cast<std::uint32_t>(menu.window.rect.w));
    EXPECT_EQ(ms.h, static_cast<std::uint32_t>(menu.window.rect.h));
    EXPECT_NE(ms.w, static_cast<std::uint32_t>(parent.rect.w));
    // The parent's own stream is not painted over by the menu.
    EXPECT_GT(share(sink_.get(parent.id)).green, 0.9) << dump();

    PointerInput release = press;
    release.action = PointerInput::Action::ButtonUp;
    expectOk(client_->sendPointer(parent.id, release), "button up");
    expectOk(client_->sendKey(parent.id, KeyInput{0xffe3, false, 0}), "ctrl up");
    ASSERT_TRUE(until([&] { return !popup().has_value() && sink_.get(menu.window.id).closed; })) << dump();
}

TEST_F(PerWindowFixture, StreamTiersBoundTheFrameRateAndASlowConsumerIsNotFlooded) {
    // Continuous output: the window is damaged far more often than any tier allows.
    xtermRun("busy", "60x20+100+100", "#000000",
             "i=0; while :; do i=$((i+1)); echo \"line $i ......................................\"; done");
    usleep(800 * 1000);
    connect();
    ASSERT_TRUE(until([&] { return find("busy") && sink_.frames(find("busy")->window.id) > 2; })) << dump();
    const RemoteWindowId id = find("busy")->window.id;
    auto framesIn = [&](int ms) {
        const std::uint64_t a = sink_.frames(id);
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        return static_cast<int>(sink_.frames(id) - a);
    };
    auto setTier = [&](StreamTier t) {
        expectOk(client_->setStreamTier(id, t), "set_tier");
        std::this_thread::sleep_for(std::chrono::milliseconds(700));  // let frames of the previous tier drain
    };

    setTier(StreamTier::Background);  // 2 fps
    const int background = framesIn(3000);
    RecordProperty("frames_background_3s", background);
    EXPECT_GE(background, 3);
    EXPECT_LE(background, 8);

    setTier(StreamTier::Visible);  // 15 fps
    const int visible = framesIn(2000);
    RecordProperty("frames_visible_2s", visible);
    EXPECT_GE(visible, 12);
    EXPECT_LE(visible, 34);

    setTier(StreamTier::Interactive);  // 60 fps
    const int interactive = framesIn(2000);
    RecordProperty("frames_interactive_2s", interactive);
    EXPECT_GE(interactive, 40) << "the focused/interactive tier should get well above the visible tier";
    EXPECT_LE(interactive, 126);

    setTier(StreamTier::Auto);  // focused window: 30 fps
    ASSERT_TRUE(find("busy")->window.state.focused);
    const int autoFocused = framesIn(2000);
    RecordProperty("frames_auto_focused_2s", autoFocused);
    EXPECT_GE(autoFocused, 24);
    EXPECT_LE(autoFocused, 66);

    // Back-pressure: with a consumer that needs 150 ms per frame the agent must not keep producing at 60 fps
    // into socket buffers. When the stream is paused afterwards, at most the few in-flight frames still arrive.
    setTier(StreamTier::Interactive);
    sink_.delayMs = 150;
    const int slow = framesIn(3000);
    RecordProperty("frames_slow_consumer_3s", slow);
    EXPECT_LE(slow, 24);
    const std::uint64_t atPause = sink_.frames(id);
    ASSERT_TRUE(client_->setStreamTier(id, StreamTier::Paused));
    sink_.delayMs = 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    const int backlog = static_cast<int>(sink_.frames(id) - atPause);
    RecordProperty("frames_backlog_after_pause", backlog);
    // 3 s at 60 fps is ~180 frames, of which the consumer took ~20: without flow control ~160 stale frames
    // would now come out of the socket buffers.
    EXPECT_LE(backlog, 8) << "a queue of stale frames built up behind the slow consumer";
    EXPECT_EQ(framesIn(1200), 0) << "paused tier must not produce frames";

    // Un-pausing delivers the accumulated change as one update.
    expectOk(client_->setStreamTier(id, StreamTier::Visible), "resume");
    EXPECT_GT(framesIn(1000), 3);
}

}  // namespace
