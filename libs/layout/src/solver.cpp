#include "remotewm/layout/solver.h"

#include <algorithm>
#include <cmath>

namespace remotewm::layout {

const char* toString(VisibilityTier t) noexcept {
    switch (t) {
        case VisibilityTier::Focused:
            return "Focused";
        case VisibilityTier::Visible:
            return "Visible";
        case VisibilityTier::Thumbnail:
            return "Thumbnail";
        case VisibilityTier::HiddenPersistent:
            return "HiddenPersistent";
    }
    return "HiddenPersistent";
}
const char* toString(CollapsePolicy p) noexcept {
    switch (p) {
        case CollapsePolicy::CompactStrip:
            return "compact_strip";
        case CollapsePolicy::OverviewOnly:
            return "overview_only";
        case CollapsePolicy::TabStack:
            return "tab_stack";
    }
    return "compact_strip";
}
const char* toString(StabilityPolicy p) noexcept {
    switch (p) {
        case StabilityPolicy::StableCanvas:
            return "stable_canvas";
        case StabilityPolicy::AdaptiveFocus:
            return "adaptive_focus";
        case StabilityPolicy::WorkspaceBound:
            return "workspace_bound";
        case StabilityPolicy::ExplicitMultiMonitor:
            return "explicit_multi_monitor";
    }
    return "stable_canvas";
}
const char* toString(RemapReason r) noexcept {
    switch (r) {
        case RemapReason::None:
            return "none";
        case RemapReason::ZoneMissing:
            return "zone_missing";
        case RemapReason::DisplayMissing:
            return "display_missing";
        case RemapReason::DisplacedByPrimary:
            return "displaced_by_primary";
        case RemapReason::ShrunkForStrip:
            return "shrunk_for_strip";
        case RemapReason::ClampedToDisplay:
            return "clamped_to_display";
        case RemapReason::MinimumSize:
            return "minimum_size";
        case RemapReason::CollapsedToOverview:
            return "collapsed_to_overview";
    }
    return "none";
}

void WorkspaceVariants::save(const TopologyProfileId& topology, WorkspaceLayout layout) {
    if (!first_)
        first_ = layout.preferredTopology.value_or(topology);
    variants_[topology] = std::move(layout);
}
const WorkspaceLayout* WorkspaceVariants::find(const TopologyProfileId& topology) const {
    auto it = variants_.find(topology);
    return it == variants_.end() ? nullptr : &it->second;
}
const WorkspaceLayout* WorkspaceVariants::resolve(const TopologyProfileId& topology) const {
    if (auto* v = find(topology))
        return v;
    if (first_)
        if (auto* v = find(*first_))
            return v;
    return variants_.empty() ? nullptr : &variants_.begin()->second;
}

const SolvedTile* SolvedLayout::find(const TileId& id) const {
    for (const auto& t : tiles)
        if (t.id == id)
            return &t;
    return nullptr;
}

std::string tileLabel(std::string_view endpointName, std::string_view sourceLabel, std::string_view presentationAlias) {
    if (!presentationAlias.empty())
        return std::string(presentationAlias);
    if (sourceLabel.empty())
        return std::string(endpointName);
    return std::string(endpointName) + " / " + std::string(sourceLabel);
}

namespace {

const Zone* lookupZone(const WorkspaceLayout& ws, const TopologyProfile& p, const TilePlacement& t) {
    if (!t.zoneId.isNil()) {
        for (const auto& z : ws.zones)
            if (z.id == t.zoneId)
                return &z;
        for (const auto& z : p.zones)
            if (z.id == t.zoneId)
                return &z;
    }
    for (const auto& z : ws.zones)
        if (z.name == t.zone)
            return &z;
    for (const auto& z : p.zones)
        if (z.name == t.zone)
            return &z;
    return nullptr;
}

int displayFor(const Topology& t, const Rect& r) {
    int best = -1;
    double bestArea = 0;
    for (std::size_t i = 0; i < t.displays.size(); ++i) {
        const double a = intersect(t.displays[i].logical, r).area();
        if (a > bestArea + 1e-9) {
            bestArea = a;
            best = static_cast<int>(i);
        }
    }
    return best;
}

struct Work {
    bool placed = false;
    bool spansDisplays = false;
    Rect rect;
    int display = -1;
};

}  // namespace

Result<SolvedLayout> solve(const SolveInput& in) {
    if (!in.workspace || !in.profile || !in.current)
        return fail(ErrorCode::InvalidArgument, "solve: missing input");
    const WorkspaceLayout& ws = *in.workspace;
    const TopologyProfile& profile = *in.profile;
    const Topology& topo = *in.current;
    if (topo.displays.empty())
        return fail(ErrorCode::Unavailable, "solve: no displays");
    for (const auto& d : topo.displays)
        if (d.logical.empty() || !(d.scale > 0))
            return fail(ErrorCode::InvalidArgument, "solve: invalid display geometry");

    SolvedLayout out;
    out.match = in.match ? *in.match : matchProfile(profile, topo);
    const std::size_t n = ws.tiles.size();
    std::vector<Work> work(n);
    out.tiles.resize(n);

    auto indexOfTile = [&](const TileId& id) -> int {
        for (std::size_t i = 0; i < n; ++i)
            if (ws.tiles[i].id == id)
                return static_cast<int>(i);
        return -1;
    };

    // --- 1. resolve saved zones against current displays ---
    for (std::size_t i = 0; i < n; ++i) {
        const auto& t = ws.tiles[i];
        auto& s = out.tiles[i];
        s.id = t.id;
        s.endpoint = t.endpoint;
        s.endpointAlias = t.endpointAlias;
        s.fit = t.fit;
        s.z = t.zOrder;
        if (auto it = in.temp.availability.find(t.id); it != in.temp.availability.end())
            s.availability = it->second;
        const Zone* zone = lookupZone(ws, profile, t);
        if (!zone) {
            s.reason = RemapReason::ZoneMissing;
            s.reasonDetail = "zone '" + t.zone + "' is not defined";
            continue;
        }
        auto parent = zoneParentRect(*zone, profile, topo, out.match);
        if (!parent) {
            s.reason = RemapReason::DisplayMissing;
            s.reasonDetail = "display '" + zone->display + "' for zone '" + zone->name + "' is not connected";
            continue;
        }
        work[i].rect = resolve(t.rectWithinZone, resolve(zone->rect, *parent));
        work[i].display = displayFor(topo, work[i].rect);
        work[i].placed = work[i].display >= 0;
        work[i].spansDisplays = zone->display == kAllDisplays || zone->display.find('+') != std::string::npos;
        s.pip = zone->floating;
        if (zone->floating)
            s.z += 1000;
    }

    // --- 2. primary tile (priority 1: keep primary endpoint visible) ---
    int primary = -1;
    if (in.temp.focused)
        primary = indexOfTile(*in.temp.focused);
    if (primary < 0 && !ws.policy.focusOnActivate.empty())
        for (std::size_t i = 0; i < n && primary < 0; ++i)
            if (ws.tiles[i].endpointAlias == ws.policy.focusOnActivate)
                primary = static_cast<int>(i);
    if (primary < 0) {
        for (std::size_t i = 0; i < n; ++i) {
            if (!ws.tiles[i].visible)
                continue;
            if (primary < 0 || ws.tiles[i].priority > ws.tiles[static_cast<std::size_t>(primary)].priority)
                primary = static_cast<int>(i);
        }
    }
    if (primary >= 0)
        out.primary = ws.tiles[static_cast<std::size_t>(primary)].id;

    // --- 3. remap orphans (§11.5) ---
    std::vector<std::size_t> orphans;
    for (std::size_t i = 0; i < n; ++i)
        if (!work[i].placed && ws.tiles[i].visible)
            orphans.push_back(i);
    int target = topo.primaryIndex();
    if (!orphans.empty()) {
        out.remapped = true;
        const auto pi = static_cast<std::size_t>(std::max(primary, 0));
        if (primary >= 0 && work[pi].placed)
            target = work[pi].display;
        const Rect D = topo.displays[static_cast<std::size_t>(target)].logical;
        if (primary >= 0 && !work[pi].placed) {
            // Primary endpoint takes the main zone of the remaining display; its previous occupants make room.
            for (std::size_t i = 0; i < n; ++i) {
                if (i == pi || !work[i].placed || work[i].display != target || !ws.tiles[i].visible)
                    continue;
                work[i].placed = false;
                out.tiles[i].reason = RemapReason::DisplacedByPrimary;
                out.tiles[i].reasonDetail = "made room for the primary endpoint";
                orphans.push_back(i);
            }
            work[pi].placed = true;
            work[pi].rect = D;
            work[pi].display = target;
            std::erase(orphans, pi);
        }
        std::stable_sort(orphans.begin(), orphans.end(), [&](std::size_t a, std::size_t b) {
            if (ws.tiles[a].priority != ws.tiles[b].priority)
                return ws.tiles[a].priority > ws.tiles[b].priority;
            return a < b;  // preserve relative ordering (priority 6)
        });
        std::size_t stripCount = 0;
        if (ws.policy.collapse == CollapsePolicy::CompactStrip && !orphans.empty()) {
            const double stripH = std::clamp(D.h * 0.22, std::min(120.0, D.h * 0.3), D.h * 0.3);
            const double slotW = std::max(stripH * 1.6, 160.0);
            const bool roomForMain = D.h - stripH >= std::min(ws.policy.minTile.h, D.h * 0.6);
            if (roomForMain)
                stripCount = std::min<std::size_t>(orphans.size(),
                                                   static_cast<std::size_t>(std::max(1.0, std::floor(D.w / slotW))));
            if (stripCount > 0) {
                const Rect main{D.x, D.y, D.w, D.h - stripH};
                for (std::size_t i = 0; i < n; ++i) {
                    if (!work[i].placed || work[i].display != target || work[i].spansDisplays)
                        continue;
                    work[i].rect = resolve(normalise(intersect(work[i].rect, D), D), main);
                    if (out.tiles[i].reason == RemapReason::None) {
                        out.tiles[i].reason = RemapReason::ShrunkForStrip;
                        out.tiles[i].reasonDetail = "rescaled to make room for the compact strip";
                    }
                }
                const double w = std::min(slotW, D.w / static_cast<double>(stripCount));
                for (std::size_t k = 0; k < stripCount; ++k) {
                    const std::size_t i = orphans[k];
                    work[i].placed = true;
                    work[i].display = target;
                    work[i].rect = Rect{D.x + w * static_cast<double>(k), D.bottom() - stripH, w, stripH};
                    out.tiles[i].compact = true;
                }
            }
        }
        for (std::size_t k = stripCount; k < orphans.size(); ++k) {
            const std::size_t i = orphans[k];
            auto& s = out.tiles[i];
            if (ws.policy.collapse == CollapsePolicy::TabStack && primary >= 0) {
                s.tabbed = true;
                work[i].rect = work[pi].rect;
                work[i].display = work[pi].display;
            } else {
                s.overviewOnly = true;
                if (s.reason == RemapReason::None || ws.policy.collapse == CollapsePolicy::CompactStrip) {
                    if (s.reasonDetail.empty())
                        s.reasonDetail = "collapsed to overview";
                    else
                        s.reasonDetail += "; collapsed to overview";
                    if (s.reason == RemapReason::None)
                        s.reason = RemapReason::CollapsedToOverview;
                }
            }
        }
    }

    // --- 4. ephemeral geometry (§11.2); saved layout untouched ---
    if (in.temp.swap) {
        const int a = indexOfTile(in.temp.swap->first), b = indexOfTile(in.temp.swap->second);
        if (a >= 0 && b >= 0 && work[static_cast<std::size_t>(a)].placed && work[static_cast<std::size_t>(b)].placed) {
            std::swap(work[static_cast<std::size_t>(a)].rect, work[static_cast<std::size_t>(b)].rect);
            std::swap(work[static_cast<std::size_t>(a)].display, work[static_cast<std::size_t>(b)].display);
            out.tiles[static_cast<std::size_t>(a)].temporary = out.tiles[static_cast<std::size_t>(b)].temporary = true;
        }
    }
    std::vector<bool> covered(n, false);
    if (in.temp.maximised) {
        if (const int m = indexOfTile(*in.temp.maximised); m >= 0) {
            const auto mi = static_cast<std::size_t>(m);
            const int disp = work[mi].placed ? work[mi].display : target;
            const Rect D = topo.displays[static_cast<std::size_t>(disp)].logical;
            for (std::size_t i = 0; i < n; ++i)
                if (i != mi && work[i].placed && work[i].display == disp)
                    covered[i] = true;
            work[mi].placed = true;
            work[mi].display = disp;
            work[mi].rect = D;
            auto& s = out.tiles[mi];
            s.temporary = true;
            s.overviewOnly = s.tabbed = s.compact = false;
            s.z += 2000;
            // picture-in-picture over the maximised tile (intentional overlap)
            std::size_t k = 0;
            for (const auto& pid : in.temp.pip) {
                const int p = indexOfTile(pid);
                if (p < 0 || p == m)
                    continue;
                const auto pidx = static_cast<std::size_t>(p);
                const double w = D.w * 0.22, h = D.h * 0.22, margin = std::min(D.w, D.h) * 0.02;
                work[pidx].placed = true;
                work[pidx].display = disp;
                work[pidx].rect =
                    Rect{D.right() - margin - w, D.bottom() - (margin + h) * static_cast<double>(k + 1), w, h};
                covered[pidx] = false;
                auto& ps = out.tiles[pidx];
                ps.pip = ps.compact = ps.temporary = true;
                ps.overviewOnly = ps.tabbed = false;
                ps.z += 3000 + static_cast<int>(k);
                ++k;
            }
        }
    }
    if (in.temp.peek) {
        if (const int p = indexOfTile(*in.temp.peek); p >= 0) {
            const auto pidx = static_cast<std::size_t>(p);
            const int disp = work[pidx].placed && !out.tiles[pidx].tabbed ? work[pidx].display : target;
            const Rect D = topo.displays[static_cast<std::size_t>(disp)].logical;
            work[pidx].placed = true;
            work[pidx].display = disp;
            work[pidx].rect = Rect{D.x + D.w * 0.15, D.y + D.h * 0.15, D.w * 0.7, D.h * 0.7};
            covered[pidx] = false;
            auto& s = out.tiles[pidx];
            s.temporary = s.pip = true;
            s.overviewOnly = s.tabbed = false;
            s.z += 4000;
        }
    }

    // --- 5. bounds / minimum size (priorities 3, 4), pixels, tiers ---
    for (std::size_t i = 0; i < n; ++i) {
        const auto& t = ws.tiles[i];
        auto& s = out.tiles[i];
        auto& w = work[i];
        const bool isFocused = in.temp.focused && *in.temp.focused == t.id;
        if ((w.placed || s.tabbed) && w.display >= 0) {
            const auto& disp = topo.displays[static_cast<std::size_t>(w.display)];
            const Rect D = disp.logical;
            Rect r = w.rect;
            if (!w.spansDisplays) {
                const Rect c = intersect(r, D);
                if (!nearlyEqual(c, r, 1e-6)) {
                    r = c.empty() ? D : c;
                    if (s.reason == RemapReason::None)
                        s.reason = RemapReason::ClampedToDisplay;
                }
                if (!s.compact && !s.pip) {
                    const double minW = std::min(ws.policy.minTile.w, D.w), minH = std::min(ws.policy.minTile.h, D.h);
                    if (r.w + 1e-9 < minW || r.h + 1e-9 < minH) {
                        r.w = std::max(r.w, minW);
                        r.h = std::max(r.h, minH);
                        r.x = std::clamp(r.x, D.x, D.right() - r.w);
                        r.y = std::clamp(r.y, D.y, D.bottom() - r.h);
                        if (s.reason == RemapReason::None)
                            s.reason = RemapReason::MinimumSize;
                    }
                }
            }
            s.displayIndex = w.display;
            s.logical = r;
            s.displayLocal = Rect{r.x - D.x, r.y - D.y, r.w, r.h};
            s.physical = toPixels(s.displayLocal, disp.scale);
        }
        s.visible = t.visible && w.placed && !covered[i] && !s.overviewOnly && !s.tabbed;
        if (s.visible && isFocused)
            s.tier = VisibilityTier::Focused;
        else if (s.visible)
            s.tier = in.temp.overview ? VisibilityTier::Thumbnail : VisibilityTier::Visible;
        else if (s.overviewOnly || (in.temp.overview && t.visible))
            s.tier = VisibilityTier::Thumbnail;
        else
            s.tier = VisibilityTier::HiddenPersistent;
    }
    // §27.4 step 8: focus survives only if the focused tile is still visible.
    if (in.temp.focused) {
        const auto* f = out.find(*in.temp.focused);
        if (f && f->visible)
            out.focusHint = f->id;
    } else if (primary >= 0 && out.tiles[static_cast<std::size_t>(primary)].visible) {
        out.focusHint = out.tiles[static_cast<std::size_t>(primary)].id;
    }
    return out;
}

}  // namespace remotewm::layout
