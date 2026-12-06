#include "remotewm/desktop/switcher.h"

#include <algorithm>

namespace remotewm::desktop {

bool Switcher::begin(const WindowModel& model, Options options, bool backward) {
    m_options = options;
    m_candidates.clear();
    m_index = 0;
    m_active = false;
    const Window* current = model.find(model.active());
    std::vector<std::pair<std::string, std::string>> seenApps;
    for (const WindowId& id : model.mru(options.currentDesktopOnly)) {
        const Window* w = model.find(id);
        if (!w || w->popup)
            continue;
        if (!w->parentId.empty() && model.find(w->parentId))
            continue;  // dialogs are reached through their parent
        if (options.mode == Mode::SameApp && current &&
            (w->endpointId != current->endpointId || w->appKey != current->appKey))
            continue;
        if (options.mode == Mode::Apps) {
            const std::pair<std::string, std::string> app{w->endpointId, w->appKey};
            if (std::find(seenApps.begin(), seenApps.end(), app) != seenApps.end())
                continue;
            seenApps.push_back(app);
        }
        m_candidates.push_back(id);
    }
    if (m_candidates.empty())
        return false;
    m_active = true;
    const int n = static_cast<int>(m_candidates.size());
    // With an active window at the front of the list the first step leaves it; without one the front is the target.
    const bool frontIsActive = !model.active().empty() && m_candidates.front() == model.active();
    if (backward)
        m_index = frontIsActive ? n - 1 : (n > 1 ? n - 1 : 0);
    else
        m_index = frontIsActive && n > 1 ? 1 : 0;
    return true;
}

WindowId Switcher::selected() const {
    return m_active && m_index >= 0 && m_index < static_cast<int>(m_candidates.size())
               ? m_candidates[static_cast<std::size_t>(m_index)]
               : WindowId{};
}

void Switcher::step(int delta) {
    if (!m_active || m_candidates.empty())
        return;
    const int n = static_cast<int>(m_candidates.size());
    m_index = ((m_index + delta) % n + n) % n;
}

bool Switcher::select(int index) {
    if (!m_active || index < 0 || index >= static_cast<int>(m_candidates.size()))
        return false;
    m_index = index;
    return true;
}

std::optional<WindowId> Switcher::commit() {
    if (!m_active)
        return std::nullopt;
    const WindowId id = selected();
    cancel();
    return id.empty() ? std::nullopt : std::optional(id);
}

void Switcher::cancel() {
    m_active = false;
    m_candidates.clear();
    m_index = 0;
}

std::optional<WindowId> Switcher::onKey(Key key) {
    switch (key) {
        case Key::Next:
            step(1);
            break;
        case Key::Previous:
            step(-1);
            break;
        case Key::Cancel:
            cancel();
            break;
        case Key::ModifierReleased:
            return commit();
    }
    return std::nullopt;
}

void Switcher::windowRemoved(const WindowId& id) {
    if (!m_active)
        return;
    const auto it = std::find(m_candidates.begin(), m_candidates.end(), id);
    if (it == m_candidates.end())
        return;
    const int at = static_cast<int>(it - m_candidates.begin());
    m_candidates.erase(it);
    if (m_candidates.empty()) {
        cancel();
        return;
    }
    if (at < m_index || m_index >= static_cast<int>(m_candidates.size()))
        m_index = std::max(0, m_index - 1);
}

}  // namespace remotewm::desktop
