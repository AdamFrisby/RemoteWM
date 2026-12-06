// Linux VM finding 3: xfwm4's internal 5x5 override-redirect window (at -1000,-1000) was published as a popup of
// the focused application. Unit rules (window_filter.h) and the agent against a real X server.
#include "window_filter.h"

#include <xcb/xcb.h>

#include <cstring>

#include "agent_fixture.h"

using namespace remotewm::seamless;
using namespace remotewm::seamless::testing_support;
using remotewm::agent::ignoreUnmanaged;
using remotewm::agent::UnmanagedFacts;

namespace {
UnmanagedFacts popup(Rect r) {
    UnmanagedFacts f;
    f.rect = r;
    f.rootWidth = 1280;
    f.rootHeight = 800;
    f.clientBase = 0x00a00000;
    f.wmClientBase = 0x00400000;
    return f;
}
}  // namespace

TEST(WindowFilter, OnlyVisibleApplicationPopupsArePublished) {
    std::string why;
    EXPECT_FALSE(ignoreUnmanaged(popup({300, 200, 180, 240}), &why)) << why;  // an application menu
    EXPECT_FALSE(ignoreUnmanaged(popup({1270, 790, 120, 40}), &why)) << "partly on screen is still shown";
    EXPECT_FALSE(ignoreUnmanaged(popup({-60, 10, 120, 24}), &why));
    EXPECT_FALSE(ignoreUnmanaged(popup({10, 10, 200, 6}), &why)) << "thin but wide (a separator-like strip)";

    auto xfwm = popup({-1000, -1000, 5, 5});  // the Xfwm4 window of the finding
    xfwm.clientBase = xfwm.wmClientBase;
    EXPECT_TRUE(ignoreUnmanaged(xfwm, &why));
    xfwm.clientBase = 0x00c00000;  // even from another client: parked off-screen
    EXPECT_TRUE(ignoreUnmanaged(xfwm, &why));
    EXPECT_EQ(why, "off_screen");
    EXPECT_TRUE(ignoreUnmanaged(popup({1280, 0, 50, 50}), &why));
    EXPECT_TRUE(ignoreUnmanaged(popup({0, -40, 50, 40}), &why));
    EXPECT_TRUE(ignoreUnmanaged(popup({100, 100, 5, 5}), &why));
    EXPECT_EQ(why, "tiny");

    auto wm = popup({400, 300, 300, 80});  // a window manager's own switcher / root menu
    wm.clientBase = wm.wmClientBase;
    EXPECT_TRUE(ignoreUnmanaged(wm, &why));
    EXPECT_EQ(why, "window_manager");
    wm.wmClientBase = 0;  // no EWMH window manager: nothing is known to be the WM's
    EXPECT_FALSE(ignoreUnmanaged(wm, &why));

    auto inputOnly = popup({10, 10, 100, 100});
    inputOnly.inputOutput = false;
    EXPECT_TRUE(ignoreUnmanaged(inputOnly, &why));
    EXPECT_EQ(why, "input_only");
    auto unmapped = popup({10, 10, 100, 100});
    unmapped.viewable = false;
    EXPECT_TRUE(ignoreUnmanaged(unmapped, &why));
    for (auto t : {WindowType::Desktop, WindowType::Dock}) {
        auto f = popup({0, 0, 1280, 30});
        f.type = t;
        EXPECT_TRUE(ignoreUnmanaged(f, &why));
    }
    for (auto t :
         {WindowType::PopupMenu, WindowType::Tooltip, WindowType::DropdownMenu, WindowType::Combo, WindowType::Dnd}) {
        auto f = popup({50, 50, 120, 30});
        f.type = t;
        EXPECT_FALSE(ignoreUnmanaged(f, &why)) << why;
    }
}

namespace {
// One X client creating override-redirect windows (an "application", or a stand-in window manager).
struct XClient {
    xcb_connection_t* c = nullptr;
    xcb_screen_t* screen = nullptr;
    explicit XClient(const std::string& display) {
        c = xcb_connect(display.c_str(), nullptr);
        screen = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    }
    ~XClient() { xcb_disconnect(c); }
    xcb_atom_t atom(const char* name) {
        auto* r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, static_cast<std::uint16_t>(std::strlen(name)), name),
                                        nullptr);
        const xcb_atom_t a = r ? r->atom : 0;
        free(r);
        return a;
    }
    xcb_window_t window(std::int16_t x, std::int16_t y, std::uint16_t w, std::uint16_t h, const std::string& title,
                        bool map = true) {
        const xcb_window_t win = xcb_generate_id(c);
        const std::uint32_t values[] = {screen->white_pixel, 1};
        xcb_create_window(c, XCB_COPY_FROM_PARENT, win, screen->root, x, y, w, h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                          screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT, values);
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                            static_cast<std::uint32_t>(title.size()), title.data());
        if (map)
            xcb_map_window(c, win);
        xcb_flush(c);
        return win;
    }
};
}  // namespace

TEST_F(AgentFixture, WindowManagerInternalsAndParkedWindowsAreNotPublishedAsPopups) {
    auto any = [&](const std::string& title) -> const TrackedWindow* {  // popups are child surfaces, not top-levels
        for (const auto& [_, t] : tracker_.windows())
            if (t.window.title == title)
                return &t;
        return nullptr;
    };
    xterm("app", "60x15+20+40");
    XClient app(display_), fakeWm(display_);
    ASSERT_FALSE(xcb_connection_has_error(app.c));
    // A stand-in window manager like xfwm4: its _NET_SUPPORTING_WM_CHECK window and windows of the same client.
    const xcb_window_t check = fakeWm.window(-100, -100, 1, 1, "check", false);
    const xcb_atom_t wmCheck = fakeWm.atom("_NET_SUPPORTING_WM_CHECK");
    xcb_change_property(fakeWm.c, XCB_PROP_MODE_REPLACE, check, wmCheck, XCB_ATOM_WINDOW, 32, 1, &check);
    xcb_change_property(fakeWm.c, XCB_PROP_MODE_REPLACE, fakeWm.screen->root, wmCheck, XCB_ATOM_WINDOW, 32, 1, &check);
    fakeWm.window(-1000, -1000, 5, 5, "Xfwm4");       // the finding: parked and tiny
    fakeWm.window(400, 300, 300, 80, "wm-switcher");  // on screen, but the window manager's own
    app.window(-1000, -1000, 5, 5, "app-parked");     // an application's parked helper
    app.window(200, 200, 160, 120, "app-menu");       // a real popup
    usleep(500 * 1000);
    startAgent();
    ASSERT_TRUE(waitFor([&] { return gotHello_ && byTitle("app") && any("app-menu"); })) << describeAll();
    usleep(500 * 1000);
    for (const char* hidden : {"Xfwm4", "wm-switcher", "app-parked"})
        EXPECT_EQ(any(hidden), nullptr) << hidden << "\n" << describeAll();
    EXPECT_TRUE(any("app-menu")->window.state.overrideRedirect);
    // A popup that appears later is published, a later parked one is not.
    app.window(500, 100, 140, 60, "late-menu");
    fakeWm.window(-2000, 50, 8, 8, "late-parked");
    ASSERT_TRUE(waitFor([&] { return any("late-menu") != nullptr; })) << describeAll();
    usleep(300 * 1000);
    EXPECT_EQ(any("late-parked"), nullptr);
}
