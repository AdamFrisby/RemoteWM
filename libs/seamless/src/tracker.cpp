#include "remotewm/seamless/tracker.h"

#include <algorithm>

namespace remotewm::seamless {

WindowTracker::WindowTracker(SessionId session, EndpointId endpoint, TrackerOptions options)
    : session_(session), endpoint_(endpoint), options_(options) {}

SurfaceRole WindowTracker::classify(const RemoteWindow& w) const noexcept {
    if (w.id == 0)
        return SurfaceRole::Ignored;
    if (w.state.minimised) {
        if (!options_.keepMinimised)
            return SurfaceRole::Ignored;
    } else if (!w.state.mapped) {
        return SurfaceRole::Ignored;
    }
    if (w.rect.w < options_.minSize || w.rect.h < options_.minSize)
        return SurfaceRole::Ignored;
    switch (w.type) {
        case WindowType::Dock:
            return options_.ignoreDocks ? SurfaceRole::Ignored : SurfaceRole::TopLevel;
        case WindowType::Desktop:
            return options_.ignoreDesktop ? SurfaceRole::Ignored : SurfaceRole::TopLevel;
        case WindowType::Tooltip:
            return options_.ignoreTooltips ? SurfaceRole::Ignored : SurfaceRole::ChildSurface;
        case WindowType::Notification:
            return options_.ignoreNotifications ? SurfaceRole::Ignored : SurfaceRole::ChildSurface;
        case WindowType::Menu:
        case WindowType::DropdownMenu:
        case WindowType::PopupMenu:
        case WindowType::Combo:
        case WindowType::Dnd:
            return SurfaceRole::ChildSurface;
        default:
            break;
    }
    // Unmanaged (override-redirect) windows of any other type are popups in practice.
    if (w.state.overrideRedirect)
        return SurfaceRole::ChildSurface;
    return SurfaceRole::TopLevel;
}

const TrackedWindow* WindowTracker::find(RemoteWindowId id) const noexcept {
    auto it = tracked_.find(id);
    return it == tracked_.end() ? nullptr : &it->second;
}

const TrackedWindow* WindowTracker::findLocal(LocalSurfaceId id) const noexcept {
    for (const auto& [_, t] : tracked_)
        if (t.localId == id)
            return &t;
    return nullptr;
}

std::optional<RemoteWindowId> WindowTracker::focused() const noexcept {
    for (const auto& [id, t] : tracked_)
        if (t.role == SurfaceRole::TopLevel && t.window.state.focused)
            return id;
    return std::nullopt;
}

std::vector<WindowEvent> WindowTracker::applySnapshot(const DesktopSnapshot& snapshot) {
    raw_.clear();
    for (const auto& w : snapshot.windows) {
        if (raw_.size() >= options_.maxTracked * 2)
            break;
        if (w.id != 0)
            raw_.insert_or_assign(w.id, w);
    }
    auto events = rebuild();
    for (auto& event : events)
        event.fromSnapshot = true;
    return events;
}

std::vector<WindowEvent> WindowTracker::upsert(const RemoteWindow& window) {
    if (window.id == 0)
        return {};
    if (!raw_.contains(window.id) && raw_.size() >= options_.maxTracked * 2)
        return {};
    raw_.insert_or_assign(window.id, window);
    return rebuild();
}

std::vector<WindowEvent> WindowTracker::remove(RemoteWindowId id) {
    if (raw_.erase(id) == 0)
        return {};
    return rebuild();
}

std::vector<WindowEvent> WindowTracker::reset() {
    raw_.clear();
    return rebuild();
}

std::vector<WindowEvent> WindowTracker::rebuild() {
    // 1. Classify, bottom-most first, respecting the cap.
    std::vector<const RemoteWindow*> order;
    order.reserve(raw_.size());
    for (const auto& [_, w] : raw_)
        order.push_back(&w);
    std::stable_sort(order.begin(), order.end(),
                     [](const RemoteWindow* a, const RemoteWindow* b) { return a->stacking < b->stacking; });

    std::map<RemoteWindowId, TrackedWindow> next;
    RemoteWindowId focusedTop = 0, topMost = 0;
    for (const RemoteWindow* w : order) {
        const SurfaceRole role = classify(*w);
        if (role == SurfaceRole::Ignored || next.size() >= options_.maxTracked)
            continue;
        TrackedWindow t;
        t.role = role;
        t.window = *w;
        t.window.session = session_;
        t.window.endpoint = endpoint_;
        if (role == SurfaceRole::TopLevel && !w->state.minimised) {
            topMost = w->id;
            if (w->state.focused)
                focusedTop = w->id;
        }
        next.emplace(w->id, std::move(t));
    }
    // 2. Resolve child attachment: declared parent chain -> focused top-level -> top-most top-level.
    for (auto it = next.begin(); it != next.end();) {
        TrackedWindow& t = it->second;
        if (t.role != SurfaceRole::ChildSurface) {
            ++it;
            continue;
        }
        RemoteWindowId p = t.window.parent;
        for (int hops = 0; hops < 8 && p != 0; ++hops) {
            auto pit = next.find(p);
            if (pit == next.end() || p == t.window.id) {
                p = 0;
                break;
            }
            if (pit->second.role == SurfaceRole::TopLevel)
                break;
            p = pit->second.window.parent;
        }
        if (p != 0 && (!next.contains(p) || next.at(p).role != SurfaceRole::TopLevel))
            p = 0;
        if (p == 0)
            p = focusedTop != 0 ? focusedTop : topMost;
        if (p == 0) {
            it = next.erase(it);
            continue;
        }  // orphan popup: nothing to attach to, do not show
        t.attachedTo = p;
        ++it;
    }
    // 3. Diff.
    std::vector<WindowEvent> removed, added, changed;
    for (const auto& [id, old] : tracked_)
        if (!next.contains(id))
            removed.push_back({WindowEvent::Kind::Removed, 0, old});
    for (const RemoteWindow* w : order) {
        auto nit = next.find(w->id);
        if (nit == next.end())
            continue;
        TrackedWindow& t = nit->second;
        auto oit = tracked_.find(w->id);
        if (oit == tracked_.end()) {
            t.localId = nextLocal_++;
            added.push_back({WindowEvent::Kind::Added, 0, t});
            continue;
        }
        const TrackedWindow& o = oit->second;
        t.localId = o.localId;
        std::uint32_t bits = 0;
        const RemoteWindow &a = o.window, &b = t.window;
        if (a.rect != b.rect)
            bits |= kChangedGeometry;
        if (a.title != b.title)
            bits |= kChangedTitle;
        if (a.state != b.state)
            bits |= kChangedState;
        if (a.stacking != b.stacking)
            bits |= kChangedStacking;
        if (a.parent != b.parent || o.attachedTo != t.attachedTo)
            bits |= kChangedParent;
        if (a.appId != b.appId || a.pid != b.pid || a.type != b.type || a.frame != b.frame)
            bits |= kChangedOther;
        if (o.role != t.role)
            bits |= kChangedRole;
        if (a.wmClass != b.wmClass || a.wmInstance != b.wmInstance || a.role != b.role ||
            a.transientFor != b.transientFor || a.hints != b.hints || a.iconSerial != b.iconSerial ||
            a.desktopFile != b.desktopFile || a.volumePercent != b.volumePercent || a.audioMuted != b.audioMuted)
            bits |= kChangedMeta;
        if (a.focusClient != b.focusClient)
            bits |= kChangedFocusClient;
        if (bits != 0)
            changed.push_back({WindowEvent::Kind::Changed, bits, t});
    }
    tracked_ = std::move(next);
    std::vector<WindowEvent> out;
    out.reserve(removed.size() + added.size() + changed.size());
    for (auto* v : {&removed, &added, &changed})
        for (auto& e : *v)
            out.push_back(std::move(e));
    return out;
}

}  // namespace remotewm::seamless
