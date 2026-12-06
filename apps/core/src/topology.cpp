// Display topology profiles (design §8.8, §11.4): the shell reports the displays it sees,
// core fingerprints the report, selects the stored profile that matches (libs/layout) or
// derives a new one, and serves profiles + zones so layouts persist per topology.
#include "remotewm/layout/topology.h"

#include <cmath>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"

namespace remotewm::core {

namespace {
const char* kLog = "core.topology";

layout::Topology toLayout(const v1::DisplayTopology& t) {
    layout::Topology out;
    for (const auto& d : t.displays()) {
        layout::DisplayInfo o;
        o.connector = d.key();
        o.vendor = d.manufacturer();
        o.product = d.model();
        o.serial = d.serial();
        o.name = d.name();
        o.logical = layout::Rect{static_cast<double>(d.geometry().x()), static_cast<double>(d.geometry().y()),
                                 static_cast<double>(d.geometry().width()), static_cast<double>(d.geometry().height())};
        o.scale = d.scale() > 0 ? d.scale() : 1.0;
        o.pixels = layout::PixelSize{static_cast<std::int32_t>(std::lround(o.logical.w * o.scale)),
                                     static_cast<std::int32_t>(std::lround(o.logical.h * o.scale))};
        switch (d.rotation_degrees()) {
            case 90:
                o.rotation = layout::Rotation::R90;
                break;
            case 180:
                o.rotation = layout::Rotation::R180;
                break;
            case 270:
                o.rotation = layout::Rotation::R270;
                break;
            default:
                o.rotation = layout::Rotation::R0;
                break;
        }
        o.primary = d.primary();
        o.refreshHz = d.refresh_mhz() ? d.refresh_mhz() / 1000.0 : 60.0;
        out.displays.push_back(std::move(o));
    }
    return out;
}

// The stored profile as libs/layout sees it: every saved display is its own alias (its key).
layout::TopologyProfile toLayoutProfile(const v1::TopologyProfile& t) {
    layout::TopologyProfile p;
    p.id = persist::idFromBytes<TopologyProfileId>(t.id());
    p.name = t.name();
    const auto topo = toLayout(t.topology());
    for (std::size_t i = 0; i < topo.displays.size(); ++i) {
        layout::ProfileDisplay d;
        d.alias = topo.displays[i].connector.empty() ? "display-" + std::to_string(i) : topo.displays[i].connector;
        d.saved = topo.displays[i];
        p.displays.push_back(std::move(d));
    }
    p.savedFingerprint = layout::fingerprint(topo);
    return p;
}

bool validZoneRect(const v1::RectF& r) {
    auto ok = [](double v) { return std::isfinite(v) && v >= -0.001 && v <= 1.001; };
    return ok(r.x()) && ok(r.y()) && ok(r.width()) && ok(r.height()) && r.width() > 0 && r.height() > 0 &&
           r.x() + r.width() <= 1.001 && r.y() + r.height() <= 1.001;
}
}  // namespace

v1::TopologyProfile Core::decorated(const v1::TopologyProfile& t) const {
    v1::TopologyProfile out = t;
    out.set_active(!activeTopology_.empty() && t.id() == activeTopology_);
    return out;
}

Result<v1::TopologyProfile> Core::upsertTopology(v1::TopologyProfile t) {
    if (t.name().empty() || t.name().size() > 256)
        return fail(ErrorCode::InvalidArgument, "topology name is required (<= 256 bytes)");
    if (t.topology().displays_size() > 32 || t.zones_size() > 64 || t.workspace_mapping_size() > 64)
        return fail(ErrorCode::ResourceExhausted, "too many displays / zones / workspace mappings");
    for (const auto& d : t.topology().displays())
        if (d.geometry().width() == 0 || d.geometry().height() == 0 || d.geometry().width() > 65535 ||
            d.geometry().height() > 65535)
            return fail(ErrorCode::InvalidArgument, "display geometry out of range");
    for (auto& z : *t.mutable_zones()) {
        if (z.name().empty() || z.name().size() > 128)
            return fail(ErrorCode::InvalidArgument, "zone name is required");
        if (!validZoneRect(z.rect()))
            return fail(ErrorCode::InvalidArgument, "zone '" + z.name() + "': rect must be normalised (0..1)");
        if (persist::idFromBytes<ZoneId>(z.id()).isNil())
            z.set_id(ZoneId::generate().value.toBytes());
    }
    for (const auto& [rule, ws] : t.workspace_mapping())
        if (!workspaces_.count(ws))
            return fail(ErrorCode::InvalidArgument, "workspace_mapping '" + rule + "' names an unknown workspace");
    if (persist::idFromBytes<TopologyProfileId>(t.id()).isNil())
        t.set_id(TopologyProfileId::generate().value.toBytes());
    // The fingerprint is always derived from the displays (clients cannot desynchronise it).
    t.set_fingerprint(t.topology().displays_size() ? layout::fingerprint(toLayout(t.topology())) : std::string());
    t.set_active(false);
    if (auto st = persist::saveTopology(*store_, t); !st)
        return std::unexpected(st.error());
    topologies_[t.id()] = t;
    count("topologies_upserted");
    v1::StateEvent ev;
    *ev.mutable_topology_changed()->mutable_topology() = decorated(t);
    broadcast(std::move(ev));
    return decorated(t);
}

Status Core::deleteTopology(const std::string& key) {
    auto it = topologies_.find(key);
    if (it == topologies_.end())
        return fail(ErrorCode::NotFound, "no such topology profile");
    if (auto st = store_->topologies.remove(persist::idFromBytes<TopologyProfileId>(key)); !st)
        return st;
    v1::StateEvent ev;
    *ev.mutable_topology_changed()->mutable_topology() = it->second;
    ev.mutable_topology_changed()->set_removed(true);
    if (activeTopology_ == key)
        activeTopology_.clear();
    topologies_.erase(it);
    // Workspaces bound to the profile lose the binding (storage nulls the reference too).
    for (auto& [wk, w] : workspaces_)
        if (w.topology_profile_id() == key) {
            w.clear_topology_profile_id();
            (void)persist::saveWorkspace(*store_, w);
        }
    broadcast(std::move(ev));
    return {};
}

void Core::setActiveTopology(const std::string& key) {
    if (activeTopology_ == key)
        return;
    const std::string previous = activeTopology_;
    activeTopology_ = key;
    count("topology_activations");
    for (const auto& k : {previous, key}) {
        auto it = topologies_.find(k);
        if (it == topologies_.end())
            continue;
        v1::StateEvent ev;
        *ev.mutable_topology_changed()->mutable_topology() = decorated(it->second);
        broadcast(std::move(ev));
    }
    followTopologyVariant();  // the active workspace family switches to its variant for this topology
}

// ReportDisplayTopology: match the stored profiles (§11.4). A confident match activates its
// profile; an unknown arrangement derives and stores a new profile (one zone per display,
// ultrawides split) so the shell always has a profile to hang layouts on. An uncertain match
// activates nothing and asks the user through a notification.
void Core::onDisplayTopology(const v1::DisplayTopology& t) {
    displayTopology_ = t;
    count("topology_reports");
    if (t.displays_size() == 0) {
        setActiveTopology({});
        return;
    }
    const auto current = toLayout(t);
    const std::string fp = layout::fingerprint(current);
    std::vector<layout::TopologyProfile> profiles;
    std::vector<std::string> keys;
    for (const auto& [k, p] : topologies_) {
        if (p.topology().displays_size() == 0)
            continue;
        if (p.fingerprint() == fp) {  // exact arrangement seen before
            setActiveTopology(k);
            return;
        }
        profiles.push_back(toLayoutProfile(p));
        keys.push_back(k);
    }
    const auto sel = layout::selectProfile(profiles, current);
    if (sel.decision == layout::MatchDecision::AutoActivate && sel.profileIndex >= 0) {
        log::info(kLog, "topology.matched", {{"confidence", sel.match.confidence}});
        setActiveTopology(keys[static_cast<std::size_t>(sel.profileIndex)]);
        return;
    }
    if (sel.decision == layout::MatchDecision::PromptUser && sel.profileIndex >= 0) {
        const auto& p = topologies_[keys[static_cast<std::size_t>(sel.profileIndex)]];
        setActiveTopology({});
        notify("info", "Displays resemble topology profile '" + p.name() +
                           "'; activate it (topology.activate) or save a new one");
        return;
    }
    const auto derived = layout::deriveProfile(current);
    v1::TopologyProfile np;
    std::string name = "Displays";
    for (const auto& d : t.displays())
        name += " " + std::to_string(d.geometry().width()) + "x" + std::to_string(d.geometry().height());
    np.set_name(name.substr(0, 200));
    *np.mutable_topology() = t;
    for (const auto& z : derived.zones) {
        if (z.display == "*" || z.display.find('+') != std::string::npos)
            continue;  // display groups: shell-defined
        int index = -1;
        for (std::size_t i = 0; i < derived.displays.size(); ++i)
            if (derived.displays[i].alias == z.display)
                index = static_cast<int>(i);
        if (index < 0 || index >= t.displays_size())
            continue;
        auto* nz = np.add_zones();
        nz->set_name(z.name);
        nz->set_display_key(t.displays(index).key());
        nz->mutable_rect()->set_x(z.rect.x);
        nz->mutable_rect()->set_y(z.rect.y);
        nz->mutable_rect()->set_width(z.rect.w);
        nz->mutable_rect()->set_height(z.rect.h);
        nz->set_floating(z.floating);
    }
    auto saved = upsertTopology(std::move(np));
    if (!saved) {
        log::warn(kLog, "topology.derive_failed", {{"reason", saved.error().message}});
        return;
    }
    count("topologies_derived");
    setActiveTopology(saved->id());
}

}  // namespace remotewm::core
