// Taskbar grouping model: one entry per (endpoint, application), pinned applications that are not running shown
// as launchers, and an order that stays put while windows come and go (new entries append; the user's reordering
// is kept). Ungrouped mode gives every window its own entry.
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/desktop/window_model.h"

namespace remotewm::desktop {

struct PinnedApp {
    std::string endpointId, appId, name;  // appId = catalogue id, e.g. "firefox.desktop"
    friend bool operator==(const PinnedApp&, const PinnedApp&) = default;
};

struct TaskbarWindow {
    WindowId id;
    std::string endpointId, appKey;
    std::string appId;    // desktop file reported for the window ("" = unknown)
    std::string appName;  // display name
    bool urgent = false;
};

struct TaskbarEntry {
    std::string key;
    std::string endpointId, appKey, appId, name;
    bool pinned = false, running = false, active = false, urgent = false;
    std::vector<WindowId> windowIds;  // in order of appearance
    friend bool operator==(const TaskbarEntry&, const TaskbarEntry&) = default;
};

class Taskbar {
public:
    static std::string appKeyForAppId(std::string_view appId);  // "Firefox.desktop" -> "firefox"
    static std::string entryKey(std::string_view endpointId, std::string_view appKey);

    void setGrouped(bool grouped) { m_grouped = grouped; }
    bool grouped() const { return m_grouped; }
    void setPinned(std::vector<PinnedApp> pinned);
    const std::vector<PinnedApp>& pinned() const { return m_pinned; }
    bool pin(PinnedApp app);
    bool unpin(std::string_view endpointId, std::string_view appId);
    bool isPinned(std::string_view endpointId, std::string_view appId) const;
    void setOrder(std::vector<std::string> keys) { m_order = std::move(keys); }
    const std::vector<std::string>& order() const { return m_order; }
    // Moves an entry to position `toIndex` of the current entry list.
    bool reorder(std::string_view key, int toIndex);

    // Recomputes the entries from the running windows (top-level, in order of appearance) and the active window.
    const std::vector<TaskbarEntry>& update(const std::vector<TaskbarWindow>& windows, const WindowId& active);
    const std::vector<TaskbarEntry>& entries() const { return m_entries; }

private:
    std::vector<PinnedApp> m_pinned;
    std::vector<std::string> m_order;
    std::vector<TaskbarEntry> m_entries;
    bool m_grouped = true;
};

}  // namespace remotewm::desktop
