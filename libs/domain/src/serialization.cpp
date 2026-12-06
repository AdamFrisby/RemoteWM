#include "remotewm/domain/serialization.h"

#include <cmath>
#include <limits>

namespace remotewm::domain {
namespace {
using nlohmann::json;

constexpr std::size_t kMaxString = 4096;
constexpr std::size_t kMaxArray = 4096;

template <typename E>
std::string es(E e) {
    return std::string(toString(e));
}

// Records the first error; later reads become no-ops so call sites stay linear.
struct Ctx {
    bool failed = false;
    Error error;
    void set(std::string msg) {
        if (failed)
            return;
        failed = true;
        error = Error{ErrorCode::InvalidArgument, std::move(msg)};
    }
};

struct Reader {
    const json* o = nullptr;  // null = section absent (all reads keep defaults)
    std::string path;
    Ctx* ctx = nullptr;

    const json* find(const char* key) const {
        if (!o || ctx->failed)
            return nullptr;
        auto it = o->find(key);
        return it == o->end() || it->is_null() ? nullptr : &*it;
    }
    std::string at(const char* key) const { return path + "." + key; }

    void str(const char* key, std::string& out, bool required = false) const {
        const json* v = find(key);
        if (!v) {
            if (required && !ctx->failed)
                ctx->set(at(key) + " is required");
            return;
        }
        if (!v->is_string())
            return ctx->set(at(key) + " must be a string");
        const auto& s = v->get_ref<const std::string&>();
        if (s.size() > kMaxString)
            return ctx->set(at(key) + " is too long");
        out = s;
    }
    void boolean(const char* key, bool& out) const {
        const json* v = find(key);
        if (!v)
            return;
        if (!v->is_boolean())
            return ctx->set(at(key) + " must be a boolean");
        out = v->get<bool>();
    }
    template <typename T>
    void integer(const char* key, T& out, std::int64_t lo, std::int64_t hi) const {
        const json* v = find(key);
        if (!v)
            return;
        if (!v->is_number_integer())
            return ctx->set(at(key) + " must be an integer");
        const auto n = v->get<std::int64_t>();
        if (v->is_number_unsigned() && v->get<std::uint64_t>() > static_cast<std::uint64_t>(hi))
            return ctx->set(at(key) + " out of range");
        if (n < lo || n > hi)
            return ctx->set(at(key) + " out of range");
        out = static_cast<T>(n);
    }
    void number(const char* key, double& out) const {
        const json* v = find(key);
        if (!v)
            return;
        if (!v->is_number())
            return ctx->set(at(key) + " must be a number");
        out = v->get<double>();
        if (!std::isfinite(out))
            ctx->set(at(key) + " must be finite");
    }
    template <typename E>
    void en(const char* key, E& out) const {
        const json* v = find(key);
        if (!v)
            return;
        if (!v->is_string() || !fromString(v->get_ref<const std::string&>(), out))
            ctx->set(at(key) + " has an unknown value");
    }
    Reader child(const char* key) const {
        const json* v = find(key);
        if (v && !v->is_object()) {
            ctx->set(at(key) + " must be an object");
            v = nullptr;
        }
        return Reader{v, at(key), ctx};
    }
    // Calls fn(Reader) for each object element.
    template <typename Fn>
    void objects(const char* key, Fn&& fn) const {
        const json* v = find(key);
        if (!v)
            return;
        if (!v->is_array())
            return ctx->set(at(key) + " must be an array");
        if (v->size() > kMaxArray)
            return ctx->set(at(key) + " has too many entries");
        std::size_t i = 0;
        for (const auto& el : *v) {
            const std::string p = at(key) + "[" + std::to_string(i++) + "]";
            if (!el.is_object())
                return ctx->set(p + " must be an object");
            fn(Reader{&el, p, ctx});
            if (ctx->failed)
                return;
        }
    }
    void strings(const char* key, std::vector<std::string>& out) const {
        const json* v = find(key);
        if (!v)
            return;
        if (!v->is_array() || v->size() > kMaxArray)
            return ctx->set(at(key) + " must be an array");
        for (const auto& el : *v) {
            if (!el.is_string() || el.get_ref<const std::string&>().size() > kMaxString)
                return ctx->set(at(key) + " must contain strings");
            out.push_back(el.get<std::string>());
        }
    }
    template <typename Id>
    void id(const char* key, Id& out, bool required = false) const {
        std::string s;
        str(key, s, required);
        if (s.empty() || ctx->failed)
            return;
        auto parsed = Id::parse(s);
        if (!parsed)
            return ctx->set(at(key) + " must be a UUID");
        out = *parsed;
    }
};

// Validates the envelope and returns a reader for the named root object.
Result<Reader> open(const json& doc, const char* root, Ctx& ctx) {
    if (!doc.is_object())
        return fail(ErrorCode::InvalidArgument, "document must be a JSON object");
    auto ver = doc.find("schema_version");
    if (ver == doc.end() || !ver->is_number_integer())
        return fail(ErrorCode::InvalidArgument, "schema_version is required");
    const auto v = ver->get<std::int64_t>();
    if (v < 1)
        return fail(ErrorCode::InvalidArgument, "schema_version must be >= 1");
    if (v > kExportSchemaVersion)
        return fail(ErrorCode::Unsupported, "schema_version " + std::to_string(v) +
                                                " is newer than supported version " +
                                                std::to_string(kExportSchemaVersion));
    auto it = doc.find(root);
    if (it == doc.end() || !it->is_object())
        return fail(ErrorCode::InvalidArgument, std::string("document must contain a '") + root + "' object");
    return Reader{&*it, root, &ctx};
}

json displayToJson(const DisplaySettings& d, bool withFit) {
    json j{{"policy", es(d.policy)}, {"width", d.width}, {"height", d.height}};
    if (withFit)
        j["fit"] = es(d.fit);
    return j;
}
void readDisplay(const Reader& r, DisplaySettings& d) {
    r.en("policy", d.policy);
    r.integer("width", d.width, 0, 65535);
    r.integer("height", d.height, 0, 65535);
    r.en("fit", d.fit);
}

json profileToJson(const ConnectionProfile& p) {
    json j{
        {"name", p.name},
        {"protocol", es(p.protocol)},
        {"mode", es(p.mode)},
        {"credential_ref", p.credentialRef},
        {"lifecycle", es(p.lifecycle)},
        {"sensitive", p.sensitive},
        {"display", displayToJson(p.display, true)},
        {"security", {{"nla_required", p.security.nlaRequired}, {"certificate", es(p.security.certificate)}}},
        {"clipboard", {{"text", es(p.clipboard.text)}, {"cross_zone", es(p.clipboard.crossZone)}}},
        {"audio", {{"playback", es(p.audio.playback)}}},
        {"reconnect",
         {{"enabled", p.reconnect.enabled},
          {"max_attempts", p.reconnect.maxAttempts},
          {"stable_reset_seconds", p.reconnect.stableResetSeconds},
          {"new_session_after_remote_logout", p.reconnect.newSessionAfterRemoteLogout}}},
    };
    if (!p.id.isNil())
        j["id"] = p.id.toString();
    if (p.port)
        j["port"] = p.port;
    if (!p.protocolVersion.empty())
        j["protocol_version"] = p.protocolVersion;
    if (!p.gateway.empty())
        j["gateway"] = p.gateway;
    if (!p.keyboardMapping.empty())
        j["keyboard_mapping"] = p.keyboardMapping;
    if (!p.protocolSettings.empty())
        j["protocol_settings"] = p.protocolSettings;
    return j;
}

void readProfile(const Reader& r, ConnectionProfile& p) {
    r.id("id", p.id);
    r.str("name", p.name, true);
    r.en("protocol", p.protocol);
    r.en("mode", p.mode);
    r.str("credential_ref", p.credentialRef);
    r.en("lifecycle", p.lifecycle);
    r.boolean("sensitive", p.sensitive);
    r.integer("port", p.port, 0, 65535);
    r.str("protocol_version", p.protocolVersion);
    r.str("gateway", p.gateway);
    r.str("keyboard_mapping", p.keyboardMapping);
    readDisplay(r.child("display"), p.display);
    auto sec = r.child("security");
    sec.boolean("nla_required", p.security.nlaRequired);
    sec.en("certificate", p.security.certificate);
    auto clip = r.child("clipboard");
    clip.en("text", p.clipboard.text);
    clip.en("cross_zone", p.clipboard.crossZone);
    r.child("audio").en("playback", p.audio.playback);
    auto rc = r.child("reconnect");
    rc.boolean("enabled", p.reconnect.enabled);
    rc.integer("max_attempts", p.reconnect.maxAttempts, 0, 1000000);
    rc.integer("stable_reset_seconds", p.reconnect.stableResetSeconds, 0, 86400);
    rc.boolean("new_session_after_remote_logout", p.reconnect.newSessionAfterRemoteLogout);
    auto ps = r.child("protocol_settings");
    if (ps.o) {
        if (ps.o->size() > 256)
            return r.ctx->set(ps.path + " has too many entries");
        for (auto it = ps.o->begin(); it != ps.o->end(); ++it) {
            if (!it->is_string() || it->get_ref<const std::string&>().size() > kMaxString)
                return r.ctx->set(ps.path + "." + it.key() + " must be a string");
            p.protocolSettings[it.key()] = it->get<std::string>();
        }
    }
}

json projectionToJson(const DesktopProjection& p) {
    json j{
        {"id", p.key},
        {"name", p.name},
        {"provider", es(p.provider)},
        {"source",
         {{"provider_id", p.source.providerId},
          {"fallback_name", p.source.fallbackName},
          {"allow_ordinal_rebind", p.source.allowOrdinalRebind}}},
        {"requested_mode", es(p.requestedMode)},
        {"display", displayToJson(p.display, false)},
        {"transport",
         {{"protocol", p.transportProtocol == Protocol::Vnc ? std::string("rfb") : es(p.transportProtocol)},
          {"route", es(p.route)}}},
        {"lifecycle",
         {{"maintain_while_controller_logged_in", p.maintainWhileControllerLoggedIn},
          {"on_ambiguous_source", es(p.onAmbiguousSource)}}},
        {"security",
         {{"projection_permission", p.explicitPermission ? "explicit" : "implicit"},
          {"shield_on_endpoint_lock", p.shieldOnEndpointLock}}},
    };
    if (!p.id.isNil())
        j["uuid"] = p.id.toString();
    return j;
}

void readProjection(const Reader& r, DesktopProjection& p) {
    r.str("id", p.key);
    r.id("uuid", p.id);
    r.str("name", p.name, true);
    r.en("provider", p.provider);
    auto src = r.child("source");
    src.str("provider_id", p.source.providerId);
    src.str("fallback_name", p.source.fallbackName);
    src.boolean("allow_ordinal_rebind", p.source.allowOrdinalRebind);
    r.en("requested_mode", p.requestedMode);
    readDisplay(r.child("display"), p.display);
    auto tr = r.child("transport");
    tr.en("protocol", p.transportProtocol);
    tr.en("route", p.route);
    auto lc = r.child("lifecycle");
    lc.boolean("maintain_while_controller_logged_in", p.maintainWhileControllerLoggedIn);
    lc.en("on_ambiguous_source", p.onAmbiguousSource);
    auto sec = r.child("security");
    std::string perm;
    sec.str("projection_permission", perm);
    if (!perm.empty()) {
        if (perm != "explicit" && perm != "implicit")
            return r.ctx->set(sec.path + ".projection_permission has an unknown value");
        p.explicitPermission = perm == "explicit";
    }
    sec.boolean("shield_on_endpoint_lock", p.shieldOnEndpointLock);
}

json rectToJson(const NormRect& r) {
    return json::array({r.x, r.y, r.w, r.h});
}

void readRect(const Reader& r, const char* key, NormRect& out) {
    const json* v = r.find(key);
    if (!v)
        return;
    if (!v->is_array() || v->size() != 4)
        return r.ctx->set(r.at(key) + " must be [x, y, w, h]");
    double vals[4];
    for (std::size_t i = 0; i < 4; ++i) {
        if (!(*v)[i].is_number())
            return r.ctx->set(r.at(key) + " must contain numbers");
        vals[i] = (*v)[i].get<double>();
        if (!std::isfinite(vals[i]))
            return r.ctx->set(r.at(key) + " must be finite");
    }
    out = NormRect{vals[0], vals[1], vals[2], vals[3]};
}

json envelope(const char* root, json body) {
    return json{{"schema_version", kExportSchemaVersion}, {root, std::move(body)}};
}

}  // namespace

// ---- endpoint --------------------------------------------------------------
json endpointToJson(const Endpoint& e) {
    json j{
        {"id", e.id.toString()},
        {"name", e.name},
        {"presentation_alias", e.presentationAlias},
        {"os_family", es(e.osFamily)},
        {"trust_zone", e.trustZone},
        {"tags", e.tags},
        {"notes", e.notes},
    };
    if (e.directSlot)
        j["direct_slot"] = *e.directSlot;
    if (e.colorOverride)
        j["color"] = e.colorOverride->toHex();
    if (e.companion)
        j["companion"] = e.companion->toString();
    if (!e.lastKnownFingerprint.empty())
        j["identity_fingerprint"] = e.lastKnownFingerprint;
    j["addresses"] = json::array();
    for (const auto& a : e.addresses)
        j["addresses"].push_back({{"value", a.value}, {"scope", es(a.scope)}, {"priority", a.priority}});
    if (e.wake)
        j["wake"] = {{"mac", e.wake->mac}, {"relay", e.wake->relay}, {"timeout_seconds", e.wake->timeoutSeconds}};
    j["profiles"] = json::array();
    for (const auto& p : e.profiles)
        j["profiles"].push_back(profileToJson(p));
    j["projections"] = json::array();
    for (const auto& p : e.projections)
        j["projections"].push_back(projectionToJson(p));
    return envelope("endpoint", std::move(j));
}

Result<Endpoint> endpointFromJson(const json& doc) {
    Ctx ctx;
    auto opened = open(doc, "endpoint", ctx);
    if (!opened)
        return std::unexpected(opened.error());
    const Reader& r = *opened;
    Endpoint e;
    r.id("id", e.id, true);
    r.str("name", e.name, true);
    r.str("presentation_alias", e.presentationAlias);
    r.en("os_family", e.osFamily);
    r.str("trust_zone", e.trustZone);
    if (r.find("direct_slot")) {
        int slot = 0;
        r.integer("direct_slot", slot, 1, 9);
        e.directSlot = slot;
    }
    std::string color;
    r.str("color", color);
    if (!color.empty()) {
        e.colorOverride = Rgb::parseHex(color);
        if (!e.colorOverride)
            ctx.set("endpoint.color must be #rrggbb");
    }
    if (r.find("companion")) {
        CompanionId c;
        r.id("companion", c);
        e.companion = c;
    }
    r.str("identity_fingerprint", e.lastKnownFingerprint);
    r.strings("tags", e.tags);
    r.str("notes", e.notes);
    r.objects("addresses", [&](const Reader& a) {
        NetworkAddress addr;
        a.str("value", addr.value, true);
        a.en("scope", addr.scope);
        a.integer("priority", addr.priority, -1000000, 1000000);
        e.addresses.push_back(std::move(addr));
    });
    if (auto w = r.child("wake"); w.o) {
        WakeIdentity wake;
        w.str("mac", wake.mac, true);
        w.str("relay", wake.relay);
        w.integer("timeout_seconds", wake.timeoutSeconds, 1, 3600);
        e.wake = std::move(wake);
    }
    r.objects("profiles", [&](const Reader& p) {
        ConnectionProfile profile;
        readProfile(p, profile);
        e.profiles.push_back(std::move(profile));
    });
    r.objects("projections", [&](const Reader& p) {
        DesktopProjection proj;
        proj.endpointId = e.id;
        readProjection(p, proj);
        e.projections.push_back(std::move(proj));
    });
    if (ctx.failed)
        return std::unexpected(ctx.error);
    return e;
}

// ---- topology --------------------------------------------------------------
json topologyToJson(const TopologyProfile& t) {
    json j{{"name", t.name}, {"match", {{"confidence_required", t.confidenceRequired}}}};
    if (!t.id.isNil())
        j["id"] = t.id.toString();
    j["displays"] = json::array();
    for (const auto& d : t.displays) {
        json dj{{"alias", d.alias}, {"identity", d.identity}, {"orientation", es(d.orientation)}};
        if (d.primary)
            dj["primary"] = true;
        j["displays"].push_back(std::move(dj));
    }
    j["zones"] = json::array();
    for (const auto& z : t.zones) {
        json zj{{"name", z.name}, {"display", z.display}, {"rect", rectToJson(z.rect)}};
        if (!z.id.isNil())
            zj["id"] = z.id.toString();
        j["zones"].push_back(std::move(zj));
    }
    return envelope("topology", std::move(j));
}

Result<TopologyProfile> topologyFromJson(const json& doc) {
    Ctx ctx;
    auto opened = open(doc, "topology", ctx);
    if (!opened)
        return std::unexpected(opened.error());
    const Reader& r = *opened;
    TopologyProfile t;
    r.id("id", t.id);
    r.str("name", t.name, true);
    r.child("match").number("confidence_required", t.confidenceRequired);
    r.objects("displays", [&](const Reader& d) {
        DisplayRef ref;
        d.str("alias", ref.alias, true);
        d.str("identity", ref.identity);
        d.en("orientation", ref.orientation);
        d.boolean("primary", ref.primary);
        t.displays.push_back(std::move(ref));
    });
    r.objects("zones", [&](const Reader& z) {
        Zone zone;
        z.id("id", zone.id);
        z.str("name", zone.name, true);
        z.str("display", zone.display);
        readRect(z, "rect", zone.rect);
        t.zones.push_back(std::move(zone));
    });
    if (ctx.failed)
        return std::unexpected(ctx.error);
    return t;
}

// ---- workspace -------------------------------------------------------------
json workspaceToJson(const Workspace& w) {
    json j{
        {"name", w.name},
        {"policy",
         {{"focus_on_activate", w.focusOnActivate},
          {"privacy_mode", w.privacyMode},
          {"layout_locked", w.layoutLocked}}},
    };
    if (!w.id.isNil())
        j["id"] = w.id.toString();
    if (w.directSlot)
        j["direct_slot"] = *w.directSlot;
    if (!w.topology.empty())
        j["topology"] = w.topology;
    j["tiles"] = json::array();
    for (const auto& t : w.tiles) {
        json tj{{"endpoint", t.endpoint}, {"zone", t.zone}, {"fit", es(t.fit)}};
        if (!t.id.isNil())
            tj["id"] = t.id.toString();
        if (t.projection)
            tj["projection"] = t.projection->toString();
        if (t.geometry)
            tj["rect"] = rectToJson(*t.geometry);
        if (t.zOrder)
            tj["z_order"] = t.zOrder;
        if (!t.visibilityPriority.empty())
            tj["visibility_priority"] = t.visibilityPriority;
        if (t.pinnedAudio)
            tj["pinned_audio"] = true;
        if (!t.labelVisible)
            tj["label_visible"] = false;
        if (t.layoutLocked)
            tj["layout_locked"] = true;
        j["tiles"].push_back(std::move(tj));
    }
    return envelope("workspace", std::move(j));
}

Result<Workspace> workspaceFromJson(const json& doc) {
    Ctx ctx;
    auto opened = open(doc, "workspace", ctx);
    if (!opened)
        return std::unexpected(opened.error());
    const Reader& r = *opened;
    Workspace w;
    r.id("id", w.id);
    r.str("name", w.name, true);
    if (r.find("direct_slot")) {
        int slot = 0;
        r.integer("direct_slot", slot, 1, 9);
        w.directSlot = slot;
    }
    r.str("topology", w.topology);
    auto pol = r.child("policy");
    pol.str("focus_on_activate", w.focusOnActivate);
    pol.boolean("privacy_mode", w.privacyMode);
    pol.boolean("layout_locked", w.layoutLocked);
    r.objects("tiles", [&](const Reader& t) {
        Tile tile;
        t.id("id", tile.id);
        t.str("endpoint", tile.endpoint);
        if (t.find("projection")) {
            ProjectionId p;
            t.id("projection", p);
            tile.projection = p;
        }
        t.str("zone", tile.zone);
        t.en("fit", tile.fit);
        if (t.find("rect")) {
            NormRect rect;
            readRect(t, "rect", rect);
            tile.geometry = rect;
        }
        t.integer("z_order", tile.zOrder, -100000, 100000);
        t.str("visibility_priority", tile.visibilityPriority);
        t.boolean("pinned_audio", tile.pinnedAudio);
        t.boolean("label_visible", tile.labelVisible);
        t.boolean("layout_locked", tile.layoutLocked);
        w.tiles.push_back(std::move(tile));
    });
    if (ctx.failed)
        return std::unexpected(ctx.error);
    return w;
}

std::string toJsonText(const json& j) {
    return j.dump(2, ' ', false, json::error_handler_t::replace);
}

Result<json> parseJsonText(std::string_view text) {
    json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded())
        return fail(ErrorCode::InvalidArgument, "not valid JSON");
    return j;
}

}  // namespace remotewm::domain
