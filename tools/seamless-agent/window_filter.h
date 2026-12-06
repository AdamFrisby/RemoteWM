// Which unmanaged (override-redirect) root children the agent publishes as popups. Pure, so it is unit-tested
// without an X server; main.cpp gathers the facts.
//
// Window managers keep internal windows of their own that are no application's popup: xfwm4 maps a 5x5
// override-redirect "Xfwm4" window at -1000,-1000 for its whole lifetime, others park helper windows off-screen
// or create their own menus / switchers. Published, they appear in every snapshot and as a stray popup attached
// to the focused application in Desktop mode (Linux VM finding 3).
#pragma once
#include <cstdint>
#include <string>

#include "remotewm/seamless/types.h"

namespace remotewm::agent {

using seamless::Rect;
using seamless::WindowType;

struct UnmanagedFacts {
    Rect rect;                         // root coordinates
    std::int32_t rootWidth = 0, rootHeight = 0;
    bool inputOutput = true;           // false: an InputOnly window (never has pixels)
    bool viewable = true;
    bool overrideRedirect = true;
    WindowType type = WindowType::Unknown;  // _NET_WM_WINDOW_TYPE when the window sets one
    // X resource-id base (id & ~resource_id_mask) of the window and of the window manager's
    // _NET_SUPPORTING_WM_CHECK window (0 = no EWMH window manager): equal = created by the window manager.
    std::uint32_t clientBase = 0;
    std::uint32_t wmClientBase = 0;
};

// True when the window must not be published; `why` (optional) names the rule (logs, tests).
bool ignoreUnmanaged(const UnmanagedFacts& f, std::string* why = nullptr);

}  // namespace remotewm::agent
