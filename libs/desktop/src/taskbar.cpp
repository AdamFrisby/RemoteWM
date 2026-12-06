#include "remotewm/desktop/taskbar.h"

#include <algorithm>

namespace remotewm::desktop {

std::string Taskbar::appKeyForAppId(std::string_view appId) {
    if (appId.ends_with(".desktop"))
        appId.remove_suffix(8);
    std::string out;
    for (const char c : appId.substr(0, 128))
        out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    return out;
}

std::string Taskbar::entryKey(std::string_view endpointId, std::string_view appKey) {
    std::string key(endpointId);
    key += '|';
    key += appKey;
    return key;
}

bool Taskbar::isPinned(std::string_view endpointId, std::string_view appId) const {
    return std::any_of(m_pinned.begin(), m_pinned.end(),
                       [&](const PinnedApp& p) { return p.endpointId == endpointId && p.appId == appId; });
}

void Taskbar::setPinned(std::vector<PinnedApp> pinned) {
    m_pinned.clear();
    for (PinnedApp& p : pinned)
        pin(std::move(p));
}

bool Taskbar::pin(PinnedApp app) {
    if (app.endpointId.empty() || app.appId.empty() || isPinned(app.endpointId, app.appId) || m_pinned.size() >= 256)
        return false;
    const std::string key = entryKey(app.endpointId, appKeyForAppId(app.appId));
    if (std::find(m_order.begin(), m_order.end(), key) == m_order.end())
        m_order.push_back(key);
    m_pinned.push_back(std::move(app));
    return true;
}

bool Taskbar::unpin(std::string_view endpointId, std::string_view appId) {
    const auto it = std::find_if(m_pinned.begin(), m_pinned.end(),
                                 [&](const PinnedApp& p) { return p.endpointId == endpointId && p.appId == appId; });
    if (it == m_pinned.end())
        return false;
    m_pinned.erase(it);
    return true;
}

bool Taskbar::reorder(std::string_view key, int toIndex) {
    const auto it =
        std::find_if(m_entries.begin(), m_entries.end(), [&](const TaskbarEntry& e) { return e.key == key; });
    if (it == m_entries.end() || toIndex < 0 || toIndex >= static_cast<int>(m_entries.size()))
        return false;
    const int from = static_cast<int>(it - m_entries.begin());
    if (from == toIndex)
        return false;
    TaskbarEntry e = std::move(*it);
    m_entries.erase(it);
    m_entries.insert(m_entries.begin() + toIndex, std::move(e));
    m_order.clear();
    for (const TaskbarEntry& x : m_entries)
        m_order.push_back(x.key);
    return true;
}

const std::vector<TaskbarEntry>& Taskbar::update(const std::vector<TaskbarWindow>& windows, const WindowId& active) {
    std::vector<TaskbarEntry> entries;
    const auto entryFor = [&](const std::string& key) -> TaskbarEntry* {
        for (TaskbarEntry& e : entries)
            if (e.key == key)
                return &e;
        return nullptr;
    };
    for (const PinnedApp& p : m_pinned) {
        TaskbarEntry e;
        e.endpointId = p.endpointId;
        e.appId = p.appId;
        e.appKey = appKeyForAppId(p.appId);
        e.key = entryKey(e.endpointId, e.appKey);
        e.name = p.name;
        e.pinned = true;
        if (!entryFor(e.key))
            entries.push_back(std::move(e));
    }
    for (const TaskbarWindow& w : windows) {
        // A window belongs to a pinned application when its desktop file or its app key says so.
        std::string groupKey = entryKey(w.endpointId, w.appKey);
        for (const PinnedApp& p : m_pinned)
            if (p.endpointId == w.endpointId &&
                ((!w.appId.empty() && w.appId == p.appId) || appKeyForAppId(p.appId) == w.appKey))
                groupKey = entryKey(p.endpointId, appKeyForAppId(p.appId));
        TaskbarEntry* e = entryFor(groupKey);
        if (!m_grouped && e && e->running) {
            // Ungrouped: the first window uses the application's entry, every further one gets its own.
            groupKey += '#' + w.id;
            e = nullptr;
        }
        if (!e) {
            TaskbarEntry fresh;
            fresh.key = groupKey;
            fresh.endpointId = w.endpointId;
            fresh.appKey = w.appKey;
            fresh.appId = w.appId;
            fresh.name = w.appName;
            entries.push_back(std::move(fresh));
            e = &entries.back();
        }
        if (e->appId.empty())
            e->appId = w.appId;
        if (e->name.empty())
            e->name = w.appName;
        e->running = true;
        e->urgent = e->urgent || w.urgent;
        e->active = e->active || (!active.empty() && w.id == active);
        e->windowIds.push_back(w.id);
    }
    // Keep known entries where they were; append the new ones in the order they appeared.
    std::vector<std::string> order;
    for (const std::string& key : m_order)
        if (entryFor(key) && std::find(order.begin(), order.end(), key) == order.end())
            order.push_back(key);
    for (const TaskbarEntry& e : entries)
        if (std::find(order.begin(), order.end(), e.key) == order.end())
            order.push_back(e.key);
    m_entries.clear();
    for (const std::string& key : order)
        m_entries.push_back(std::move(*entryFor(key)));
    m_order = std::move(order);
    return m_entries;
}

}  // namespace remotewm::desktop
