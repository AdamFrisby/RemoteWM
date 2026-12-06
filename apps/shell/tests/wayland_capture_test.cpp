// WaylandCapture against an in-process mock compositor: which protocol objects exist, and in which phase, after
// every state transition. No display server is needed.
#include "platform/wayland_capture.h"

#include <gtest/gtest.h>
#include <wayland-client.h>

#include <cstring>

#include "mock_compositor.h"

using remotewm::ErrorCode;
using remotewm::shell::platform::WaylandCapture;
using remotewm::shell::test::MockCompositor;
using Phase = WaylandCapture::Phase;

namespace {

// A plain Wayland client: a surface, a seat and its pointer, on the default queue.
struct Client {
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_surface* surface = nullptr;
    wl_surface* other = nullptr;

    static void global(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t) {
        auto* c = static_cast<Client*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0)
            c->compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 4));
        else if (std::strcmp(iface, wl_seat_interface.name) == 0)
            c->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, 5));
    }
    static void globalRemove(void*, wl_registry*, std::uint32_t) {}

    explicit Client(MockCompositor& server) {
        static const wl_registry_listener listener = {global, globalRemove};
        display = wl_display_connect_to_fd(server.clientFd());
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &listener, this);
        wl_display_roundtrip(display);
        pointer = wl_seat_get_pointer(seat);
        surface = wl_compositor_create_surface(compositor);
        other = wl_compositor_create_surface(compositor);
        wl_display_roundtrip(display);
    }
    ~Client() {
        wl_surface_destroy(other);
        wl_surface_destroy(surface);
        wl_pointer_release(pointer);
        wl_seat_release(seat);
        wl_compositor_destroy(compositor);
        wl_registry_destroy(registry);
        wl_display_roundtrip(display);
        wl_display_disconnect(display);
    }
    // Everything sent so far has been processed by the compositor and its replies dispatched.
    void sync() { ASSERT_GE(wl_display_roundtrip(display), 0); }
    bool healthy() const { return wl_display_get_error(display) == 0; }
};

struct Events {
    int changed = 0, revoked = 0, motions = 0;
    double dx = 0, dy = 0, dxRaw = 0, dyRaw = 0;
    void attach(WaylandCapture& c) {
        c.onStateChanged = [this] { ++changed; };
        c.onLockRevoked = [this] { ++revoked; };
        c.onRelativeMotion = [this](double x, double y, double rx, double ry, std::uint64_t) {
            ++motions;
            dx += x;
            dy += y;
            dxRaw += rx;
            dyRaw += ry;
        };
    }
};

}  // namespace

TEST(WaylandCapture, BindsTheGlobalsTheCompositorAdvertises) {
    MockCompositor server;
    Client client(server);
    WaylandCapture capture(client.display);
    EXPECT_TRUE(capture.hasShortcutsInhibit());
    EXPECT_TRUE(capture.hasPointerConstraints());
    EXPECT_TRUE(capture.hasRelativePointer());
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Off);
    EXPECT_EQ(capture.lockPhase(), Phase::Off);
    client.sync();
    EXPECT_TRUE(client.healthy());
}

TEST(WaylandCapture, MissingProtocolsAreUnsupportedAndCreateNothing) {
    MockCompositor::Options o;
    o.shortcutsInhibit = false;
    o.relativePointer = false;
    MockCompositor server(o);
    Client client(server);
    WaylandCapture capture(client.display);
    EXPECT_FALSE(capture.hasShortcutsInhibit());
    EXPECT_TRUE(capture.hasPointerConstraints());
    EXPECT_FALSE(capture.hasRelativePointer());

    auto st = capture.inhibitShortcuts(client.surface, client.seat);
    ASSERT_FALSE(st);
    EXPECT_EQ(st.error().code, ErrorCode::Unsupported);
    EXPECT_NE(st.error().message.find("zwp_keyboard_shortcuts_inhibit_manager_v1"), std::string::npos);
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Off);

    st = capture.lockPointer(client.surface, client.pointer, true);
    ASSERT_FALSE(st);
    EXPECT_EQ(st.error().code, ErrorCode::Unsupported);
    EXPECT_NE(st.error().message.find("zwp_relative_pointer_manager_v1"), std::string::npos);
    EXPECT_EQ(capture.lockPhase(), Phase::Off);
    client.sync();
    auto c = server.counters();
    EXPECT_EQ(c.locksCreated, 0);  // no lock without the relative motion it was asked for
    EXPECT_EQ(c.inhibitorsCreated, 0);

    // Confinement needs only pointer-constraints.
    ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, false));
    client.sync();
    EXPECT_EQ(server.counters().confinesAlive, 1);

    MockCompositor::Options none;
    none.shortcutsInhibit = none.pointerConstraints = none.relativePointer = false;
    MockCompositor bare(none);
    Client bareClient(bare);
    WaylandCapture nothing(bareClient.display);
    st = nothing.lockPointer(bareClient.surface, bareClient.pointer, false);
    ASSERT_FALSE(st);
    EXPECT_EQ(st.error().code, ErrorCode::Unsupported);
    EXPECT_NE(st.error().message.find("zwp_pointer_constraints_v1"), std::string::npos);
}

TEST(WaylandCapture, ShortcutInhibitorFollowsRequestsAndCompositorEvents) {
    MockCompositor server;
    Client client(server);
    WaylandCapture capture(client.display);
    Events ev;
    ev.attach(capture);

    ASSERT_TRUE(capture.inhibitShortcuts(client.surface, client.seat));
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Requested);  // created, not yet confirmed
    EXPECT_EQ(ev.changed, 1);
    client.sync();
    auto c = server.counters();
    EXPECT_EQ(c.inhibitorsCreated, 1);
    EXPECT_EQ(c.inhibitorsAlive, 1);
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Requested);  // the compositor has said nothing

    server.setInhibitorActive(true);
    client.sync();
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Active);
    EXPECT_EQ(ev.changed, 2);

    // Same surface and seat again: no second inhibitor (that would be a protocol error).
    ASSERT_TRUE(capture.inhibitShortcuts(client.surface, client.seat));
    client.sync();
    EXPECT_EQ(server.counters().inhibitorsCreated, 1);
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Active);

    server.setInhibitorActive(false);  // the compositor suspends it (user's escape shortcut, policy)
    client.sync();
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Requested);
    EXPECT_EQ(ev.changed, 3);
    server.setInhibitorActive(true);
    client.sync();
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Active);

    // Another surface: the old inhibitor is destroyed first.
    ASSERT_TRUE(capture.inhibitShortcuts(client.other, client.seat));
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Requested);
    client.sync();
    c = server.counters();
    EXPECT_EQ(c.inhibitorsCreated, 2);
    EXPECT_EQ(c.inhibitorsAlive, 1);

    capture.releaseShortcuts();
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Off);
    client.sync();
    c = server.counters();
    EXPECT_EQ(c.inhibitorsAlive, 0);
    EXPECT_EQ(c.protocolErrors, 0);
    EXPECT_TRUE(client.healthy());
    capture.releaseShortcuts();  // idempotent
    EXPECT_EQ(capture.shortcutsPhase(), Phase::Off);
}

TEST(WaylandCapture, PointerLockWithRelativeMotion) {
    MockCompositor server;
    Client client(server);
    WaylandCapture capture(client.display);
    Events ev;
    ev.attach(capture);

    ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, true));
    EXPECT_EQ(capture.lockPhase(), Phase::Requested);
    EXPECT_TRUE(capture.relativeMotion());
    client.sync();
    auto c = server.counters();
    EXPECT_EQ(c.locksCreated, 1);
    EXPECT_EQ(c.locksAlive, 1);
    EXPECT_EQ(c.relativeAlive, 1);
    EXPECT_EQ(c.confinesCreated, 0);
    EXPECT_EQ(c.lastLifetime, 1u);  // oneshot

    // Motion before the compositor locked is not capture motion.
    server.sendRelativeMotion(5, 5, 5, 5);
    client.sync();
    EXPECT_EQ(ev.motions, 0);

    server.setConstraintActive(true);
    client.sync();
    EXPECT_EQ(capture.lockPhase(), Phase::Active);

    server.sendRelativeMotion(3.5, -2.25, 7, -4.5);
    server.sendRelativeMotion(1, 1, 2, 2);
    client.sync();
    EXPECT_EQ(ev.motions, 2);
    EXPECT_DOUBLE_EQ(ev.dx, 4.5);
    EXPECT_DOUBLE_EQ(ev.dy, -1.25);
    EXPECT_DOUBLE_EQ(ev.dxRaw, 9);
    EXPECT_DOUBLE_EQ(ev.dyRaw, -2.5);

    // Same request again: nothing new.
    ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, true));
    client.sync();
    EXPECT_EQ(server.counters().locksCreated, 1);

    capture.unlockPointer();
    EXPECT_EQ(capture.lockPhase(), Phase::Off);
    EXPECT_FALSE(capture.relativeMotion());
    client.sync();
    c = server.counters();
    EXPECT_EQ(c.locksAlive, 0);
    EXPECT_EQ(c.relativeAlive, 0);
    EXPECT_EQ(ev.revoked, 0);  // our own release is not a revocation
    EXPECT_EQ(c.protocolErrors, 0);
    EXPECT_TRUE(client.healthy());
}

TEST(WaylandCapture, CompositorEndingTheLockRevokesIt) {
    MockCompositor server;
    Client client(server);
    WaylandCapture capture(client.display);
    Events ev;
    ev.attach(capture);
    ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, true));
    client.sync();
    server.setConstraintActive(true);
    client.sync();
    ASSERT_EQ(capture.lockPhase(), Phase::Active);

    server.setConstraintActive(false);  // compositor escape / focus loss
    client.sync();
    EXPECT_EQ(ev.revoked, 1);
    EXPECT_EQ(capture.lockPhase(), Phase::Off);
    EXPECT_FALSE(capture.relativeMotion());
    client.sync();
    auto c = server.counters();
    EXPECT_EQ(c.locksAlive, 0);  // the defunct one-shot objects are destroyed
    EXPECT_EQ(c.relativeAlive, 0);

    // It is not re-established behind the user's back; a new request starts over.
    server.setConstraintActive(true);
    client.sync();
    EXPECT_EQ(capture.lockPhase(), Phase::Off);
    ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, true));
    client.sync();
    c = server.counters();
    EXPECT_EQ(c.locksCreated, 2);
    EXPECT_EQ(c.protocolErrors, 0);
    EXPECT_TRUE(client.healthy());
}

TEST(WaylandCapture, ConfinementAndSwitchingModes) {
    MockCompositor server;
    Client client(server);
    WaylandCapture capture(client.display);
    Events ev;
    ev.attach(capture);
    ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, false));
    EXPECT_TRUE(capture.confined());
    EXPECT_FALSE(capture.relativeMotion());
    client.sync();
    auto c = server.counters();
    EXPECT_EQ(c.confinesAlive, 1);
    EXPECT_EQ(c.locksCreated, 0);
    EXPECT_EQ(c.relativeCreated, 0);
    server.setConstraintActive(true);
    client.sync();
    EXPECT_EQ(capture.lockPhase(), Phase::Active);

    // Confine -> lock on the same surface: the confinement goes first (one constraint per surface).
    ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, true));
    EXPECT_EQ(capture.lockPhase(), Phase::Requested);
    client.sync();
    c = server.counters();
    EXPECT_EQ(c.confinesAlive, 0);
    EXPECT_EQ(c.locksAlive, 1);
    EXPECT_EQ(c.relativeAlive, 1);
    EXPECT_EQ(c.protocolErrors, 0);
    EXPECT_TRUE(client.healthy());

    server.setConstraintActive(true);
    client.sync();
    server.setConstraintActive(false);
    client.sync();
    EXPECT_EQ(ev.revoked, 1);
}

TEST(WaylandCapture, SurfaceGoneAndDestructionReleaseEverything) {
    MockCompositor server;
    Client client(server);
    Events ev;
    {
        WaylandCapture capture(client.display);
        ev.attach(capture);
        ASSERT_TRUE(capture.inhibitShortcuts(client.surface, client.seat));
        ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, true));
        client.sync();
        server.setInhibitorActive(true);
        server.setConstraintActive(true);
        client.sync();
        ASSERT_EQ(capture.shortcutsPhase(), Phase::Active);
        ASSERT_EQ(capture.lockPhase(), Phase::Active);

        capture.surfaceGone(client.other);  // not ours: nothing happens
        EXPECT_EQ(capture.shortcutsPhase(), Phase::Active);
        capture.surfaceGone(client.surface);
        EXPECT_EQ(capture.shortcutsPhase(), Phase::Off);
        EXPECT_EQ(capture.lockPhase(), Phase::Off);
        EXPECT_EQ(ev.revoked, 0);
        client.sync();
        auto c = server.counters();
        EXPECT_EQ(c.inhibitorsAlive, 0);
        EXPECT_EQ(c.locksAlive, 0);
        EXPECT_EQ(c.relativeAlive, 0);

        ASSERT_TRUE(capture.inhibitShortcuts(client.surface, client.seat));
        ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, true));
        client.sync();
        EXPECT_EQ(server.counters().inhibitorsAlive, 1);
        capture.pointerGone(client.pointer);
        EXPECT_EQ(capture.lockPhase(), Phase::Off);
        ASSERT_TRUE(capture.lockPointer(client.surface, client.pointer, false));
        client.sync();
    }
    client.sync();
    auto c = server.counters();
    EXPECT_EQ(c.inhibitorsAlive, 0);
    EXPECT_EQ(c.locksAlive, 0);
    EXPECT_EQ(c.confinesAlive, 0);
    EXPECT_EQ(c.relativeAlive, 0);
    EXPECT_EQ(c.protocolErrors, 0);
    EXPECT_TRUE(client.healthy());
}
