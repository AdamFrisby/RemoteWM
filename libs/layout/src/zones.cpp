#include "remotewm/layout/zones.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>

#include "remotewm/layout/topology.h"

namespace remotewm::layout {

namespace {
constexpr double kEps = 1e-9;

Zone mkZone(std::string_view display, std::string_view prefix, std::string_view name, NormRect r, bool floating = false,
            int priority = 0) {
    Zone z;
    z.name = std::string(prefix) + std::string(name);
    z.display = std::string(display);
    z.rect = r;
    z.floating = floating;
    z.priority = priority;
    z.id = zoneIdFor(z.display, z.name);
    return z;
}

std::optional<int> parseInt(std::string_view s) {
    int v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size())
        return std::nullopt;
    return v;
}

const Zone* findZone(std::span<const Zone> zones, const ZoneId& id) {
    for (const auto& z : zones)
        if (z.id == id)
            return &z;
    return nullptr;
}

bool tooSmall(const NormRect& r, const ZoneEditOptions& o) {
    return r.w + kEps < o.minWidth || r.h + kEps < o.minHeight;
}
bool outOfBounds(const NormRect& r) {
    return r.x < -kEps || r.y < -kEps || r.right() > 1 + kEps || r.bottom() > 1 + kEps || r.w <= 0 || r.h <= 0;
}
bool spansOverlap(double a0, double a1, double b0, double b1) {
    return std::min(a1, b1) - std::max(a0, b0) > kEps;
}
}  // namespace

ZoneId zoneIdFor(std::string_view display, std::string_view name) {
    return ZoneId{deterministicUuid("zone:" + std::string(display) + ":" + std::string(name))};
}

std::vector<std::string> templateNames() {
    return {"full",
            "50/50",
            "66/34",
            "34/66",
            "25/50/25",
            "33/34/33",
            "main+right-rail",
            "main+two-stacked-right",
            "centre-16:9+rails",
            "four-quadrants",
            "full+pip",
            "full+2pip",
            "top-strip+main",
            "halves-stacked",
            "grid-6"};
}

Result<std::vector<Zone>> makeTemplate(std::string_view t, std::string_view d, double aspect, std::string_view p) {
    std::vector<Zone> z;
    auto add = [&](std::string_view name, NormRect r, bool floating = false) {
        z.push_back(mkZone(d, p, name, r, floating));
    };
    if (t == "full") {
        add("Full", {0, 0, 1, 1});
    } else if (t == "50/50") {
        add("Left", {0, 0, 0.5, 1});
        add("Right", {0.5, 0, 0.5, 1});
    } else if (t == "66/34") {
        add("Main", {0, 0, 0.66, 1});
        add("Secondary", {0.66, 0, 0.34, 1});
    } else if (t == "34/66") {
        add("Secondary", {0, 0, 0.34, 1});
        add("Main", {0.34, 0, 0.66, 1});
    } else if (t == "25/50/25") {
        add("Left", {0, 0, 0.25, 1});
        add("Centre", {0.25, 0, 0.5, 1});
        add("Right", {0.75, 0, 0.25, 1});
    } else if (t == "33/34/33") {
        add("Left", {0, 0, 0.33, 1});
        add("Centre", {0.33, 0, 0.34, 1});
        add("Right", {0.67, 0, 0.33, 1});
    } else if (t == "main+right-rail") {
        add("Main", {0, 0, 0.8, 1});
        add("Right Rail", {0.8, 0, 0.2, 1});
    } else if (t == "main+two-stacked-right") {
        add("Main", {0, 0, 0.66, 1});
        add("Right Top", {0.66, 0, 0.34, 0.5});
        add("Right Bottom", {0.66, 0.5, 0.34, 0.5});
    } else if (t == "centre-16:9+rails") {
        if (!(aspect > 0))
            return fail(ErrorCode::InvalidArgument, "display aspect required");
        const double cw = (16.0 / 9.0) / aspect;
        if (cw > 0.9)
            return fail(ErrorCode::InvalidArgument, "display is not wide enough for 16:9 centre + rails");
        const double rail = (1.0 - cw) / 2.0;
        add("Left Rail", {0, 0, rail, 1});
        add("Centre", {rail, 0, cw, 1});
        add("Right Rail", {rail + cw, 0, 1.0 - rail - cw, 1});
    } else if (t == "four-quadrants") {
        add("Top Left", {0, 0, 0.5, 0.5});
        add("Top Right", {0.5, 0, 0.5, 0.5});
        add("Bottom Left", {0, 0.5, 0.5, 0.5});
        add("Bottom Right", {0.5, 0.5, 0.5, 0.5});
    } else if (t == "full+pip") {
        add("Main", {0, 0, 1, 1});
        add("PIP", {0.73, 0.68, 0.25, 0.28}, true);
    } else if (t == "full+2pip") {
        add("Main", {0, 0, 1, 1});
        add("PIP 1", {0.78, 0.38, 0.20, 0.28}, true);
        add("PIP 2", {0.78, 0.68, 0.20, 0.28}, true);
    } else if (t == "top-strip+main") {
        add("Status", {0, 0, 1, 0.2});
        add("Main", {0, 0.2, 1, 0.8});
    } else if (t == "halves-stacked") {
        add("Top", {0, 0, 1, 0.5});
        add("Bottom", {0, 0.5, 1, 0.5});
    } else if (t.starts_with("grid-")) {
        const auto spec = t.substr(5);
        int cols = 0, rows = 0, count = 0;
        if (const auto x = spec.find('x'); x != std::string_view::npos) {
            auto c = parseInt(spec.substr(0, x)), r = parseInt(spec.substr(x + 1));
            if (!c || !r)
                return fail(ErrorCode::InvalidArgument, "bad grid spec");
            cols = *c;
            rows = *r;
            count = cols * rows;
        } else {
            auto n = parseInt(spec);
            if (!n)
                return fail(ErrorCode::InvalidArgument, "bad grid spec");
            count = *n;
            if (count < 1 || count > 64)
                return fail(ErrorCode::InvalidArgument, "grid size out of range");
            // near-square cells for the display aspect
            cols = std::max(
                1, static_cast<int>(std::lround(std::ceil(std::sqrt(count * std::max(aspect, 0.1) / (16.0 / 9.0))))));
            cols = std::min(cols, count);
            rows = (count + cols - 1) / cols;
        }
        if (cols < 1 || rows < 1 || cols > 16 || rows > 16)
            return fail(ErrorCode::InvalidArgument, "grid size out of range");
        int k = 0;
        for (int r = 0; r < rows && k < count; ++r) {
            const int inRow = std::min(cols, count - k);  // last row stretches to fill the full width
            for (int c = 0; c < inRow; ++c, ++k) {
                const double x0 = static_cast<double>(c) / inRow, x1 = static_cast<double>(c + 1) / inRow;
                const double y0 = static_cast<double>(r) / rows, y1 = static_cast<double>(r + 1) / rows;
                add("Cell " + std::to_string(k + 1), {x0, y0, x1 - x0, y1 - y0});
            }
        }
    } else {
        return fail(ErrorCode::NotFound, "unknown zone template");
    }
    return z;
}

std::vector<ZoneIssue> validateZones(std::span<const Zone> zones, const ZoneEditOptions& o) {
    std::vector<ZoneIssue> issues;
    std::set<std::string> names;
    for (std::size_t i = 0; i < zones.size(); ++i) {
        const auto& a = zones[i];
        if (a.name.empty())
            issues.push_back({ZoneIssueKind::EmptyName, a.name, {}});
        else if (!names.insert(a.name).second)
            issues.push_back({ZoneIssueKind::DuplicateName, a.name, a.name});
        if (outOfBounds(a.rect))
            issues.push_back({ZoneIssueKind::OutOfBounds, a.name, {}});
        if (tooSmall(a.rect, o))
            issues.push_back({ZoneIssueKind::TooSmall, a.name, {}});
        if (a.floating)
            continue;
        for (std::size_t j = i + 1; j < zones.size(); ++j) {
            const auto& b = zones[j];
            if (b.floating || b.display != a.display)
                continue;
            if (intersect(a.rect, b.rect).area() > 1e-9)
                issues.push_back({ZoneIssueKind::Overlap, a.name, b.name});
        }
    }
    return issues;
}

double coveredArea(std::span<const Zone> zones, std::string_view display) {
    double a = 0;
    for (const auto& z : zones)
        if (!z.floating && z.display == display)
            a += z.rect.area();
    return a;
}

double snapValue(double v, std::span<const double> lines, double tol) {
    double best = v, bestD = tol;
    for (double l : lines) {
        const double d = std::fabs(l - v);
        if (d < bestD || (d == bestD && d < tol && l < best)) {
            best = l;
            bestD = d;
        }
    }
    return best;
}

std::vector<double> snapLines(std::span<const Zone> zones, std::string_view display, Axis axis,
                              const ZoneEditOptions& o, ZoneId exclude) {
    std::vector<double> lines{0.0, 0.25, 1.0 / 3.0, 0.5, 2.0 / 3.0, 0.75, 1.0};
    lines.insert(lines.end(), o.extraSnapLines.begin(), o.extraSnapLines.end());
    for (const auto& z : zones) {
        if (z.display != display || z.id == exclude)
            continue;
        if (axis == Axis::Vertical) {
            lines.push_back(z.rect.x);
            lines.push_back(z.rect.right());
        } else {
            lines.push_back(z.rect.y);
            lines.push_back(z.rect.bottom());
        }
    }
    std::sort(lines.begin(), lines.end());
    lines.erase(std::unique(lines.begin(), lines.end(), [](double a, double b) { return std::fabs(a - b) < kEps; }),
                lines.end());
    return lines;
}

Result<std::vector<Zone>> splitZone(std::span<const Zone> zones, ZoneId id, Axis axis, double ratio,
                                    const ZoneEditOptions& o, std::string newName) {
    const Zone* z = findZone(zones, id);
    if (!z)
        return fail(ErrorCode::NotFound, "zone not found");
    if (!(ratio > 0 && ratio < 1))
        return fail(ErrorCode::InvalidArgument, "split ratio must be within (0,1)");
    const NormRect r = z->rect;
    double pos = axis == Axis::Vertical ? r.x + r.w * ratio : r.y + r.h * ratio;
    if (o.snap) {
        const auto lines = snapLines(zones, z->display, axis, o, id);
        const double s = snapValue(pos, lines, o.snapTolerance);
        const double lo = axis == Axis::Vertical ? r.x : r.y, hi = axis == Axis::Vertical ? r.right() : r.bottom();
        if (s > lo + kEps && s < hi - kEps)
            pos = s;
    }
    NormRect a = r, b = r;
    if (axis == Axis::Vertical) {
        a.w = pos - r.x;
        b.x = pos;
        b.w = r.right() - pos;
    } else {
        a.h = pos - r.y;
        b.y = pos;
        b.h = r.bottom() - pos;
    }
    if (tooSmall(a, o) || tooSmall(b, o))
        return fail(ErrorCode::InvalidArgument, "split would violate minimum zone size");
    if (newName.empty())
        newName = z->name + " 2";
    for (const auto& other : zones)
        if (other.name == newName)
            return fail(ErrorCode::AlreadyExists, "zone name already in use");
    std::vector<Zone> out;
    for (const auto& src : zones) {
        if (src.id != id) {
            out.push_back(src);
            continue;
        }
        Zone first = src;
        first.rect = a;
        Zone second = src;
        second.rect = b;
        second.name = newName;
        second.id = zoneIdFor(src.display, newName);
        out.push_back(first);
        out.push_back(second);
    }
    return out;
}

Result<std::vector<Zone>> resizeZoneEdge(std::span<const Zone> zones, ZoneId id, Edge edge, double delta,
                                         const ZoneEditOptions& o) {
    const Zone* z = findZone(zones, id);
    if (!z)
        return fail(ErrorCode::NotFound, "zone not found");
    const bool vertical = edge == Edge::Left || edge == Edge::Right;  // moving a vertical line
    auto lo = [&](const NormRect& r) { return vertical ? r.x : r.y; };
    auto hi = [&](const NormRect& r) { return vertical ? r.right() : r.bottom(); };
    auto oLo = [&](const NormRect& r) { return vertical ? r.y : r.x; };
    auto oHi = [&](const NormRect& r) { return vertical ? r.bottom() : r.right(); };
    const double line = (edge == Edge::Left || edge == Edge::Top) ? lo(z->rect) : hi(z->rect);

    // Zones attached to the divider: transitive closure over orthogonal-span overlap (keeps tiling gap-free).
    std::vector<int> role(zones.size(), 0);  // 1: its high edge is on the line, 2: its low edge is on the line
    double s0 = oLo(z->rect), s1 = oHi(z->rect);
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t i = 0; i < zones.size(); ++i) {
            const auto& c = zones[i];
            if (role[i] != 0 || c.display != z->display)
                continue;
            if (c.floating != z->floating)
                continue;
            if (c.floating && c.id != id)
                continue;
            int r = 0;
            if (std::fabs(hi(c.rect) - line) < kEps)
                r = 1;
            else if (std::fabs(lo(c.rect) - line) < kEps)
                r = 2;
            if (r == 0)
                continue;
            if (c.id != id && !spansOverlap(oLo(c.rect), oHi(c.rect), s0, s1))
                continue;
            role[i] = r;
            s0 = std::min(s0, oLo(c.rect));
            s1 = std::max(s1, oHi(c.rect));
            changed = true;
        }
    }
    double target = std::clamp(line + delta, 0.0, 1.0);
    if (o.snap) {
        std::vector<double> lines{0.0, 0.25, 1.0 / 3.0, 0.5, 2.0 / 3.0, 0.75, 1.0};
        lines.insert(lines.end(), o.extraSnapLines.begin(), o.extraSnapLines.end());
        for (std::size_t i = 0; i < zones.size(); ++i) {
            if (role[i] != 0 || zones[i].display != z->display)
                continue;
            lines.push_back(lo(zones[i].rect));
            lines.push_back(hi(zones[i].rect));
        }
        // Never snap back onto the origin line: a keyboard nudge must always make progress.
        std::erase_if(lines, [&](double l) { return std::fabs(l - line) < kEps || (delta > 0 ? l < line : l > line); });
        target = snapValue(target, lines, o.snapTolerance);
    }
    if (std::fabs(target - line) < kEps)
        return fail(ErrorCode::InvalidArgument, "edge cannot move further");
    std::vector<Zone> out(zones.begin(), zones.end());
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (role[i] == 0)
            continue;
        NormRect& r = out[i].rect;
        if (role[i] == 1) {  // high edge moves
            if (vertical)
                r.w = target - r.x;
            else
                r.h = target - r.y;
        } else {  // low edge moves
            if (vertical) {
                const double right = r.right();
                r.x = target;
                r.w = right - target;
            } else {
                const double bottom = r.bottom();
                r.y = target;
                r.h = bottom - target;
            }
        }
        if (r.w <= 0 || r.h <= 0 || tooSmall(r, o))
            return fail(ErrorCode::InvalidArgument, "resize would violate minimum zone size");
    }
    return out;
}

Result<std::vector<Zone>> setZoneRect(std::span<const Zone> zones, ZoneId id, NormRect rect, const ZoneEditOptions& o) {
    if (!findZone(zones, id))
        return fail(ErrorCode::NotFound, "zone not found");
    if (outOfBounds(rect))
        return fail(ErrorCode::InvalidArgument, "zone rect out of bounds");
    if (tooSmall(rect, o))
        return fail(ErrorCode::InvalidArgument, "zone below minimum size");
    std::vector<Zone> out(zones.begin(), zones.end());
    for (auto& z : out)
        if (z.id == id)
            z.rect = rect;
    for (const auto& issue : validateZones(out, o))
        if (issue.kind == ZoneIssueKind::Overlap)
            return fail(ErrorCode::InvalidArgument, "zone would overlap " + issue.other);
    return out;
}

Result<std::vector<Zone>> mergeZones(std::span<const Zone> zones, ZoneId a, ZoneId b) {
    const Zone* za = findZone(zones, a);
    const Zone* zb = findZone(zones, b);
    if (!za || !zb)
        return fail(ErrorCode::NotFound, "zone not found");
    if (a == b)
        return fail(ErrorCode::InvalidArgument, "cannot merge a zone with itself");
    if (za->display != zb->display)
        return fail(ErrorCode::InvalidArgument, "zones are on different displays");
    const NormRect& ra = za->rect;
    const NormRect& rb = zb->rect;
    const double x0 = std::min(ra.x, rb.x), y0 = std::min(ra.y, rb.y);
    const NormRect u{x0, y0, std::max(ra.right(), rb.right()) - x0, std::max(ra.bottom(), rb.bottom()) - y0};
    if (std::fabs(u.area() - (ra.area() + rb.area())) > 1e-7 || intersect(ra, rb).area() > 1e-9)
        return fail(ErrorCode::InvalidArgument, "zones do not form a rectangle");
    std::vector<Zone> out;
    for (const auto& z : zones) {
        if (z.id == b)
            continue;
        out.push_back(z);
        if (z.id == a)
            out.back().rect = u;
    }
    return out;
}

Result<std::vector<Zone>> renameZone(std::span<const Zone> zones, ZoneId id, std::string name) {
    if (name.empty())
        return fail(ErrorCode::InvalidArgument, "zone name must not be empty");
    if (!findZone(zones, id))
        return fail(ErrorCode::NotFound, "zone not found");
    for (const auto& z : zones)
        if (z.name == name && z.id != id)
            return fail(ErrorCode::AlreadyExists, "zone name already in use");
    std::vector<Zone> out(zones.begin(), zones.end());
    for (auto& z : out)
        if (z.id == id)
            z.name = std::move(name);  // id is kept: tiles referencing the id stay attached
    return out;
}

double zoneAspect(const Zone& z, double displayAspect) {
    return z.rect.h > 0 ? (z.rect.w * displayAspect) / z.rect.h : 0;
}

}  // namespace remotewm::layout
