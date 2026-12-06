#include "remotewm/desktop/placement.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>

#include "remotewm/desktop/window_model.h"

namespace remotewm::desktop {

namespace {
constexpr std::size_t kMaxDisplays = 16;
constexpr int kMaxCoord = 1 << 20;

std::string lower(std::string_view s, std::size_t cap = 128) {
    std::string out;
    out.reserve(std::min(s.size(), cap));
    for (const char c : s.substr(0, cap))
        out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    return out;
}
std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.remove_suffix(1);
    return s;
}
bool parseInt(std::string_view s, int* out) {
    if (s.empty() || s.size() > 9)
        return false;
    int v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size() || v < -kMaxCoord || v > kMaxCoord)
        return false;
    *out = v;
    return true;
}
std::vector<Display> ordered(std::vector<Display> d) {
    std::stable_sort(d.begin(), d.end(), [](const Display& a, const Display& b) {
        return a.geometry.x != b.geometry.x ? a.geometry.x < b.geometry.x : a.geometry.y < b.geometry.y;
    });
    return d;
}
const Display* primaryOf(const std::vector<Display>& displays) {
    for (const Display& d : displays)
        if (d.primary)
            return &d;
    return displays.empty() ? nullptr : &displays.front();
}
const Display* byId(const std::vector<Display>& displays, int id) {
    for (const Display& d : displays)
        if (d.id == id)
            return &d;
    return nullptr;
}
}  // namespace

std::string topologyFingerprint(const std::vector<Display>& displays) {
    std::string out;
    for (const Display& d : ordered(displays)) {
        if (!out.empty())
            out += ';';
        out += std::to_string(d.geometry.w) + 'x' + std::to_string(d.geometry.h);
        out += (d.geometry.x < 0 ? "-" : "+") + std::to_string(std::abs(d.geometry.x));
        out += (d.geometry.y < 0 ? "-" : "+") + std::to_string(std::abs(d.geometry.y));
    }
    return out;
}

std::optional<std::vector<Display>> parseTopologyFingerprint(std::string_view fp) {
    std::vector<Display> out;
    if (fp.empty() || fp.size() > 512)
        return std::nullopt;
    while (!fp.empty()) {
        const std::size_t semi = fp.find(';');
        const std::string_view part = fp.substr(0, semi);
        fp = semi == std::string_view::npos ? std::string_view{} : fp.substr(semi + 1);
        if (semi != std::string_view::npos && fp.empty())
            return std::nullopt;  // trailing separator
        const std::size_t x = part.find('x');
        const std::size_t sx = part.find_first_of("+-", x == std::string_view::npos ? 0 : x);
        const std::size_t sy = sx == std::string_view::npos ? sx : part.find_first_of("+-", sx + 1);
        if (x == std::string_view::npos || sx == std::string_view::npos || sy == std::string_view::npos)
            return std::nullopt;
        Display d;
        int px = 0, py = 0;
        if (!parseInt(part.substr(0, x), &d.geometry.w) || !parseInt(part.substr(x + 1, sx - x - 1), &d.geometry.h) ||
            !parseInt(part.substr(sx + 1, sy - sx - 1), &px) || !parseInt(part.substr(sy + 1), &py))
            return std::nullopt;
        if (d.geometry.w <= 0 || d.geometry.h <= 0 || out.size() >= kMaxDisplays)
            return std::nullopt;
        d.geometry.x = part[sx] == '-' ? -px : px;
        d.geometry.y = part[sy] == '-' ? -py : py;
        d.id = static_cast<int>(out.size());
        d.primary = out.empty();
        out.push_back(d);
    }
    return out.empty() ? std::nullopt : std::optional(out);
}

double topologyDistance(const std::vector<Display>& a0, const std::vector<Display>& b0) {
    const std::vector<Display> a = ordered(a0), b = ordered(b0);
    const std::size_t common = std::min(a.size(), b.size());
    double d = 10000.0 * static_cast<double>(std::max(a.size(), b.size()) - common);
    for (std::size_t i = 0; i < common; ++i) {
        const Rect &p = a[i].geometry, &q = b[i].geometry;
        d += std::abs(p.w - q.w) + std::abs(p.h - q.h) + 0.25 * (std::abs(p.x - q.x) + std::abs(p.y - q.y));
    }
    return d;
}

std::string makeAppKey(std::string_view desktopFile, std::string_view wmClass, std::string_view instance,
                       std::string_view appName) {
    desktopFile = trim(desktopFile);
    if (desktopFile.ends_with(".desktop"))
        desktopFile.remove_suffix(8);
    for (const std::string_view candidate : {desktopFile, trim(wmClass), trim(instance), trim(appName)})
        if (!candidate.empty())
            return lower(candidate);
    return "unknown";
}

std::string makeTitleKey(std::string_view role, std::string_view title) {
    role = trim(role);
    if (!role.empty())
        return lower(role, 64);
    // "Document — Application": keep what follows the last separator.
    std::size_t cut = std::string_view::npos, len = 0;
    for (const std::string_view sep : {std::string_view(" \xE2\x80\x94 "), std::string_view(" \xE2\x80\x93 "),
                                       std::string_view(" - "), std::string_view(" | ")}) {
        const std::size_t at = title.rfind(sep);
        if (at != std::string_view::npos && (cut == std::string_view::npos || at > cut)) {
            cut = at;
            len = sep.size();
        }
    }
    if (cut == std::string_view::npos)
        return {};
    return lower(trim(title.substr(cut + len)), 64);
}

int nextOrdinal(const std::vector<int>& used) {
    for (int n = 0;; ++n)
        if (std::find(used.begin(), used.end(), n) == used.end())
            return n;
}

bool mayApplyStoredSize(bool onlyClientAttached, bool explicitRequest) noexcept {
    return onlyClientAttached || explicitRequest;
}

Point cascadePosition(const Rect& wa, Size outer, int index, int step) noexcept {
    const int margin = 48;
    const int roomX = std::max(0, wa.w - outer.w - margin), roomY = std::max(0, wa.h - outer.h - margin);
    const int stepsX = std::max(1, roomX / std::max(1, step) + 1), stepsY = std::max(1, roomY / std::max(1, step) + 1);
    const int steps = std::max(1, std::min({stepsX, stepsY, 10}));
    const int i = std::max(0, index);
    const int k = i % steps, column = (i / steps) % 4;  // a new column of cascades once a diagonal is full
    const int x = wa.x + std::min(margin, std::max(0, wa.w - outer.w)) + k * step + column * 3 * step;
    const int y = wa.y + std::min(margin, std::max(0, wa.h - outer.h)) + k * step;
    return {std::min(x, std::max(wa.x, wa.right() - outer.w)), std::min(y, std::max(wa.y, wa.bottom() - outer.h))};
}

PlacementDecision decidePlacement(const std::vector<Placement>& history, const WindowKey& key,
                                  const PlacementContext& ctx) {
    PlacementDecision out;
    const std::string here = topologyFingerprint(ctx.displays);
    const Display* primary = primaryOf(ctx.displays);
    const int lastDesktop = std::max(0, ctx.desktopCount - 1);

    // Candidates: same endpoint, app and ordinal. The same title key wins over a different one, then recency.
    const Placement* exact = nullptr;
    const Placement* nearest = nullptr;
    double nearestDistance = std::numeric_limits<double>::max();
    std::vector<Display> nearestDisplays;
    const auto better = [&](const Placement& a, const Placement* b) {
        if (!b)
            return true;
        const bool ta = a.titleKey == key.titleKey, tb = b->titleKey == key.titleKey;
        return ta != tb ? ta : a.lastUsedMs > b->lastUsedMs;
    };
    for (const Placement& p : history) {
        if (p.endpointId != key.endpointId || p.appKey != key.appKey || p.ordinal != key.ordinal)
            continue;
        if (p.topology == here) {
            if (better(p, exact))
                exact = &p;
            continue;
        }
        auto displays = parseTopologyFingerprint(p.topology);
        if (!displays)
            continue;
        const double d = topologyDistance(*displays, ctx.displays);
        if (d < nearestDistance || (d == nearestDistance && better(p, nearest))) {
            nearest = &p;
            nearestDistance = d;
            nearestDisplays = std::move(*displays);
        }
    }

    const auto finishSize = [&](Size stored) {
        out.storedSize = stored;
        if (stored.empty() || stored == ctx.currentSize)
            return;
        if (mayApplyStoredSize(ctx.onlyClient, ctx.explicitApply))
            out.requestSize = stored;
        else
            out.sizeWithheld = true;
    };
    const auto clampPos = [&](Point pos, Size content) {
        const Size outer = ctx.metrics.outer(content);
        return clampToReachable({pos.x, pos.y, outer.w, outer.h}, ctx.displays, ctx.metrics.title + ctx.metrics.border)
            .topLeft();
    };

    if (exact) {
        out.source = PlacementDecision::Source::Exact;
        out.placementId = exact->id;
        out.display = byId(ctx.displays, exact->displayId) ? exact->displayId : (primary ? primary->id : 0);
        out.desktop = std::clamp(exact->desktop, 0, lastDesktop);
        out.snap = exact->snap;
        out.minimised = exact->minimised;
        out.maximised = exact->maximised;
        finishSize(exact->size);
        out.pos = clampPos(exact->pos, out.requestSize ? *out.requestSize : ctx.currentSize);
        return out;
    }
    if (nearest && primary) {
        // Position and size relative to the display it was on, mapped onto the corresponding current display.
        const Display* from = byId(nearestDisplays, nearest->displayId);
        if (!from)
            for (const Display& d : nearestDisplays)
                if (d.geometry.contains(nearest->pos))
                    from = &d;
        if (!from)
            from = &nearestDisplays.front();
        const Display* to = byId(ctx.displays, nearest->displayId);
        if (!to)
            to = primary;
        const double fx = static_cast<double>(to->geometry.w) / from->geometry.w;
        const double fy = static_cast<double>(to->geometry.h) / from->geometry.h;
        const Rect wa = to->workArea();
        Size size{static_cast<int>(std::lround(nearest->size.w * fx)),
                  static_cast<int>(std::lround(nearest->size.h * fy))};
        const Size room = ctx.metrics.content(wa.size());
        size = {std::clamp(size.w, 1, std::max(1, room.w)), std::clamp(size.h, 1, std::max(1, room.h))};
        const Point pos{to->geometry.x + static_cast<int>(std::lround((nearest->pos.x - from->geometry.x) * fx)),
                        to->geometry.y + static_cast<int>(std::lround((nearest->pos.y - from->geometry.y) * fy))};
        out.source = PlacementDecision::Source::Scaled;
        out.placementId = nearest->id;
        out.display = to->id;
        out.desktop = std::clamp(nearest->desktop, 0, lastDesktop);
        out.snap = nearest->snap;
        out.minimised = nearest->minimised;
        out.maximised = nearest->maximised;
        finishSize(size);
        out.pos = clampPos(pos, out.requestSize ? *out.requestSize : ctx.currentSize);
        return out;
    }
    out.source = PlacementDecision::Source::Cascade;
    out.display = primary ? primary->id : 0;
    out.desktop = std::clamp(ctx.currentDesktop, 0, lastDesktop);
    out.storedSize = ctx.currentSize;
    if (primary)
        out.pos = clampPos(cascadePosition(primary->workArea(), ctx.metrics.outer(ctx.currentSize), ctx.cascadeIndex),
                           ctx.currentSize);
    return out;
}

Point placeTransient(const Rect& parentFrame, Size outer, const std::vector<Display>& displays) noexcept {
    Point pos{parentFrame.x + (parentFrame.w - outer.w) / 2, parentFrame.y + (parentFrame.h - outer.h) / 2};
    if (displays.empty())
        return pos;
    const Display* best = &displays.front();
    long long bestArea = -1;
    for (const Display& d : displays) {  // the display showing most of the parent (else the primary)
        const long long a = parentFrame.intersected(d.workArea()).area();
        if (a > bestArea || (a == bestArea && d.primary && !best->primary)) {
            best = &d;
            bestArea = a;
        }
    }
    const Rect wa = best->workArea();
    pos.x = std::max(wa.x, std::min(pos.x, wa.right() - outer.w));
    pos.y = std::max(wa.y, std::min(pos.y, wa.bottom() - outer.h));
    return pos;
}

}  // namespace remotewm::desktop
