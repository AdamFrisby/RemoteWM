#include "remotewm/kwin/window_model.h"

#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>
#include <set>

namespace remotewm::kwin {

namespace {
using nlohmann::json;
constexpr std::size_t kMaxWindows = 512, kMaxScreens = 16, kMaxString = 1024;
constexpr double kMaxCoord = 1 << 20;

std::string str(const json& o, const char* key) {
    auto it = o.find(key);
    if (it == o.end() || !it->is_string())
        return {};
    std::string s = it->get<std::string>();
    if (s.size() > kMaxString)
        s.resize(kMaxString);
    return s;
}
bool flag(const json& o, const char* key) {
    auto it = o.find(key);
    return it != o.end() && it->is_boolean() && it->get<bool>();
}
double num(const json& o, const char* key, double def = 0) {
    auto it = o.find(key);
    if (it == o.end() || !it->is_number())
        return def;
    const double v = it->get<double>();
    return std::isfinite(v) ? std::clamp(v, -kMaxCoord, kMaxCoord) : def;
}
RectF rect(const json& o, const char* key) {
    RectF r;
    auto it = o.find(key);
    if (it == o.end() || !it->is_array() || it->size() != 4)
        return r;
    double v[4];
    for (std::size_t i = 0; i < 4; ++i) {
        const auto& e = (*it)[i];
        v[i] = e.is_number() && std::isfinite(e.get<double>()) ? std::clamp(e.get<double>(), -kMaxCoord, kMaxCoord) : 0;
    }
    r = {v[0], v[1], std::max(0.0, v[2]), std::max(0.0, v[3])};
    return r;
}
std::pair<std::int32_t, std::int32_t> size(const json& o, const char* key) {
    auto it = o.find(key);
    if (it == o.end() || !it->is_array() || it->size() != 2 || !(*it)[0].is_number() || !(*it)[1].is_number())
        return {0, 0};
    auto clampDim = [](double d) -> std::int32_t {
        if (!std::isfinite(d) || d <= 0 || d >= 32767)
            return 0;  // unset / "unlimited" (KWin reports INT_MAX)
        return static_cast<std::int32_t>(std::lround(d));
    };
    return {clampDim((*it)[0].get<double>()), clampDim((*it)[1].get<double>())};
}

seamless::WindowType typeOf(const KWinWindow& w) {
    const std::string& k = w.kind;
    if (k == "dialog")
        return seamless::WindowType::Dialog;
    if (k == "utility")
        return seamless::WindowType::Utility;
    if (k == "popup_menu" || k == "popup")
        return seamless::WindowType::PopupMenu;
    if (k == "dropdown")
        return seamless::WindowType::DropdownMenu;
    if (k == "combo")
        return seamless::WindowType::Combo;
    if (k == "tooltip")
        return seamless::WindowType::Tooltip;
    if (k == "menu")
        return seamless::WindowType::Menu;
    if (k == "toolbar")
        return seamless::WindowType::Toolbar;
    if (k == "splash")
        return seamless::WindowType::Splash;
    return seamless::WindowType::Normal;
}
}  // namespace

bool KWinWindow::popup() const noexcept {
    return kind == "popup" || kind == "popup_menu" || kind == "dropdown" || kind == "combo" || kind == "tooltip";
}

Result<KWinState> parseKWinState(std::string_view text) {
    if (text.size() > kMaxStateBytes)
        return fail(ErrorCode::ResourceExhausted, "KWin state too large");
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object())
        return fail(ErrorCode::ProtocolError, "KWin state is not a JSON object");
    KWinState s;
    s.serial = static_cast<std::uint64_t>(std::max(0.0, num(j, "serial")));
    s.active = str(j, "active");
    if (auto it = j.find("screens"); it != j.end() && it->is_array()) {
        for (const auto& e : *it) {
            if (!e.is_object() || s.screens.size() >= kMaxScreens)
                continue;
            KWinScreen sc;
            sc.name = str(e, "name");
            sc.geometry = rect(e, "geometry");
            sc.area = rect(e, "area");
            sc.scale = std::clamp(num(e, "scale", 1), 0.25, 8.0);
            s.screens.push_back(std::move(sc));
        }
    }
    if (auto it = j.find("windows"); it != j.end() && it->is_array()) {
        for (const auto& e : *it) {
            if (!e.is_object())
                continue;
            if (s.windows.size() >= kMaxWindows)
                return fail(ErrorCode::ResourceExhausted, "too many KWin windows");
            KWinWindow w;
            w.id = str(e, "id");
            if (w.id.empty() || w.id.size() > 64)
                continue;
            w.title = str(e, "title");
            w.cls = str(e, "cls");
            w.inst = str(e, "inst");
            w.desktop = str(e, "desktop");
            w.role = str(e, "role");
            w.kind = str(e, "kind");
            w.transientFor = str(e, "transientFor");
            // Process identifiers may exceed the coordinate limit. Never clamp to a different PID.
            const auto field = e.find("pid");
            const auto pid = field != e.end() && field->is_number_unsigned() ? field->get<std::uint64_t>() : 0;
            w.pid = pid > 0 && pid < 4194304 ? static_cast<std::uint32_t>(pid) : 0;
            w.frame = rect(e, "frame");
            w.client = rect(e, "client");
            std::tie(w.minW, w.minH) = size(e, "min");
            std::tie(w.maxW, w.maxH) = size(e, "max");
            w.modal = flag(e, "modal");
            w.minimized = flag(e, "minimized");
            w.fullscreen = flag(e, "fullscreen");
            w.attention = flag(e, "attention");
            w.special = flag(e, "special");
            w.skipTaskbar = flag(e, "skipTaskbar");
            w.hidden = flag(e, "hidden");
            w.maximize = static_cast<int>(std::clamp(num(e, "maximize"), 0.0, 3.0));
            s.windows.push_back(std::move(w));
        }
    }
    return s;
}

bool publishable(const KWinWindow& w) noexcept {
    if (w.client.w < 1 || w.client.h < 1)
        return false;
    // KWin's own windows (OSDs, the lock screen greeter shown while the session is locked): never app windows.
    if (w.cls == "kwin_wayland" || w.cls.find("kscreenlocker") != std::string::npos ||
        w.inst.find("kscreenlocker") != std::string::npos)
        return false;
    if (w.popup())
        return true;
    if (w.kind == "normal" || w.kind == "dialog" || w.kind == "utility" || w.kind == "splash" || w.kind == "toolbar" ||
        w.kind == "menu")
        return !w.special;
    return false;  // desktop, dock, notification, OSD, "other"
}

seamless::RemoteWindowId WindowIds::idFor(const std::string& uuid) {
    if (auto it = byUuid_.find(uuid); it != byUuid_.end())
        return it->second;
    // Derived from KWin's UUID, so a window keeps its id when the agent restarts (controllers keep their placement);
    // 31 bits keep it exact everywhere ids travel (JSON numbers, QML). Collisions and retired ids move on by one.
    std::uint32_t h = 2166136261u;
    for (unsigned char c : uuid)
        h = (h ^ c) * 16777619u;
    seamless::RemoteWindowId id = h & 0x7fffffffu;
    while (id == 0 || byId_.count(id) || retired_.count(id))
        id = (id + 1) & 0x7fffffffu;
    byUuid_.emplace(uuid, id);
    byId_.emplace(id, uuid);
    return id;
}
std::optional<seamless::RemoteWindowId> WindowIds::find(const std::string& uuid) const {
    auto it = byUuid_.find(uuid);
    if (it == byUuid_.end())
        return std::nullopt;
    return it->second;
}
const std::string* WindowIds::uuidOf(seamless::RemoteWindowId id) const {
    auto it = byId_.find(id);
    return it == byId_.end() ? nullptr : &it->second;
}
void WindowIds::retain(const std::vector<std::string>& alive) {
    const std::set<std::string> keep(alive.begin(), alive.end());
    for (auto it = byUuid_.begin(); it != byUuid_.end();) {
        if (keep.count(it->first)) {
            ++it;
            continue;
        }
        byId_.erase(it->second);
        retired_.insert(it->second);
        it = byUuid_.erase(it);
    }
}

double desktopScale(const KWinState& s) noexcept {
    return s.screens.empty() ? 1.0 : s.screens.front().scale;
}

seamless::Rect toDesktop(const RectF& r, double scale) noexcept {
    // Snap edges (not origin + size) so adjacent windows stay adjacent.
    const auto x0 = static_cast<std::int32_t>(std::lround(r.x * scale));
    const auto y0 = static_cast<std::int32_t>(std::lround(r.y * scale));
    const auto x1 = static_cast<std::int32_t>(std::lround((r.x + r.w) * scale));
    const auto y1 = static_cast<std::int32_t>(std::lround((r.y + r.h) * scale));
    return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

const KWinWindow* findWindow(const KWinState& s, std::string_view uuid) noexcept {
    for (const auto& w : s.windows)
        if (w.id == uuid)
            return &w;
    return nullptr;
}

seamless::Rect workArea(const KWinState& s) noexcept {
    if (s.screens.empty())
        return {};
    const auto& sc = s.screens.front();
    const RectF& a = sc.area.w > 0 && sc.area.h > 0 ? sc.area : sc.geometry;
    return toDesktop(a, desktopScale(s));
}

seamless::DesktopSnapshot buildSnapshot(const KWinState& s, WindowIds& ids) {
    seamless::DesktopSnapshot snap;
    const double scale = desktopScale(s);
    std::int32_t right = 0, bottom = 0;
    for (const auto& sc : s.screens) {
        const auto r = toDesktop(sc.geometry, scale);
        right = std::max(right, r.x + r.w);
        bottom = std::max(bottom, r.y + r.h);
    }
    snap.desktopWidth = right;
    snap.desktopHeight = bottom;
    std::vector<std::string> alive;
    for (const auto& w : s.windows) {
        alive.push_back(w.id);
        if (!publishable(w))
            continue;
        seamless::RemoteWindow r;
        r.id = ids.idFor(w.id);
        r.title = w.title;
        r.appId = !w.cls.empty() ? w.cls : w.desktop;
        r.wmClass = w.cls;
        r.wmInstance = w.inst;
        r.role = w.role;
        r.pid = w.pid;
        r.rect = toDesktop(w.client, scale);
        const auto f = toDesktop(w.frame, scale);
        if (!w.popup()) {
            r.frame.left = std::max(0, r.rect.x - f.x);
            r.frame.top = std::max(0, r.rect.y - f.y);
            r.frame.right = std::max(0, (f.x + f.w) - (r.rect.x + r.rect.w));
            r.frame.bottom = std::max(0, (f.y + f.h) - (r.rect.y + r.rect.h));
        }
        r.type = typeOf(w);
        r.state.mapped = !w.hidden;
        r.state.minimised = w.minimized;
        r.state.maximised = w.maximize == 3;
        r.state.fullscreen = w.fullscreen;
        r.state.focused = !s.active.empty() && w.id == s.active;
        r.state.modal = w.modal;
        r.state.overrideRedirect = w.popup();
        r.state.urgent = w.attention;
        if (!w.transientFor.empty()) {
            const KWinWindow* parent = findWindow(s, w.transientFor);
            if (parent && publishable(*parent)) {
                r.transientFor = ids.idFor(w.transientFor);
                r.parent = r.transientFor;
            }
        }
        auto scaled = [&](std::int32_t v) { return static_cast<std::int32_t>(std::lround(v * scale)); };
        r.hints.min = {scaled(w.minW), scaled(w.minH)};
        r.hints.max = {scaled(w.maxW), scaled(w.maxH)};
        snap.windows.push_back(std::move(r));
    }
    ids.retain(alive);
    return snap;
}

}  // namespace remotewm::kwin
