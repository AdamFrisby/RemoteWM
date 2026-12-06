#include "remotewm/layout/json.h"

#include <nlohmann/json.hpp>

namespace remotewm::layout {

namespace {
using nlohmann::json;
constexpr std::size_t kMaxItems = 4096;

json rectJ(const Rect& r) {
    return json::array({r.x, r.y, r.w, r.h});
}
json rectJ(const NormRect& r) {
    return json::array({r.x, r.y, r.w, r.h});
}

template <typename R>
R rectFrom(const json& j) {
    if (!j.is_array() || j.size() != 4)
        throw std::runtime_error("rect must be [x,y,w,h]");
    R r;
    r.x = j[0].get<double>();
    r.y = j[1].get<double>();
    r.w = j[2].get<double>();
    r.h = j[3].get<double>();
    return r;
}

json displayJ(const DisplayInfo& d) {
    return json{{"connector", d.connector},
                {"vendor", d.vendor},
                {"product", d.product},
                {"serial", d.serial},
                {"name", d.name},
                {"identity", d.identity()},
                {"orientation", toString(d.orientation())},
                {"logical", rectJ(d.logical)},
                {"pixels", json::array({d.pixels.w, d.pixels.h})},
                {"scale", d.scale},
                {"rotation", static_cast<int>(d.rotation)},
                {"primary", d.primary},
                {"internal", d.internal},
                {"refresh_hz", d.refreshHz}};
}

DisplayInfo displayFrom(const json& j) {
    if (!j.is_object())
        throw std::runtime_error("display must be an object");
    DisplayInfo d;
    d.connector = j.value("connector", "");
    d.vendor = j.value("vendor", "");
    d.product = j.value("product", "");
    d.serial = j.value("serial", "");
    d.name = j.value("name", "");
    if (d.vendor.empty() && d.product.empty() && j.contains("identity")) {
        const std::string id = j.at("identity").get<std::string>();  // "vendor-product-serial"
        const auto a = id.find('-'), b = id.rfind('-');
        if (a == std::string::npos)
            d.product = id;
        else {
            d.vendor = id.substr(0, a);
            if (b > a) {
                d.product = id.substr(a + 1, b - a - 1);
                d.serial = id.substr(b + 1);
            } else
                d.product = id.substr(a + 1);
        }
    }
    d.scale = j.value("scale", 1.0);
    if (!(d.scale > 0.1 && d.scale < 16))
        throw std::runtime_error("display scale out of range");
    const bool portrait = j.value("orientation", "landscape") == "portrait";
    if (j.contains("pixels")) {
        const auto& p = j.at("pixels");
        if (!p.is_array() || p.size() != 2)
            throw std::runtime_error("pixels must be [w,h]");
        d.pixels = {p[0].get<std::int32_t>(), p[1].get<std::int32_t>()};
        if (d.pixels.w <= 0 || d.pixels.h <= 0 || d.pixels.w > 65535 || d.pixels.h > 65535)
            throw std::runtime_error("display pixel size out of range");
    }
    if (j.contains("logical"))
        d.logical = rectFrom<Rect>(j.at("logical"));
    else if (d.pixels.w > 0)
        d.logical = Rect{0, 0, d.pixels.w / d.scale, d.pixels.h / d.scale};
    else
        d.logical = portrait ? Rect{0, 0, 9, 16} : Rect{0, 0, 16, 9};  // orientation-only placeholder
    switch (j.value("rotation", 0)) {
        case 0:
            d.rotation = Rotation::R0;
            break;
        case 90:
            d.rotation = Rotation::R90;
            break;
        case 180:
            d.rotation = Rotation::R180;
            break;
        case 270:
            d.rotation = Rotation::R270;
            break;
        default:
            throw std::runtime_error("rotation must be 0/90/180/270");
    }
    d.primary = j.value("primary", false);
    d.internal = j.value("internal", false);
    d.refreshHz = j.value("refresh_hz", 60.0);
    return d;
}

json zoneJ(const Zone& z) {
    return json{{"id", z.id.toString()}, {"name", z.name},         {"display", z.display},
                {"rect", rectJ(z.rect)}, {"priority", z.priority}, {"floating", z.floating}};
}

Zone zoneFrom(const json& j) {
    if (!j.is_object())
        throw std::runtime_error("zone must be an object");
    Zone z;
    z.name = j.at("name").get<std::string>();
    z.display = j.value("display", std::string(kAllDisplays));
    z.rect = rectFrom<NormRect>(j.at("rect"));
    z.priority = j.value("priority", 0);
    z.floating = j.value("floating", false);
    if (j.contains("id")) {
        auto id = ZoneId::parse(j.at("id").get<std::string>());
        if (!id)
            throw std::runtime_error("bad zone id");
        z.id = *id;
    } else
        z.id = zoneIdFor(z.display, z.name);
    return z;
}

const json& arrayAt(const json& j, const char* key) {
    static const json empty = json::array();
    if (!j.contains(key))
        return empty;
    const json& a = j.at(key);
    if (!a.is_array() || a.size() > kMaxItems)
        throw std::runtime_error(std::string(key) + " must be a bounded array");
    return a;
}

FitMode fitFrom(const std::string& s) {
    if (s == "contain")
        return FitMode::Contain;
    if (s == "cover")
        return FitMode::Cover;
    if (s == "one_to_one" || s == "1:1")
        return FitMode::OneToOne;
    if (s == "stretch")
        return FitMode::Stretch;
    if (s == "smart_pan")
        return FitMode::SmartPan;
    throw std::runtime_error("unknown fit mode");
}
const char* prioStr(VisibilityPriority p) {
    return p == VisibilityPriority::Low ? "low" : p == VisibilityPriority::High ? "high" : "normal";
}
VisibilityPriority prioFrom(const std::string& s) {
    if (s == "low")
        return VisibilityPriority::Low;
    if (s == "high")
        return VisibilityPriority::High;
    if (s == "normal")
        return VisibilityPriority::Normal;
    throw std::runtime_error("unknown visibility priority");
}
CollapsePolicy collapseFrom(const std::string& s) {
    if (s == "compact_strip")
        return CollapsePolicy::CompactStrip;
    if (s == "overview_only")
        return CollapsePolicy::OverviewOnly;
    if (s == "tab_stack")
        return CollapsePolicy::TabStack;
    throw std::runtime_error("unknown collapse policy");
}
StabilityPolicy stabilityFrom(const std::string& s) {
    if (s == "stable_canvas")
        return StabilityPolicy::StableCanvas;
    if (s == "adaptive_focus")
        return StabilityPolicy::AdaptiveFocus;
    if (s == "workspace_bound")
        return StabilityPolicy::WorkspaceBound;
    if (s == "explicit_multi_monitor")
        return StabilityPolicy::ExplicitMultiMonitor;
    throw std::runtime_error("unknown stability policy");
}

template <typename Id>
Id idFrom(const json& j, const char* key) {
    auto id = Id::parse(j.at(key).get<std::string>());
    if (!id)
        throw std::runtime_error(std::string("bad id: ") + key);
    return *id;
}

template <typename T, typename F>
Result<T> guarded(std::string_view text, F&& f) {
    try {
        return f(json::parse(text));
    } catch (const std::exception& e) {
        return fail(ErrorCode::InvalidArgument, std::string("layout json: ") + e.what());
    }
}
}  // namespace

std::string topologyToJson(const Topology& t, int indent) {
    json arr = json::array();
    for (const auto& d : t.displays)
        arr.push_back(displayJ(d));
    return json{{"displays", arr}, {"fingerprint", fingerprint(t)}}.dump(indent);
}

Result<Topology> topologyFromJson(std::string_view text) {
    return guarded<Topology>(text, [](const json& j) {
        Topology t;
        for (const auto& d : arrayAt(j, "displays"))
            t.displays.push_back(displayFrom(d));
        return t;
    });
}

std::string topologyProfileToJson(const TopologyProfile& p, int indent) {
    json displays = json::array(), zones = json::array();
    for (const auto& d : p.displays) {
        json dj = displayJ(d.saved);
        dj["alias"] = d.alias;
        displays.push_back(std::move(dj));
    }
    for (const auto& z : p.zones)
        zones.push_back(zoneJ(z));
    json t{{"id", p.id.toString()},
           {"name", p.name},
           {"match", {{"confidence_required", p.confidenceRequired}}},
           {"fingerprint", p.savedFingerprint},
           {"displays", displays},
           {"zones", zones}};
    return json{{"topology", t}}.dump(indent);
}

Result<TopologyProfile> topologyProfileFromJson(std::string_view text) {
    return guarded<TopologyProfile>(text, [](const json& root) {
        const json& j = root.at("topology");
        TopologyProfile p;
        p.name = j.at("name").get<std::string>();
        p.id = j.contains("id") ? idFrom<TopologyProfileId>(j, "id")
                                : TopologyProfileId{deterministicUuid("topology-profile-name:" + p.name)};
        if (j.contains("match"))
            p.confidenceRequired = j.at("match").value("confidence_required", 0.80);
        if (!(p.confidenceRequired >= 0 && p.confidenceRequired <= 1))
            throw std::runtime_error("confidence_required out of range");
        p.savedFingerprint = j.value("fingerprint", "");
        for (const auto& d : arrayAt(j, "displays"))
            p.displays.push_back({d.at("alias").get<std::string>(), displayFrom(d)});
        for (const auto& z : arrayAt(j, "zones"))
            p.zones.push_back(zoneFrom(z));
        return p;
    });
}

std::string workspaceToJson(const WorkspaceLayout& w, int indent) {
    json tiles = json::array(), zones = json::array();
    for (const auto& t : w.tiles) {
        json tj{{"id", t.id.toString()},
                {"endpoint", t.endpointAlias},
                {"zone", t.zone},
                {"fit", toString(t.fit)},
                {"visibility_priority", prioStr(t.priority)},
                {"rect", rectJ(t.rectWithinZone)},
                {"z", t.zOrder},
                {"visible", t.visible},
                {"stability", toString(t.stability)}};
        if (!t.endpoint.isNil())
            tj["endpoint_id"] = t.endpoint.toString();
        if (!t.zoneId.isNil())
            tj["zone_id"] = t.zoneId.toString();
        if (t.profile)
            tj["profile_id"] = t.profile->toString();
        if (t.projection)
            tj["projection_id"] = t.projection->toString();
        if (!t.sourceLabel.empty())
            tj["source"] = t.sourceLabel;
        if (t.slot)
            tj["slot"] = *t.slot;
        tiles.push_back(std::move(tj));
    }
    for (const auto& z : w.zones)
        zones.push_back(zoneJ(z));
    json ws{{"id", w.id.toString()},
            {"name", w.name},
            {"policy",
             {{"focus_on_activate", w.policy.focusOnActivate},
              {"privacy_mode", w.policy.privacyMode},
              {"layout_locked", w.policy.layoutLocked},
              {"collapse", toString(w.policy.collapse)},
              {"min_tile", json::array({w.policy.minTile.w, w.policy.minTile.h})}}},
            {"zones", zones},
            {"tiles", tiles}};
    if (w.directSlot)
        ws["direct_slot"] = *w.directSlot;
    if (w.preferredTopology)
        ws["preferred_topology"] = w.preferredTopology->toString();
    return json{{"workspace", ws}}.dump(indent);
}

Result<WorkspaceLayout> workspaceFromJson(std::string_view text) {
    return guarded<WorkspaceLayout>(text, [](const json& root) {
        const json& j = root.at("workspace");
        WorkspaceLayout w;
        w.name = j.at("name").get<std::string>();
        w.id = j.contains("id") ? idFrom<WorkspaceId>(j, "id") : WorkspaceId{deterministicUuid("workspace:" + w.name)};
        if (j.contains("direct_slot"))
            w.directSlot = j.at("direct_slot").get<int>();
        if (j.contains("preferred_topology"))
            w.preferredTopology = idFrom<TopologyProfileId>(j, "preferred_topology");
        if (j.contains("policy")) {
            const json& p = j.at("policy");
            w.policy.focusOnActivate = p.value("focus_on_activate", "");
            w.policy.privacyMode = p.value("privacy_mode", false);
            w.policy.layoutLocked = p.value("layout_locked", true);
            if (p.contains("collapse"))
                w.policy.collapse = collapseFrom(p.at("collapse").get<std::string>());
            if (p.contains("min_tile")) {
                const auto& m = p.at("min_tile");
                if (!m.is_array() || m.size() != 2)
                    throw std::runtime_error("min_tile must be [w,h]");
                w.policy.minTile = {m[0].get<double>(), m[1].get<double>()};
            }
        }
        for (const auto& z : arrayAt(j, "zones"))
            w.zones.push_back(zoneFrom(z));
        std::size_t idx = 0;
        for (const auto& tj : arrayAt(j, "tiles")) {
            TilePlacement t;
            t.endpointAlias = tj.at("endpoint").get<std::string>();
            t.zone = tj.at("zone").get<std::string>();
            t.id =
                tj.contains("id")
                    ? idFrom<TileId>(tj, "id")
                    : TileId{deterministicUuid("tile:" + w.name + ":" + std::to_string(idx) + ":" + t.endpointAlias)};
            if (tj.contains("endpoint_id"))
                t.endpoint = idFrom<EndpointId>(tj, "endpoint_id");
            if (tj.contains("zone_id"))
                t.zoneId = idFrom<ZoneId>(tj, "zone_id");
            if (tj.contains("profile_id"))
                t.profile = idFrom<ConnectionProfileId>(tj, "profile_id");
            if (tj.contains("projection_id"))
                t.projection = idFrom<ProjectionId>(tj, "projection_id");
            t.sourceLabel = tj.value("source", "");
            t.fit = fitFrom(tj.value("fit", "contain"));
            t.priority = prioFrom(tj.value("visibility_priority", "normal"));
            if (tj.contains("rect"))
                t.rectWithinZone = rectFrom<NormRect>(tj.at("rect"));
            t.zOrder = tj.value("z", 0);
            t.visible = tj.value("visible", true);
            if (tj.contains("slot"))
                t.slot = tj.at("slot").get<int>();
            if (tj.contains("stability"))
                t.stability = stabilityFrom(tj.at("stability").get<std::string>());
            w.tiles.push_back(std::move(t));
            ++idx;
        }
        return w;
    });
}

}  // namespace remotewm::layout
