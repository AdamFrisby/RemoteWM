// Window model of desktop mode (ADR 0010 decision 2). Each window has LOCAL state that never leaves this client
// (position, display, virtual desktop, stacking / MRU, minimised, always-on-top, snap slot, sticky) and SHARED
// state mirrored from the endpoint (size, maximised, fullscreen, title, urgency, which client holds its focus).
// The model owns stacking, activation, virtual desktops and per-display work areas; it never talks to anything.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "remotewm/desktop/geometry.h"
#include "remotewm/desktop/snap.h"

namespace remotewm::desktop {

using WindowId = std::string;

struct SharedState {
    Size size;  // remote pixel size of the window's content
    bool maximised = false, fullscreen = false, urgent = false;
    std::string title;
    std::string focusClient;      // id of the client that last focused it on the endpoint ("" = none)
    bool focusedByOther = false;  // that client is not this one
    SizeHints hints;
    friend bool operator==(const SharedState&, const SharedState&) = default;
};

struct Window {
    WindowId id;
    std::string endpointId, appKey;
    WindowId parentId;   // transient-for parent, or the window a popup belongs to ("" = top level)
    bool popup = false;  // menu / tooltip: undecorated, placed relative to its parent, never activated
    bool modal = false;  // transient that blocks its parent
    Point popupOffset;   // popup: its top-left relative to the parent's content top-left, remote pixels
    SharedState shared;
    // ---- local ----
    Point pos;  // top-left of the frame when neither snapped nor maximised
    int display = 0;
    int desktop = 0;
    bool sticky = false;  // on all desktops
    bool minimised = false;
    bool alwaysOnTop = false;
    SnapSlot snap = SnapSlot::None;
    std::optional<Rect> restore;      // frame rectangle before it was snapped
    std::optional<Size> pendingSize;  // content size asked of the endpoint and not yet confirmed (local resize)
    // ADR 0011: the whole remote desktop of an agentless endpoint, filling the work area of its display on that
    // endpoint's own virtual desktop (undecorated, never moved / snapped / resized locally).
    bool fill = false;
    std::optional<Rect> tile{};  // controller-only override, leaves the floating placement intact
};

struct VirtualDesktop {
    std::string name;
    std::string
        endpointId{};  // ADR 0011: non-empty = this desktop IS that endpoint's remote desktop (no other windows)
    bool tiled = false;
    friend bool operator==(const VirtualDesktop&, const VirtualDesktop&) = default;
};

struct ActivateResult {
    bool ok = false;
    WindowId activated;                  // may differ from the request (modal child, popup's owner)
    std::optional<int> switchedDesktop;  // the current desktop changed to show it
    bool unminimised = false;
};

// A local position plus the content size to ask the endpoint for (shared). `resize` is false when the window
// already has that size.
struct GeometryRequest {
    bool ok = false;
    Point pos;
    Size size;
    bool resize = false;
};

class WindowModel {
public:
    WindowModel();

    // ---- displays ----
    void setDisplays(std::vector<Display> displays);
    const std::vector<Display>& displays() const { return m_displays; }
    const Display* display(int id) const;
    int primaryDisplay() const;
    Rect workArea(int displayId) const;  // unknown display: the primary's
    int displayAt(Point p) const;        // containing display, else the nearest
    void setFrameMetrics(FrameMetrics m) { m_metrics = m; }
    const FrameMetrics& frameMetrics() const { return m_metrics; }

    // ---- windows ----
    // Adds on top of the stack. `activate` also makes it the active window (never for popups).
    bool add(Window w, bool activate = false);
    bool remove(const WindowId& id);
    const Window* find(const WindowId& id) const;
    Window* find(const WindowId& id);
    const std::vector<Window>& windows() const { return m_windows; }  // in order of appearance
    bool updateShared(const WindowId& id, const SharedState& shared);

    // ---- geometry ----
    Rect frameRect(const Window& w) const;             // outer rectangle (popup: where its pixels go)
    Rect contentRect(const Window& w) const;           // area inside the decoration
    Presentation presentation(const Window& w) const;  // where the remote pixels are drawn, and at which scale
    bool decorated(const Window& w) const { return !w.popup && !w.shared.fullscreen && !w.fill; }
    bool moveTo(const WindowId& id, Point pos);  // transients move with it; leaves any snap slot
    // Local resize: the frame takes `frame` at once (pending size) until the endpoint confirms.
    GeometryRequest resizeTo(const WindowId& id, const Rect& frame);
    GeometryRequest snapTo(const WindowId& id, SnapSlot slot, std::optional<int> display = std::nullopt);
    GeometryRequest unsnap(const WindowId& id);      // back to the frame it had before snapping
    Size maximisedContentSize(int displayId) const;  // what a maximise request asks the endpoint for
    // Keeps the title bar reachable on the current displays (after a topology change or a restore).
    void clampAll();

    // ---- activation and stacking ----
    const WindowId& active() const { return m_active; }
    ActivateResult activate(const WindowId& id);
    void deactivate() { m_active.clear(); }
    bool raise(const WindowId& id);
    bool lower(const WindowId& id);
    // Bottom to top. With a desktop: only windows shown there (not minimised). Transients sit directly above their
    // parent, always-on-top windows above normal ones, popups above everything.
    std::vector<WindowId> stacking(std::optional<int> desktop = std::nullopt) const;
    // Most recently used first; top-level, non-popup windows (minimised ones included).
    std::vector<WindowId> mru(bool currentDesktopOnly) const;

    // ---- local state ----
    bool setMinimised(const WindowId& id, bool minimised);  // transients follow; the next MRU window is activated
    bool setAlwaysOnTop(const WindowId& id, bool on);
    bool setSticky(const WindowId& id, bool on);
    bool toggleShowDesktop();  // true = now showing the desktop
    bool showingDesktop() const { return m_showingDesktop; }
    bool shownOn(const Window& w, int desktop) const { return w.sticky || w.desktop == desktop; }
    bool visible(const Window& w) const;  // on the current desktop, not minimised (popups: as their parent)

    // ---- virtual desktops ----
    const std::vector<VirtualDesktop>& desktops() const { return m_desktops; }
    int currentDesktop() const { return m_current; }
    void setDesktops(std::vector<VirtualDesktop> desktops, int current);  // restore; at least one is kept
    bool setCurrentDesktop(int index);
    int addDesktop(std::string name = {}, std::string endpointId = {});
    int endpointDesktop(const std::string& endpointId) const;  // -1 = none
    bool isRemoteDesktop(int index) const;
    bool removeDesktop(int index);  // its windows move to the neighbour; the last desktop cannot be removed
    bool renameDesktop(int index, std::string name);
    bool setTiled(int index, bool enabled);
    void arrangeTiles();
    bool moveDesktop(int from, int to);  // reorder; windows stay on "their" desktop
    // Transients follow. Refused onto an endpoint's remote desktop (it shows one machine's screen), and for a fill
    // window (it lives on its own endpoint desktop).
    bool moveWindowToDesktop(const WindowId& id, int index);
    int windowCount(int desktop) const;  // top-level windows shown there

    static constexpr int kMaxDesktops = 20;

private:
    const Window* root(const Window& w) const;
    std::vector<Window*> transientsOf(const WindowId& id);
    void activateNext();
    void touchMru(const WindowId& id);
    void updateDisplay(Window& w);
    Rect clampFrame(const Rect& frame) const;

    std::vector<Display> m_displays;
    FrameMetrics m_metrics;
    std::vector<Window> m_windows;
    std::vector<WindowId> m_stack;  // bottom -> top, every window
    std::vector<WindowId> m_mru;    // front = most recent, top-level windows
    std::vector<VirtualDesktop> m_desktops;
    std::vector<WindowId> m_hiddenForShowDesktop;
    WindowId m_active;
    int m_current = 0;
    bool m_showingDesktop = false;
};

// Pulls a frame rectangle back so that at least `reach` pixels of its title bar lie inside some display's work
// area (the nearest one when it is entirely off screen). The size is untouched.
Rect clampToReachable(const Rect& frame, const std::vector<Display>& displays, int titleHeight, int reach = 64);

}  // namespace remotewm::desktop
