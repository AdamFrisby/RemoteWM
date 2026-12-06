// Extended window metadata, icons and shared window-state requests of remotewm-seamless-agent (protocol v3, ADR 0010).
#pragma once
#include <map>
#include <optional>
#include <string>

#include "remotewm/seamless/protocol.h"
#include "x11.h"

namespace remotewm::agent {

// WM_CLASS (class + instance), WM_WINDOW_ROLE, WM_TRANSIENT_FOR, WM_NORMAL_HINTS (min/max/inc/base),
// urgency (WM_HINTS UrgencyHint or _NET_WM_STATE_DEMANDS_ATTENTION). Everything is bounded and sanitised later
// by the encoder; the values are remote-controlled (any X client sets them).
void readWindowMeta(X& x, xcb_window_t win, seamless::RemoteWindow& w);

// Icon serials: a window's serial is assigned when its _NET_WM_ICON is first seen and replaced whenever the
// property changes, so "same serial" means "same pixels" for the lifetime of the agent.
class Icons {
public:
    std::uint32_t serial(X& x, xcb_window_t win);         // 0 = the window has no icon
    void propertyChanged(xcb_window_t win) { state_.erase(win); }
    void forget(const std::map<seamless::RemoteWindowId, seamless::RemoteWindow>& known);
    // The _NET_WM_ICON image nearest to 48 px, scaled down to at most 64x64. nullopt: no (usable) icon.
    std::optional<seamless::WindowIcon> fetch(X& x, xcb_window_t win);

private:
    std::map<xcb_window_t, std::uint32_t> state_;
    std::uint32_t next_ = 0;
};

// Rectangle windows are maximised into: _NET_WORKAREA of the current desktop, else the whole desktop.
seamless::Rect workArea(X& x, int desktopW, int desktopH);
bool wmMaximises(X& x);
// _NET_WM_STATE add (true) / remove (false) of one or two state atoms, as a pager-type source.
void setWmState(X& x, xcb_window_t win, bool add, const char* state1, const char* state2 = nullptr);
// Asks the WM to give the client area this size and, with `position`, to put the client area's top-left
// corner there (frame extents are accounted for).
void resizeWindow(X& x, const seamless::RemoteWindow& w, seamless::Size size, std::optional<seamless::Point> position);

}  // namespace remotewm::agent
