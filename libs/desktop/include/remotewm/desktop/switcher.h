// Alt+Tab state machine. Candidates are a snapshot of the model's MRU order taken when the switcher opens; the
// selection moves with Tab / Shift+Tab, is committed when the modifier is released and dropped on Esc.
#pragma once
#include <optional>
#include <vector>

#include "remotewm/desktop/window_model.h"

namespace remotewm::desktop {

class Switcher {
public:
    enum class Mode : std::uint8_t {
        Windows,  // every window
        SameApp,  // windows of the active window's application (Alt+` variant)
        Apps,     // one entry per application: its most recently used window
    };
    struct Options {
        Mode mode = Mode::Windows;
        bool currentDesktopOnly = true;
    };
    enum class Key : std::uint8_t { Next, Previous, Cancel, ModifierReleased };

    // Opens with the selection one step away from the active window. False (and closed) without candidates.
    bool begin(const WindowModel& model, Options options, bool backward = false);
    bool active() const { return m_active; }
    const Options& options() const { return m_options; }
    const std::vector<WindowId>& candidates() const { return m_candidates; }
    int index() const { return m_index; }
    WindowId selected() const;
    void step(int delta);  // wraps
    bool select(int index);
    // The window to activate; closes the switcher.
    std::optional<WindowId> commit();
    void cancel();
    // Next / Previous step; Cancel closes; ModifierReleased commits and returns the window to activate.
    std::optional<WindowId> onKey(Key key);
    void windowRemoved(const WindowId& id);  // a candidate went away while the switcher is open

private:
    bool m_active = false;
    Options m_options;
    std::vector<WindowId> m_candidates;
    int m_index = 0;
};

}  // namespace remotewm::desktop
