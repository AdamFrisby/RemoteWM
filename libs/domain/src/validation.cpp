#include "remotewm/domain/validation.h"

#include <cctype>
#include <cmath>
#include <set>

namespace remotewm::domain {
namespace {
std::unexpected<Error> bad(std::string msg) {
    return fail(ErrorCode::InvalidArgument, std::move(msg));
}
bool isHex(char c) noexcept {
    return std::isxdigit(static_cast<unsigned char>(c)) != 0;
}
constexpr std::size_t kMaxName = 256;

Status checkName(std::string_view what, std::string_view name) {
    if (name.empty())
        return bad(std::string(what) + " name must not be empty");
    if (name.size() > kMaxName)
        return bad(std::string(what) + " name too long");
    return {};
}
}  // namespace

bool isValidMac(std::string_view s) noexcept {
    if (s.size() != 17)
        return false;
    const char sep = s[2];
    if (sep != ':' && sep != '-')
        return false;
    for (std::size_t i = 0; i < 17; ++i) {
        if (i % 3 == 2) {
            if (s[i] != sep)
                return false;
        } else if (!isHex(s[i])) {
            return false;
        }
    }
    return true;
}

Result<std::string> normaliseMac(std::string_view s) {
    if (!isValidMac(s))
        return bad("wake.mac must be six hex octets, e.g. 00:11:22:33:44:55");
    std::string out(s);
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = (i % 3 == 2) ? ':' : static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    return out;
}

Status validateSlot(int slot) {
    if (slot < kMinSlot || slot > kMaxSlot)
        return bad("direct slot must be between 1 and 9");
    return {};
}

Status validate(const NormRect& r) {
    for (double v : {r.x, r.y, r.w, r.h})
        if (!std::isfinite(v))
            return bad("zone rect must be finite");
    constexpr double eps = 1e-9;
    if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0)
        return bad("zone rect must have non-negative origin and positive size");
    if (r.x + r.w > 1.0 + eps || r.y + r.h > 1.0 + eps)
        return bad("zone rect must lie within normalised [0,1] bounds");
    return {};
}

Status validate(const Zone& z) {
    if (auto s = checkName("zone", z.name); !s)
        return s;
    if (z.display.empty())
        return bad("zone '" + z.name + "' must name a display or display group");
    if (auto s = validate(z.rect); !s)
        return bad("zone '" + z.name + "': " + s.error().message);
    return {};
}

Status validate(const WakeIdentity& w) {
    if (!isValidMac(w.mac))
        return bad("wake.mac must be six hex octets, e.g. 00:11:22:33:44:55");
    if (w.timeoutSeconds < 1 || w.timeoutSeconds > 3600)
        return bad("wake.timeout_seconds must be between 1 and 3600");
    return {};
}

Status validate(const NetworkAddress& a) {
    if (a.value.empty() || a.value.size() > 253)
        return bad("address value must be 1..253 characters");
    for (char c : a.value)
        if (std::isspace(static_cast<unsigned char>(c)) || std::iscntrl(static_cast<unsigned char>(c)))
            return bad("address value must not contain whitespace or control characters");
    return {};
}

bool needsModeResolution(const ConnectionProfile& p) noexcept {
    return p.mode == SessionMode::Unknown;
}

Status validate(const ConnectionProfile& p) {
    if (auto s = checkName("connection profile", p.name); !s)
        return s;
    if (p.protocol == Protocol::Unknown)
        return bad("profile '" + p.name + "': protocol must be rdp or vnc");
    if (p.mode == SessionMode::Unknown)
        return bad("profile '" + p.name +
                   "': session mode is Unknown and must be resolved to Session, ConsoleMirror or CurrentSessionShare");
    if (p.display.width < 0 || p.display.height < 0 || p.display.width > kMaxRemoteDimension ||
        p.display.height > kMaxRemoteDimension)
        return bad("profile '" + p.name + "': display size out of range");
    if ((p.display.width == 0) != (p.display.height == 0))
        return bad("profile '" + p.name + "': display width and height must both be set or both be 0");
    if (p.display.policy == DisplayPolicy::StableCanvas && p.display.width == 0)
        return bad("profile '" + p.name + "': Stable Canvas requires an explicit canvas size");
    if (p.security.nlaRequired && p.protocol != Protocol::Rdp)
        return bad("profile '" + p.name + "': NLA applies to RDP only");
    if (p.reconnect.maxAttempts < 0 || p.reconnect.stableResetSeconds < 0)
        return bad("profile '" + p.name + "': reconnect settings must be non-negative");
    return {};
}

Status validate(const CredentialProfile& c) {
    if (auto s = checkName("credential profile", c.name); !s)
        return s;
    if (c.authType != AuthType::None && c.secretLocator.empty())
        return bad("credential '" + c.name + "': secret-store locator is required");
    if (c.expiresUnixMs && c.lastValidatedUnixMs && *c.expiresUnixMs < 0)
        return bad("credential expiry invalid");
    return {};
}

Status validate(const DesktopProjection& p) {
    if (auto s = checkName("projection", p.name); !s)
        return s;
    if (p.requestedMode == DesktopProjectionMode::Unsupported)
        return bad("projection '" + p.name + "': requested mode must not be Unsupported");
    if (p.source.providerId.empty() && p.source.fallbackName.empty())
        return bad("projection '" + p.name + "': source needs a provider id or a name; ordinals are not identities");
    if (p.source.providerId.empty() && p.source.allowOrdinalRebind)
        return bad("projection '" + p.name + "': must not bind solely by ordinal");
    if (p.display.width < 0 || p.display.height < 0 || p.display.width > kMaxRemoteDimension ||
        p.display.height > kMaxRemoteDimension)
        return bad("projection '" + p.name + "': display size out of range");
    return {};
}

Status validate(const Endpoint& e) {
    if (e.id.isNil())
        return bad("endpoint id must not be nil");
    if (auto s = checkName("endpoint", e.name); !s)
        return s;
    if (e.directSlot)
        if (auto s = validateSlot(*e.directSlot); !s)
            return s;
    for (const auto& a : e.addresses)
        if (auto s = validate(a); !s)
            return bad("endpoint '" + e.name + "': " + s.error().message);
    if (e.wake)
        if (auto s = validate(*e.wake); !s)
            return bad("endpoint '" + e.name + "': " + s.error().message);
    std::set<std::string> names;
    for (const auto& p : e.profiles) {
        if (auto s = validate(p); !s)
            return bad("endpoint '" + e.name + "': " + s.error().message);
        if (!names.insert(p.name).second)
            return bad("endpoint '" + e.name + "': duplicate profile name '" + p.name + "'");
    }
    if (!e.profiles.empty() && e.addresses.empty())
        return bad("endpoint '" + e.name + "': at least one network address is required");
    for (const auto& p : e.projections)
        if (auto s = validate(p); !s)
            return bad("endpoint '" + e.name + "': " + s.error().message);
    return {};
}

Status validate(const TopologyProfile& t) {
    if (auto s = checkName("topology", t.name); !s)
        return s;
    if (!(t.confidenceRequired > 0.0 && t.confidenceRequired <= 1.0))
        return bad("topology '" + t.name + "': match.confidence_required must be in (0,1]");
    std::set<std::string> displays;
    for (const auto& d : t.displays) {
        if (d.alias.empty())
            return bad("topology '" + t.name + "': display alias must not be empty");
        if (!displays.insert(d.alias).second)
            return bad("topology '" + t.name + "': duplicate display alias '" + d.alias + "'");
    }
    std::set<std::string> zones;
    for (const auto& z : t.zones) {
        if (auto s = validate(z); !s)
            return bad("topology '" + t.name + "': " + s.error().message);
        if (!zones.insert(z.name).second)
            return bad("topology '" + t.name + "': duplicate zone '" + z.name + "'");
        // Zones may also target a display group; only check when displays are declared
        // and the reference is not the conventional "all" group.
        if (!displays.empty() && z.display != "all" && !displays.contains(z.display))
            return bad("topology '" + t.name + "': zone '" + z.name + "' references unknown display '" + z.display +
                       "'");
    }
    return {};
}

Status validate(const Workspace& w) {
    if (auto s = checkName("workspace", w.name); !s)
        return s;
    if (w.directSlot)
        if (auto s = validateSlot(*w.directSlot); !s)
            return s;
    for (const auto& t : w.tiles) {
        if (t.endpoint.empty() && !t.projection)
            return bad("workspace '" + w.name + "': tile must reference an endpoint");
        if (t.zone.empty() && !t.geometry)
            return bad("workspace '" + w.name + "': tile needs a zone or geometry");
        if (t.geometry)
            if (auto s = validate(*t.geometry); !s)
                return bad("workspace '" + w.name + "': " + s.error().message);
    }
    return {};
}

Status validate(const Workspace& w, const TopologyProfile& t) {
    if (auto s = validate(w); !s)
        return s;
    std::set<std::string> zones;
    for (const auto& z : t.zones)
        zones.insert(z.name);
    for (const auto& tile : w.tiles)
        if (!tile.zone.empty() && !zones.contains(tile.zone))
            return bad("workspace '" + w.name + "': tile zone '" + tile.zone + "' does not exist in topology '" +
                       t.name + "'");
    return {};
}

namespace {
template <typename T>
Status uniqueSlots(const std::vector<T>& items, const char* what) {
    std::set<int> seen;
    for (const auto& i : items) {
        if (!i.directSlot)
            continue;
        if (auto s = validateSlot(*i.directSlot); !s)
            return s;
        if (!seen.insert(*i.directSlot).second)
            return bad(std::string(what) + " direct slot " + std::to_string(*i.directSlot) + " is assigned twice");
    }
    return {};
}
}  // namespace

Status validateUniqueSlots(const std::vector<Endpoint>& v) {
    return uniqueSlots(v, "endpoint");
}
Status validateUniqueSlots(const std::vector<Workspace>& v) {
    return uniqueSlots(v, "workspace");
}

}  // namespace remotewm::domain
