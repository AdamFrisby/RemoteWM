#include "remotewm/desktop/window_model.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <utility>

namespace remotewm::desktop {

namespace {
constexpr int kMaxDepth = 32;  // parent chains come from the endpoint: never trust them to terminate

template <typename T>
void eraseValue(std::vector<T>& v, const T& value) {
    v.erase(std::remove(v.begin(), v.end(), value), v.end());
}
long long distanceSq(Point p, const Rect& r) {
    const long long dx = p.x < r.x ? r.x - p.x : p.x >= r.right() ? p.x - r.right() + 1 : 0;
    const long long dy = p.y < r.y ? r.y - p.y : p.y >= r.bottom() ? p.y - r.bottom() + 1 : 0;
    return dx * dx + dy * dy;
}
}  // namespace

Rect clampToReachable(const Rect& frame, const std::vector<Display>& displays, int titleHeight, int reach) {
    if (displays.empty())
        return frame;
    const Rect title{frame.x, frame.y, std::max(1, frame.w), std::max(1, titleHeight)};
    const Display* best = nullptr;
    long long bestArea = -1, bestDist = std::numeric_limits<long long>::max();
    for (const Display& d : displays) {
        const Rect wa = d.workArea();
        const long long a = title.intersected(wa).area();
        const long long dist = distanceSq(title.centre(), wa);
        if (a > bestArea || (a == bestArea && dist < bestDist)) {
            best = &d;
            bestArea = a;
            bestDist = dist;
        }
    }
    const Rect wa = best->workArea();
    const int need = std::min({reach, title.w, wa.w});
    Rect out = frame;
    out.x = std::clamp(out.x, wa.x - title.w + need, wa.right() - need);
    out.y = std::clamp(out.y, wa.y, std::max(wa.y, wa.bottom() - title.h));
    return out;
}

WindowModel::WindowModel() {
    m_desktops.push_back({"Desktop 1"});
}

// ---------------- displays ----------------

void WindowModel::setDisplays(std::vector<Display> displays) {
    m_displays = std::move(displays);
    for (Window& w : m_windows)
        if (!display(w.display))
            w.display = primaryDisplay();
}

const Display* WindowModel::display(int id) const {
    for (const Display& d : m_displays)
        if (d.id == id)
            return &d;
    return nullptr;
}

int WindowModel::primaryDisplay() const {
    for (const Display& d : m_displays)
        if (d.primary)
            return d.id;
    return m_displays.empty() ? 0 : m_displays.front().id;
}

Rect WindowModel::workArea(int displayId) const {
    const Display* d = display(displayId);
    if (!d)
        d = display(primaryDisplay());
    return d ? d->workArea() : Rect{};
}

int WindowModel::displayAt(Point p) const {
    int best = primaryDisplay();
    long long bestDist = std::numeric_limits<long long>::max();
    for (const Display& d : m_displays) {
        const long long dist = distanceSq(p, d.geometry);
        if (dist < bestDist) {
            best = d.id;
            bestDist = dist;
        }
    }
    return best;
}

// ---------------- windows ----------------

const Window* WindowModel::find(const WindowId& id) const {
    for (const Window& w : m_windows)
        if (w.id == id)
            return &w;
    return nullptr;
}

Window* WindowModel::find(const WindowId& id) {
    return const_cast<Window*>(std::as_const(*this).find(id));
}

const Window* WindowModel::root(const Window& w) const {
    const Window* cur = &w;
    for (int depth = 0; depth < kMaxDepth && !cur->parentId.empty(); ++depth) {
        const Window* parent = find(cur->parentId);
        if (!parent || parent == cur)
            break;
        cur = parent;
    }
    return cur;
}

std::vector<Window*> WindowModel::transientsOf(const WindowId& id) {
    // Non-popup descendants, breadth first.
    std::vector<Window*> out;
    std::vector<WindowId> frontier{id};
    for (int depth = 0; depth < kMaxDepth && !frontier.empty(); ++depth) {
        std::vector<WindowId> next;
        for (Window& w : m_windows)
            if (!w.popup && !w.parentId.empty() && w.id != id &&
                std::find(frontier.begin(), frontier.end(), w.parentId) != frontier.end() &&
                std::find(out.begin(), out.end(), &w) == out.end()) {
                out.push_back(&w);
                next.push_back(w.id);
            }
        frontier = std::move(next);
    }
    return out;
}

bool WindowModel::add(Window w, bool activateIt) {
    if (w.id.empty() || find(w.id))
        return false;
    // A parent chain that leads back to this window (or never ends) makes it a top-level window.
    WindowId cur = w.parentId;
    for (int depth = 0; !cur.empty(); ++depth) {
        const Window* p = find(cur);
        if (cur == w.id || depth >= kMaxDepth) {
            w.parentId.clear();
            break;
        }
        if (!p)
            break;
        cur = p->parentId;
    }
    if (w.popup && w.parentId.empty())
        w.popup = false;  // a popup without an owner is shown like any window
    if (w.desktop < 0 || w.desktop >= static_cast<int>(m_desktops.size()))
        w.desktop = m_current;
    if (!display(w.display))
        w.display = primaryDisplay();
    const WindowId id = w.id;
    const bool popup = w.popup;
    m_windows.push_back(std::move(w));
    m_stack.push_back(id);
    if (!popup) {
        m_mru.push_back(id);
        if (activateIt)
            activate(id);
    }
    return true;
}

bool WindowModel::remove(const WindowId& id) {
    const auto it = std::find_if(m_windows.begin(), m_windows.end(), [&](const Window& w) { return w.id == id; });
    if (it == m_windows.end())
        return false;
    m_windows.erase(it);
    eraseValue(m_stack, id);
    eraseValue(m_mru, id);
    eraseValue(m_hiddenForShowDesktop, id);
    if (m_active == id) {
        m_active.clear();
        activateNext();
    }
    return true;
}

bool WindowModel::updateShared(const WindowId& id, const SharedState& shared) {
    Window* w = find(id);
    if (!w)
        return false;
    bool changed = !(w->shared == shared);
    w->shared = shared;
    if (w->pendingSize && *w->pendingSize == shared.size) {
        w->pendingSize.reset();
        changed = true;
    }
    return changed;
}

// ---------------- geometry ----------------

Rect WindowModel::frameRect(const Window& w) const {
    if (w.popup) {
        const Window* parent = find(w.parentId);
        if (!parent || parent == &w || parent->popup)
            parent = root(w) != &w ? root(w) : nullptr;
        if (!parent)
            return {w.pos.x, w.pos.y, w.shared.size.w, w.shared.size.h};
        // Offsets are relative to the direct parent; a submenu's parent is itself a popup with its own offset.
        Point off = w.popupOffset;
        const Window* cur = find(w.parentId);
        for (int depth = 0; depth < kMaxDepth && cur && cur->popup && cur != parent; ++depth) {
            off.x += cur->popupOffset.x;
            off.y += cur->popupOffset.y;
            cur = find(cur->parentId);
        }
        const Presentation p = presentation(*parent);
        return {p.dest.x + static_cast<int>(std::lround(off.x * p.scale)),
                p.dest.y + static_cast<int>(std::lround(off.y * p.scale)),
                std::max(1, static_cast<int>(std::lround(w.shared.size.w * p.scale))),
                std::max(1, static_cast<int>(std::lround(w.shared.size.h * p.scale)))};
    }
    if (w.fill)
        return workArea(w.display);
    if (w.shared.fullscreen) {
        const Display* d = display(w.display);
        return d ? d->geometry : workArea(w.display);
    }
    if (w.shared.maximised)
        return workArea(w.display);
    if (w.tile)
        return *w.tile;
    if (w.snap != SnapSlot::None)
        return snapRect(w.snap, workArea(w.display));
    const Size outer = m_metrics.outer(w.pendingSize ? *w.pendingSize : w.shared.size);
    return {w.pos.x, w.pos.y, outer.w, outer.h};
}

Rect WindowModel::contentRect(const Window& w) const {
    const Rect f = frameRect(w);
    if (!decorated(w))
        return f;
    if (w.shared.maximised)  // title bar only
        return {f.x, f.y + m_metrics.title, f.w, std::max(1, f.h - m_metrics.title)};
    const Size c = m_metrics.content(f.size());
    return {f.x + m_metrics.border, f.y + m_metrics.border + m_metrics.title, c.w, c.h};
}

Presentation WindowModel::presentation(const Window& w) const {
    if (w.popup) {
        const Window* r = root(w);
        Presentation p;
        p.dest = frameRect(w);
        p.scale = r != &w ? presentation(*r).scale : 1.0;
        return p;
    }
    const Rect area = contentRect(w);
    if (w.fill || w.tile)
        return fitContent(w.shared.size, area, true);
    if (!w.shared.maximised && !w.shared.fullscreen && w.snap == SnapSlot::None) {
        // A free window shows its pixels 1:1 from the top-left corner; while a local resize is pending the frame
        // already has the new size and the pixels catch up.
        Presentation p;
        p.dest = {area.x, area.y, w.shared.size.w, w.shared.size.h};
        p.letterboxed = w.shared.size.w < area.w || w.shared.size.h < area.h;
        return p;
    }
    return fitContent(w.shared.size, area, true);
}

void WindowModel::updateDisplay(Window& w) {
    if (m_displays.empty())
        return;
    const Rect f = frameRect(w);
    w.display = displayAt({f.x + f.w / 2, f.y + m_metrics.title / 2});
}

bool WindowModel::moveTo(const WindowId& id, Point pos) {
    Window* w = find(id);
    if (!w || w->popup || w->fill || w->shared.maximised || w->shared.fullscreen)
        return false;
    const Point from = w->snap != SnapSlot::None ? frameRect(*w).topLeft() : w->pos;
    if (w->snap != SnapSlot::None) {
        w->snap = SnapSlot::None;
        w->restore.reset();
    }
    const int dx = pos.x - from.x, dy = pos.y - from.y;
    w->pos = pos;
    updateDisplay(*w);
    for (Window* t : transientsOf(id)) {
        if (t->snap != SnapSlot::None || t->shared.maximised || t->shared.fullscreen)
            continue;
        t->pos.x += dx;
        t->pos.y += dy;
        updateDisplay(*t);
    }
    return true;
}

GeometryRequest WindowModel::resizeTo(const WindowId& id, const Rect& frame) {
    Window* w = find(id);
    if (!w || w->popup || w->fill || w->shared.maximised || w->shared.fullscreen)
        return {};
    const Size content = applySizeHints(m_metrics.content(frame.size()), w->shared.hints);
    w->snap = SnapSlot::None;
    w->restore.reset();
    w->pos = frame.topLeft();
    if (content == w->shared.size)
        w->pendingSize.reset();
    else
        w->pendingSize = content;
    updateDisplay(*w);
    return {true, w->pos, content, content != w->shared.size};
}

GeometryRequest WindowModel::snapTo(const WindowId& id, SnapSlot slot, std::optional<int> displayId) {
    if (slot == SnapSlot::None)
        return unsnap(id);
    Window* w = find(id);
    if (!w || w->popup || w->fill || slot == SnapSlot::Maximised || w->shared.fullscreen)
        return {};
    if (w->snap == SnapSlot::None && !w->restore) {
        const Size outer = m_metrics.outer(w->pendingSize ? *w->pendingSize : w->shared.size);
        w->restore = Rect{w->pos.x, w->pos.y, outer.w, outer.h};
    }
    if (displayId && display(*displayId))
        w->display = *displayId;
    const Rect r = snapRect(slot, workArea(w->display));
    w->snap = slot;
    w->pos = r.topLeft();
    w->pendingSize.reset();
    const Size content = applySizeHints(m_metrics.content(r.size()), w->shared.hints);
    return {true, w->pos, content, content != w->shared.size};
}

GeometryRequest WindowModel::unsnap(const WindowId& id) {
    Window* w = find(id);
    if (!w || w->snap == SnapSlot::None)
        return {};
    const Rect snapped = frameRect(*w);
    Rect r = w->restore
                 ? *w->restore
                 : Rect{snapped.x, snapped.y, m_metrics.outer(w->shared.size).w, m_metrics.outer(w->shared.size).h};
    r = clampFrame(r);
    w->snap = SnapSlot::None;
    w->restore.reset();
    w->pos = r.topLeft();
    const Size content = applySizeHints(m_metrics.content(r.size()), w->shared.hints);
    if (content == w->shared.size)
        w->pendingSize.reset();
    else
        w->pendingSize = content;
    updateDisplay(*w);
    return {true, w->pos, content, content != w->shared.size};
}

Size WindowModel::maximisedContentSize(int displayId) const {
    const Rect wa = workArea(displayId);
    return {std::max(1, wa.w), std::max(1, wa.h - m_metrics.title)};
}

Rect WindowModel::clampFrame(const Rect& frame) const {
    return clampToReachable(frame, m_displays, m_metrics.title + m_metrics.border);
}

void WindowModel::clampAll() {
    for (Window& w : m_windows) {
        if (!display(w.display))
            w.display = primaryDisplay();
        if (w.popup || w.fill)
            continue;
        const Size outer = m_metrics.outer(w.pendingSize ? *w.pendingSize : w.shared.size);
        const Rect r = clampFrame({w.pos.x, w.pos.y, outer.w, outer.h});
        w.pos = r.topLeft();
        if (w.snap == SnapSlot::None && !w.shared.maximised && !w.shared.fullscreen)
            updateDisplay(w);
    }
}

// ---------------- activation and stacking ----------------

void WindowModel::touchMru(const WindowId& id) {
    eraseValue(m_mru, id);
    m_mru.insert(m_mru.begin(), id);
}

bool WindowModel::raise(const WindowId& id) {
    const Window* w = find(id);
    if (!w)
        return false;
    const Window* r = root(*w);
    // The whole family goes to the top keeping its order, then the window itself above its siblings.
    std::vector<WindowId> family;
    for (const WindowId& s : m_stack)
        if (const Window* c = find(s); c && root(*c) == r && s != id)
            family.push_back(s);
    for (const WindowId& s : family)
        eraseValue(m_stack, s);
    eraseValue(m_stack, id);
    m_stack.insert(m_stack.end(), family.begin(), family.end());
    m_stack.push_back(id);
    return true;
}

bool WindowModel::lower(const WindowId& id) {
    const Window* w = find(id);
    if (!w)
        return false;
    const Window* r = root(*w);
    std::vector<WindowId> family;
    for (const WindowId& s : m_stack)
        if (const Window* c = find(s); c && root(*c) == r)
            family.push_back(s);
    for (const WindowId& s : family)
        eraseValue(m_stack, s);
    m_stack.insert(m_stack.begin(), family.begin(), family.end());
    return true;
}

ActivateResult WindowModel::activate(const WindowId& id) {
    ActivateResult res;
    Window* w = find(id);
    if (!w)
        return res;
    for (int depth = 0; depth < kMaxDepth && w->popup; ++depth) {  // a popup stands for its owner
        Window* parent = find(w->parentId);
        if (!parent)
            return res;
        w = parent;
    }
    for (int depth = 0; depth < kMaxDepth; ++depth) {  // a modal transient blocks its parent
        Window* modal = nullptr;
        for (const WindowId& s : m_stack)
            if (Window* c = find(s); c && c->modal && !c->popup && c->parentId == w->id && c != w)
                modal = c;  // topmost
        if (!modal)
            break;
        w = modal;
    }
    const WindowId target = w->id;
    if (w->minimised) {
        res.unminimised = true;
        w->minimised = false;
        for (Window* t : transientsOf(target))
            t->minimised = false;
        Window* cur = w;
        for (int depth = 0; depth < kMaxDepth && !cur->parentId.empty(); ++depth) {
            Window* parent = find(cur->parentId);
            if (!parent || parent == cur)
                break;
            parent->minimised = false;
            cur = parent;
        }
    }
    if (!shownOn(*w, m_current)) {
        m_current = w->desktop;
        res.switchedDesktop = m_current;
    }
    raise(target);
    touchMru(target);
    m_active = target;
    m_showingDesktop = false;
    m_hiddenForShowDesktop.clear();
    res.ok = true;
    res.activated = target;
    return res;
}

void WindowModel::activateNext() {
    for (const WindowId& id : m_mru) {
        const Window* w = find(id);
        if (w && visible(*w)) {
            m_active = id;
            raise(id);
            return;
        }
    }
    m_active.clear();
}

std::vector<WindowId> WindowModel::stacking(std::optional<int> desktop) const {
    auto shown = [&](const Window& w) { return !desktop || (shownOn(w, *desktop) && !w.minimised); };
    std::vector<WindowId> out;
    const auto emit = [&](const auto& self, const Window& w, int depth) -> void {
        if (shown(w))
            out.push_back(w.id);
        if (depth >= kMaxDepth)
            return;
        for (const WindowId& s : m_stack)
            if (const Window* c = find(s); c && !c->popup && c != &w && c->parentId == w.id)
                self(self, *c, depth + 1);
    };
    for (const bool onTop : {false, true})
        for (const WindowId& s : m_stack) {
            const Window* w = find(s);
            if (!w || w->popup || w->alwaysOnTop != onTop)
                continue;
            if (!w->parentId.empty() && find(w->parentId) && find(w->parentId) != w)
                continue;  // emitted with its parent
            emit(emit, *w, 0);
        }
    // Popups above everything, in the order of the windows they belong to.
    const std::size_t tops = out.size();
    const auto popups = [&](const auto& self, const WindowId& owner, int depth) -> void {
        if (depth >= kMaxDepth)
            return;
        for (const WindowId& s : m_stack)
            if (const Window* c = find(s); c && c->popup && c->parentId == owner && c->id != owner) {
                out.push_back(c->id);
                self(self, c->id, depth + 1);
            }
    };
    for (std::size_t i = 0; i < tops; ++i) {
        const WindowId owner = out[i];
        popups(popups, owner, 0);
    }
    return out;
}

std::vector<WindowId> WindowModel::mru(bool currentDesktopOnly) const {
    std::vector<WindowId> out;
    for (const WindowId& id : m_mru)
        if (const Window* w = find(id); w && (!currentDesktopOnly || shownOn(*w, m_current)))
            out.push_back(id);
    return out;
}

// ---------------- local state ----------------

bool WindowModel::visible(const Window& w) const {
    if (w.popup) {
        const Window* r = root(w);
        return r != &w && !r->popup && visible(*r);
    }
    return shownOn(w, m_current) && !w.minimised;
}

bool WindowModel::setMinimised(const WindowId& id, bool minimised) {
    Window* w = find(id);
    if (!w || w->popup)
        return false;
    m_showingDesktop = false;
    m_hiddenForShowDesktop.clear();
    if (w->minimised == minimised)
        return false;
    w->minimised = minimised;
    for (Window* t : transientsOf(id))
        t->minimised = minimised;
    if (!minimised) {
        Window* cur = w;
        for (int depth = 0; depth < kMaxDepth && !cur->parentId.empty(); ++depth) {
            Window* parent = find(cur->parentId);
            if (!parent || parent == cur)
                break;
            parent->minimised = false;
            cur = parent;
        }
    } else if (const Window* a = find(m_active); a && a->minimised) {
        m_active.clear();
        activateNext();
    }
    return true;
}

bool WindowModel::setAlwaysOnTop(const WindowId& id, bool on) {
    Window* w = find(id);
    if (!w || w->popup || w->alwaysOnTop == on)
        return false;
    w->alwaysOnTop = on;
    return true;
}

bool WindowModel::setSticky(const WindowId& id, bool on) {
    Window* w = find(id);
    if (!w || w->popup || w->fill || w->sticky == on)
        return false;
    w->sticky = on;
    for (Window* t : transientsOf(id))
        t->sticky = on;
    if (!on) {
        // Unsticking leaves it on the desktop the user is looking at.
        w->desktop = m_current;
        for (Window* t : transientsOf(id))
            t->desktop = m_current;
    }
    return true;
}

bool WindowModel::toggleShowDesktop() {
    if (!m_showingDesktop) {
        std::vector<WindowId> hidden;
        for (Window& w : m_windows)
            if (!w.popup && !w.fill && visible(w))
                hidden.push_back(w.id);
        if (hidden.empty())
            return false;
        for (const WindowId& id : hidden)
            find(id)->minimised = true;
        m_hiddenForShowDesktop = std::move(hidden);
        m_active.clear();
        m_showingDesktop = true;
        return true;
    }
    for (const WindowId& id : m_hiddenForShowDesktop)
        if (Window* w = find(id))
            w->minimised = false;
    m_hiddenForShowDesktop.clear();
    m_showingDesktop = false;
    activateNext();
    return false;
}

// ---------------- virtual desktops ----------------

void WindowModel::setDesktops(std::vector<VirtualDesktop> desktops, int current) {
    if (desktops.empty())
        desktops.push_back({"Desktop 1"});
    if (desktops.size() > static_cast<std::size_t>(kMaxDesktops))
        desktops.resize(kMaxDesktops);
    m_desktops = std::move(desktops);
    const int last = static_cast<int>(m_desktops.size()) - 1;
    m_current = std::clamp(current, 0, last);
    for (Window& w : m_windows)
        w.desktop = std::clamp(w.desktop, 0, last);
    if (const Window* a = find(m_active); !a || !visible(*a)) {
        m_active.clear();
        activateNext();
    }
}

bool WindowModel::setCurrentDesktop(int index) {
    if (index < 0 || index >= static_cast<int>(m_desktops.size()) || index == m_current)
        return false;
    m_current = index;
    m_showingDesktop = false;
    m_hiddenForShowDesktop.clear();
    if (const Window* a = find(m_active); !a || !visible(*a)) {
        m_active.clear();
        activateNext();
    }
    return true;
}

int WindowModel::addDesktop(std::string name, std::string endpointId) {
    if (m_desktops.size() >= static_cast<std::size_t>(kMaxDesktops))
        return -1;
    if (!endpointId.empty() && endpointDesktop(endpointId) >= 0)
        return -1;
    if (name.empty())
        name = "Desktop " + std::to_string(m_desktops.size() + 1);
    m_desktops.push_back({std::move(name), std::move(endpointId)});
    return static_cast<int>(m_desktops.size()) - 1;
}

int WindowModel::endpointDesktop(const std::string& endpointId) const {
    if (endpointId.empty())
        return -1;
    for (std::size_t i = 0; i < m_desktops.size(); ++i)
        if (m_desktops[i].endpointId == endpointId)
            return static_cast<int>(i);
    return -1;
}

bool WindowModel::isRemoteDesktop(int index) const {
    return index >= 0 && index < static_cast<int>(m_desktops.size()) &&
           !m_desktops[static_cast<std::size_t>(index)].endpointId.empty();
}

bool WindowModel::removeDesktop(int index) {
    const int count = static_cast<int>(m_desktops.size());
    if (count <= 1 || index < 0 || index >= count)
        return false;
    m_desktops.erase(m_desktops.begin() + index);
    const auto remap = [index](int d) { return d > index ? d - 1 : d == index ? std::max(0, index - 1) : d; };
    // Windows of the removed desktop never land on an endpoint's remote desktop: the nearest local one takes them.
    const auto local = [this](int d) {
        for (int off = 0; off < static_cast<int>(m_desktops.size()); ++off) {
            if (!isRemoteDesktop(d - off) && d - off >= 0)
                return d - off;
            if (!isRemoteDesktop(d + off) && d + off < static_cast<int>(m_desktops.size()))
                return d + off;
        }
        return -1;
    };
    for (Window& w : m_windows) {
        w.desktop = remap(w.desktop);
        if (!w.fill && isRemoteDesktop(w.desktop))
            if (const int l = local(w.desktop); l >= 0)
                w.desktop = l;
    }
    m_current = remap(m_current);
    if (const Window* a = find(m_active); !a || !visible(*a)) {
        m_active.clear();
        activateNext();
    }
    return true;
}

bool WindowModel::setTiled(int index, bool enabled) {
    if (index < 0 || index >= static_cast<int>(m_desktops.size()) || isRemoteDesktop(index) ||
        m_desktops[index].tiled == enabled)
        return false;
    m_desktops[index].tiled = enabled;
    return true;
}

void WindowModel::arrangeTiles() {
    // Creation order is stable when focus and stacking change. Each display has its own work area.
    std::map<std::pair<int, int>, std::vector<Window*>> groups;
    for (auto& w : m_windows) {
        w.tile.reset();
        if (w.desktop < 0 || w.desktop >= static_cast<int>(m_desktops.size()) || !m_desktops[w.desktop].tiled ||
            w.fill || w.popup || !w.parentId.empty() || w.modal || w.minimised || w.sticky || w.alwaysOnTop ||
            w.shared.maximised || w.shared.fullscreen)
            continue;
        groups[{w.desktop, w.display}].push_back(&w);
    }
    for (auto& [key, windows] : groups) {
        const auto area = workArea(key.second);
        const int count = static_cast<int>(windows.size());
        const bool portrait = area.h > area.w;
        const int width = portrait ? area.h : area.w, height = portrait ? area.w : area.h;
        const int columns = static_cast<int>(std::ceil(std::sqrt(count)));
        const int rows = (count + columns - 1) / columns;
        int next = 0;
        for (int row = 0; row < rows; ++row) {
            const int n = count / rows + (row < count % rows);
            const int y = height * row / rows, bottom = height * (row + 1) / rows;
            for (int col = 0; col < n; ++col) {
                const int x = width * col / n, right = width * (col + 1) / n;
                const Rect tile = portrait ? Rect{area.x + y, area.y + x, bottom - y, right - x}
                                           : Rect{area.x + x, area.y + y, right - x, bottom - y};
                windows[next++]->tile = tile;
            }
        }
    }
}

bool WindowModel::renameDesktop(int index, std::string name) {
    if (index < 0 || index >= static_cast<int>(m_desktops.size()) || name.empty() || name.size() > 64 ||
        m_desktops[static_cast<std::size_t>(index)].name == name)
        return false;
    m_desktops[static_cast<std::size_t>(index)].name = std::move(name);
    return true;
}

bool WindowModel::moveDesktop(int from, int to) {
    const int count = static_cast<int>(m_desktops.size());
    if (from < 0 || from >= count || to < 0 || to >= count || from == to)
        return false;
    VirtualDesktop d = std::move(m_desktops[static_cast<std::size_t>(from)]);
    m_desktops.erase(m_desktops.begin() + from);
    m_desktops.insert(m_desktops.begin() + to, std::move(d));
    const auto remap = [from, to](int i) {
        if (i == from)
            return to;
        if (from < to && i > from && i <= to)
            return i - 1;
        if (to < from && i >= to && i < from)
            return i + 1;
        return i;
    };
    for (Window& w : m_windows)
        w.desktop = remap(w.desktop);
    m_current = remap(m_current);
    return true;
}

bool WindowModel::moveWindowToDesktop(const WindowId& id, int index) {
    Window* w = find(id);
    if (!w || w->popup || index < 0 || index >= static_cast<int>(m_desktops.size()))
        return false;
    if (w->fill || isRemoteDesktop(index))
        return false;
    if (w->desktop == index && !w->sticky)
        return false;
    w->desktop = index;
    w->sticky = false;
    for (Window* t : transientsOf(id)) {
        t->desktop = index;
        t->sticky = false;
    }
    if (const Window* a = find(m_active); a && !visible(*a)) {
        m_active.clear();
        activateNext();
    }
    return true;
}

int WindowModel::windowCount(int desktop) const {
    int n = 0;
    for (const Window& w : m_windows)
        if (!w.popup && !w.fill && shownOn(w, desktop) && (w.parentId.empty() || !find(w.parentId)))
            ++n;
    return n;
}

}  // namespace remotewm::desktop
